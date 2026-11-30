// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Luke Channings <luke@channings.me>
//
//! Host-domain SEP mailbox over `/dev/t2sep` — the **op-0x41 `fv_unwrap_vek`**
//! subset of the AKS (AppleKeyStore) codec, for the per-boot VEK refresh.
//! The AKS v2 framing (84-byte header + SHA-256[:16] digest over bytes[20..])
//! and the op body are pinned byte-for-byte by the golden tests below,
//! cross-checked against live macOS SEP traffic and the kernel t2sep codec
//! (modules/t2sep).
//!
//! **Wire compatibility is load-bearing** — a malformed ep7 AKS frame can
//! fault the SEP MDMA engine. Do not "clean up" the framing; the golden
//! tests are the wire-compat proof.

use std::fs::OpenOptions;
use std::io;
use std::os::unix::io::AsRawFd;

use anyhow::{bail, Context, Result};

const OOL_SIZE: usize = 16384;
const V2_HEADER: usize = 84;
// _IOWR(0xa7, 1, struct t2sep_exchange_v2) ; sizeof == 40.
const IOCTL_EXCHANGE_V2: libc::c_ulong = 0xc028_a701;

#[repr(C)]
struct ExchangeV2 {
    endpoint: u8,
    operation: u8,
    reserved: [u8; 2],
    request_length: u32,
    response_capacity: u32,
    response_length: u32,
    request: u64,
    response: u64,
    sep_status: i32,
    reserved2: u32,
}

// --- little-endian body primitives ----------------------------------------
fn u32le(n: u32) -> [u8; 4] {
    n.to_le_bytes()
}
fn u64le(n: u64) -> [u8; 8] {
    n.to_le_bytes()
}
/// `u32(len) + bytes + zero pad to a 4-byte boundary`.
fn blob(b: &[u8]) -> Vec<u8> {
    let mut v = Vec::with_capacity(4 + b.len() + 3);
    v.extend_from_slice(&u32le(b.len() as u32));
    v.extend_from_slice(b);
    v.resize(v.len() + (4 - b.len() % 4) % 4, 0);
    v
}

// --- AKS v2 request/response framing -------------------------------------
fn aks_request_at(body: &[u8], micros: u64, secs: u64) -> Vec<u8> {
    let mut m = vec![0u8; V2_HEADER];
    m[0..4].copy_from_slice(&u32le(0x50));
    m[20..24].copy_from_slice(&u32le(2));
    m[24..32].copy_from_slice(&u64le(micros));
    m[76..84].copy_from_slice(&u64le(secs));
    m.extend_from_slice(body);
    let digest = sha256(&m[20..]);
    m[4..20].copy_from_slice(&digest[..16]);
    m
}

fn aks_request(body: &[u8]) -> Vec<u8> {
    let now = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap_or_default();
    aks_request_at(body, now.as_micros() as u64, now.as_secs())
}

/// Build the full AKS v2 request frame (84-byte header + body) for an op, for
/// dry-run inspection / capture comparison. Same framing the live path sends.
pub fn request_frame(body: &[u8]) -> Vec<u8> {
    aks_request(body)
}

/// Inputs for an ep7 AKS **op 0x41 `fv_unwrap_vek`** (base/noclass) request.
/// All five byte fields serialize as length-prefixed blobs (`__blob`/`__fv_data`
/// are wire-identical). See `fv_unwrap_vek_body`.
pub struct FvUnwrapVekReq<'a> {
    /// op-0x41 variant word (struct 0x50). **0 = base/noclass** (our path).
    pub mode: u32,
    /// AKS session id (struct 0x58 lword).
    pub session: u64,
    /// Encoded fv-params dict `{options:<8B>, key_class:<4B>}` from the host
    /// `_encode_fv_params_internal` (struct 0x60/0x68). Empty is accepted for
    /// dry-run inspection; the exact bytes are capture-gated.
    pub fv_params: &'a [u8],
    /// Options word (struct 0x6c). **2** for the standard `fv_unwrap_vek`
    /// (`pf_fv_unwrap_vek` hardcodes 2); `pf_fv_unwrap_vek_opts` is caller-driven.
    pub opts: u32,
    /// Passcode-derived credential (struct 0x70/0x78). **Empty** for a
    /// no-passcode `APFS_FS_ONEKEY` auto-unlock volume (device-key KEK).
    pub cred: &'a [u8],
    /// Optional blob #2 (struct 0x80/0x88); default empty (`_FV_DATA_NULL`).
    pub blob2: &'a [u8],
    /// **The 512-byte `KB_TAG_VOLUME_KEY` record** (struct 0x90/0x98) — the
    /// REQUIRED input, produced by the one-time keybag capture.
    pub record: &'a [u8],
    /// Optional blob #4 (struct 0xa0/0xa8); default empty (`_FV_DATA_NULL`).
    pub blob4: &'a [u8],
}

/// Body for ep7 AKS **op 0x41 `fv_unwrap_vek`** — base/noclass variant (host
/// `__ipc_fv_unwrap_vek` @0xffffff8001adebd4; EFI sel 0x41). Unwraps the APFS
/// **volume encryption key (VEK)** from a `KB_TAG_VOLUME_KEY` record.
///
/// WIRE LAYOUT (derived from the macOS AppleKeyStore request codec
/// `_code_ipc_fv_unwrap_vek`, confirmed against the receiver
/// `_process_ipc_fv_unwrap_vek`), in wire order:
/// `u32(mode) + u64(session) + blob(fv_params) + u32(opts) + blob(cred) + blob(blob2) + blob(record) + blob(blob4)`.
/// **The volume UUID is NOT a wire field** — it is used host-side only to look
/// the 512-byte record up in the keybag (`apfs_keybag_unlock_record_tag`).
/// The reply is a single `__fv_key` blob; whether that form is plaintext or a
/// SEP re-wrap is a sealed-record attribute (empirical).
///
/// Byte-validated against live macOS SEP traffic — a malformed ep7 request
/// can fault the SEP MDMA engine.
pub fn fv_unwrap_vek_body(r: &FvUnwrapVekReq) -> Vec<u8> {
    let mut body = Vec::new();
    body.extend_from_slice(&u32le(r.mode));
    body.extend_from_slice(&u64le(r.session));
    body.extend_from_slice(&blob(r.fv_params));
    body.extend_from_slice(&u32le(r.opts));
    body.extend_from_slice(&blob(r.cred));
    body.extend_from_slice(&blob(r.blob2));
    body.extend_from_slice(&blob(r.record));
    body.extend_from_slice(&blob(r.blob4));
    body
}

/// Verifies the v2 header + digest and returns the body **no matter what the
/// reply's leading ipc_version word is**. See `fv_unwrap_vek_reply` (op 0x41
/// answers version 0, not the requested 1).
fn aks_body_any(resp: &[u8]) -> Result<Vec<u8>> {
    if resp.len() < V2_HEADER || resp[0..4] != u32le(0x50) || resp[20..24] != u32le(2) {
        bail!("invalid or short AKS v2 response");
    }
    if sha256(&resp[20..])[..16] != resp[4..20] {
        bail!("AKS response digest mismatch");
    }
    let body = resp[V2_HEADER..].to_vec();
    if body.len() < 4 {
        bail!("short AKS response body");
    }
    Ok(body)
}

// --- the live exchange ----------------------------------------------------
pub struct Mailbox {
    file: std::fs::File,
}

impl Mailbox {
    pub fn open(device: &str) -> Result<Self> {
        let file = OpenOptions::new()
            .read(true)
            .write(true)
            .open(device)
            .with_context(|| format!("open {device} (needs root + register_ool=1 load)"))?;
        Ok(Self { file })
    }

    fn exchange(&self, endpoint: u8, operation: u8, request: &[u8]) -> Result<Vec<u8>> {
        if request.is_empty() || request.len() > OOL_SIZE {
            bail!("request length {} out of range", request.len());
        }
        let mut resp = vec![0u8; OOL_SIZE];
        let mut ex = ExchangeV2 {
            endpoint,
            operation,
            reserved: [0; 2],
            request_length: request.len() as u32,
            response_capacity: OOL_SIZE as u32,
            response_length: 0,
            request: request.as_ptr() as u64,
            response: resp.as_mut_ptr() as u64,
            sep_status: 0,
            reserved2: 0,
        };
        let rc = unsafe {
            libc::ioctl(
                self.file.as_raw_fd(),
                IOCTL_EXCHANGE_V2,
                &mut ex as *mut ExchangeV2,
            )
        };
        if rc < 0 {
            let e = io::Error::last_os_error();
            // ETIMEDOUT (-110) is the cold / unadvertised-endpoint symptom.
            bail!("ioctl ep{endpoint} op{operation} failed: {e}");
        }
        if ex.sep_status != 0 {
            bail!(
                "SEP ep{endpoint} op{operation} status {} ({:#010x})",
                ex.sep_status,
                ex.sep_status as u32
            );
        }
        let len = ex.response_length as usize;
        if len > OOL_SIZE {
            bail!("invalid SEP response length {len}");
        }
        Ok(resp[..len].to_vec())
    }

    /// `op 0x41 fv_unwrap_vek`, returning the digest-verified reply body
    /// **regardless of its ipc_version**: the SEP answers op 0x41 with
    /// version 0 even for a v1 request, so a version-enforcing parse rejects
    /// the otherwise-valid reply. `vek-refresh` uses this to recover the 64B
    /// wrapped VEK. Read-only host domain, ONE op.
    pub fn fv_unwrap_vek_reply(&self, r: &FvUnwrapVekReq) -> Result<Vec<u8>> {
        if r.record.is_empty() || r.record.len() > 4096 {
            bail!("KB_TAG_VOLUME_KEY record must be 1..4096 bytes");
        }
        let body = fv_unwrap_vek_body(r);
        let resp = self.exchange(7, 0x41, &aks_request(&body))?;
        aks_body_any(&resp)
    }
}

/// Leading magic of a SEP hardware-wrapped key object (0x0001b061, LE).
pub const WRAPPED_KEY_MAGIC: [u8; 4] = [0x61, 0xb0, 0x01, 0x00];

/// The 64-byte SEP hardware-wrapped VEK out of an `fv_unwrap_vek` reply body
/// (reply = `u32(version) | u32(0x40) | 64B{magic|...}`). This 64B form —
/// NOT the 16/32B inner key — is what drives the ANS2 inline-AES engine and
/// what apfs-t2's `t2vekfile=` expects. Scans word-aligned for a length-0x40
/// blob whose first 4 bytes are `WRAPPED_KEY_MAGIC`.
pub fn extract_wrapped_vek(reply: &[u8]) -> Option<[u8; 64]> {
    let mut off = 4; // skip leading version word
    while off + 8 <= reply.len() {
        let len = u32::from_le_bytes(reply[off..off + 4].try_into().unwrap()) as usize;
        if len == 64 && off + 4 + 64 <= reply.len() && reply[off + 4..off + 8] == WRAPPED_KEY_MAGIC
        {
            let mut k = [0u8; 64];
            k.copy_from_slice(&reply[off + 4..off + 4 + 64]);
            return Some(k);
        }
        off += 4;
    }
    None
}

// --- SHA-256 (self-contained; no external crate) -------------------------
#[rustfmt::skip]
const K: [u32; 64] = [
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2,
];

pub fn sha256(data: &[u8]) -> [u8; 32] {
    let mut h: [u32; 8] = [
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab,
        0x5be0cd19,
    ];
    let bit_len = (data.len() as u64).wrapping_mul(8);
    let mut msg = data.to_vec();
    msg.push(0x80);
    while msg.len() % 64 != 56 {
        msg.push(0);
    }
    msg.extend_from_slice(&bit_len.to_be_bytes());
    for chunk in msg.as_chunks::<64>().0 {
        let mut w = [0u32; 64];
        for i in 0..16 {
            w[i] = u32::from_be_bytes(chunk[i * 4..i * 4 + 4].try_into().unwrap());
        }
        for i in 16..64 {
            let s0 = w[i - 15].rotate_right(7) ^ w[i - 15].rotate_right(18) ^ (w[i - 15] >> 3);
            let s1 = w[i - 2].rotate_right(17) ^ w[i - 2].rotate_right(19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16]
                .wrapping_add(s0)
                .wrapping_add(w[i - 7])
                .wrapping_add(s1);
        }
        let (mut a, mut b, mut c, mut d, mut e, mut f, mut g, mut hh) =
            (h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7]);
        for i in 0..64 {
            let s1 = e.rotate_right(6) ^ e.rotate_right(11) ^ e.rotate_right(25);
            let ch = (e & f) ^ ((!e) & g);
            let t1 = hh
                .wrapping_add(s1)
                .wrapping_add(ch)
                .wrapping_add(K[i])
                .wrapping_add(w[i]);
            let s0 = a.rotate_right(2) ^ a.rotate_right(13) ^ a.rotate_right(22);
            let maj = (a & b) ^ (a & c) ^ (b & c);
            let t2 = s0.wrapping_add(maj);
            hh = g;
            g = f;
            f = e;
            e = d.wrapping_add(t1);
            d = c;
            c = b;
            b = a;
            a = t1.wrapping_add(t2);
        }
        for (hi, v) in h.iter_mut().zip([a, b, c, d, e, f, g, hh]) {
            *hi = hi.wrapping_add(v);
        }
    }
    let mut out = [0u8; 32];
    for i in 0..8 {
        out[i * 4..i * 4 + 4].copy_from_slice(&h[i].to_be_bytes());
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    // The ep7 AKS op-4 lock_state sentinel; kept test-side as a framing-golden
    // input (the op itself is not part of this tool).
    const LOCK_QUERY: u32 = 0xffff_ffff;

    fn hex(b: &[u8]) -> String {
        b.iter().map(|x| format!("{x:02x}")).collect()
    }

    #[test]
    fn sha256_abc_vector() {
        assert_eq!(
            hex(&sha256(b"abc")),
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
        );
    }

    #[test]
    fn aks_v2_header_layout() {
        // The SEP's AKS framing parses a fixed v2 header: length-prefix 0x50,
        // version 2 @20, usec @24, reserved zero, clock_id @76, total 84 bytes.
        // A drift to the v1 0x48/version-1 header mis-frames the request and
        // panics the SEP's MDMA engine on a warm ep7.
        let body = [0xAAu8; 4];
        let m = aks_request_at(&body, 0x0102_0304_0506_0708, 0x1112_1314_1516_1718);
        assert_eq!(m.len(), V2_HEADER + body.len());
        assert_eq!(&m[0..4], &u32le(0x50)); // length prefix == header size
        assert_eq!(&m[20..24], &u32le(2)); // AKS wire version
        assert_eq!(&m[24..32], &u64le(0x0102_0304_0506_0708)); // usec_time @24
        assert_eq!(&m[32..76], &[0u8; 44]); // reserved zero
        assert_eq!(&m[76..84], &u64le(0x1112_1314_1516_1718)); // clock_id @76
        assert_eq!(&m[84..], &body); // body follows the header
        assert_eq!(&m[4..20], &sha256(&m[20..])[..16]); // digest over [20..]
    }

    #[test]
    fn get_capabilities_frame_golden() {
        // Cross-implementation golden: the exact 0x64-byte GET_CAPABILITIES
        // frame (header + result u32 + selector u64 + empty-blob u32) for a
        // pinned clock (now_ns = 1_700_000_000_123_456_789). Byte-identical to
        // the kernel t2sep codec's golden (modules/t2sep/tests).
        let now_ns: u64 = 1_700_000_000_123_456_789;
        let mut body = Vec::new();
        body.extend_from_slice(&u32le(0));
        body.extend_from_slice(&u64le(1));
        body.extend_from_slice(&u32le(0));
        let frame = aks_request_at(&body, now_ns / 1000, now_ns / 1_000_000_000);
        assert_eq!(frame.len(), 0x64);
        assert_eq!(
            hex(&frame),
            "500000002f0bd89eefbbe27e3a9825c9e72e87fd0200000040222018240a0600\
             0000000000000000000000000000000000000000000000000000000000000000\
             00000000000000000000000000f1536500000000000000000100000000000000\
             00000000"
        );
    }

    #[test]
    fn op3_body_golden() {
        let kb: Vec<u8> = (0..10u8).collect();
        let mut body = Vec::new();
        body.extend_from_slice(&u32le(0));
        body.extend_from_slice(&u64le(1));
        body.extend_from_slice(&blob(&kb));
        assert_eq!(
            hex(&body),
            "0000000001000000000000000a000000000102030405060708090000"
        );
    }

    #[test]
    fn op4_request_frame_golden_fixed_timestamp() {
        let mut body = Vec::new();
        body.extend_from_slice(&u32le(1));
        body.extend_from_slice(&u64le(1));
        body.extend_from_slice(&u32le(7));
        body.extend_from_slice(&u32le(LOCK_QUERY));
        body.extend_from_slice(&blob(&[]));
        body.extend_from_slice(&u32le(0));
        let req = aks_request_at(&body, 111111, 222);
        assert_eq!(
            hex(&req),
            "5000000082c344ce8cc2f326dae99cd3a9325cee0200000007b20100000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000de0000000000000001000000010000000000000007000000ffffffff0000000000000000"
        );
    }

    #[test]
    fn fv_unwrap_vek_body_layout() {
        // u32(mode) + u64(session) + blob(fv_params) + u32(opts)
        //       + blob(cred) + blob(b2) + blob(record) + blob(b4).
        // mode=0, session=1, fv_params=[], opts=2, cred=[], b2=[],
        // record=[0xCC;4] (stand-in), b4=[].
        let req = FvUnwrapVekReq {
            mode: 0,
            session: 1,
            fv_params: &[],
            opts: 2,
            cred: &[],
            blob2: &[],
            record: &[0xCC; 4],
            blob4: &[],
        };
        let body = fv_unwrap_vek_body(&req);
        assert_eq!(
            hex(&body),
            concat!(
                "00000000",         // mode=0
                "0100000000000000", // session=1
                "00000000",         // blob(fv_params=[]) len=0
                "02000000",         // opts=2
                "00000000",         // blob(cred=[]) len=0
                "00000000",         // blob(b2=[]) len=0
                "04000000cccccccc", // blob(record=[CC;4]) len=4 + data
                "00000000",         // blob(b4=[]) len=0
            )
        );
        // length = 4+8 + 4 + 4 + 4 + 4 + (4+4) + 4 = 40.
        assert_eq!(body.len(), 40);
        // The record lands at the fv_data#3 blob: len prefix @28, data @32.
        assert_eq!(&body[28..36], &[0x04, 0, 0, 0, 0xCC, 0xCC, 0xCC, 0xCC]);
    }
}
