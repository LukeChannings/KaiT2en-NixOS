// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Luke Channings <luke@channings.me>
//
//! `t2-apfs-vek vek-refresh` — mint a **fresh, in-session** SEP-wrapped
//! APFS VEK on each boot, **pre-flight-validate** it in userspace, and publish it
//! to a tmpfs file for the `apfs-t2` kernel mount — so the mount never runs with
//! a stale/cold key (which panics the kernel).
//!
//! WHY. The op-0x41 wrapped VEK is SEP-**session-bound**: it is
//! `_hw_crypt`-wrapped to the current boot's SEP session and **rotates every
//! boot**. A VEK captured in a previous boot is garbage to the ANS2
//! this boot; driving `apfs-t2` with it returns data that fails its Fletcher64
//! self-check, which the self-validating driver then parses as a b-tree node →
//! kernel oops/panic. The fix: refresh the VEK live, right before the mount, and
//! **gate** the mount so it never runs with a stale or absent key.
//!
//! THE PIPELINE (this tool is the whole gate):
//!   1. **warm gate** — ep7 must be WARM (read-only sysfs verdict, NO SEP op). If
//!      not warm (cold boot / unprobed), **skip cleanly**: remove any stale key,
//!      exit 0, write nothing → the mount does not run, no panic. This is the
//!      designed cold-boot behaviour.
//!   2. **live op 0x41** — ONE warm-ep7 `fv_unwrap_vek` → the fresh 64B wrapped
//!      VEK (`61 b0 01 00 …`). STOP (exit 1) on any SEP error.
//!   3. **pre-flight** — ONE userspace `NVME_IOCTL_CRYPTO_IO` crypto-read of the
//!      volume **catalog-root** block with the fresh VEK (the proven recipe:
//!      cdw13=0x1300, cdw14=paddr, repack layout); require `obj_type` sane +
//!      **Fletcher64 match**. This is the panic firewall — a bad key fails here,
//!      in userspace, and never reaches the kernel `apfs-t2` mount.
//!   4. **publish** — `install -m0600` the 64B wrapped VEK to the tmpfs out path
//!      (default `/run/apfs-t2/vek`). The mount unit binds to this file.
//!
//! SAFETY. Read-only, non-destructive throughout: op 0x41 is
//! the only live SEP op and it is proven safe/idempotent on warm ep7;
//! the crypto-read is NVMe READ 0x02 only. **DRY-RUN by default** — without
//! `--commit` it prints the plan (warm verdict + the op-0x41 frame + the
//! pre-flight parameters) and sends/writes nothing. One op per `--commit`; STOP
//! on any unexpected status. The wrapped VEK never persists (tmpfs, 0600).

use std::fs::OpenOptions;
use std::io;
use std::os::unix::fs::OpenOptionsExt;
use std::os::unix::io::AsRawFd;
use std::path::Path;

use anyhow::{anyhow, bail, Context, Result};

use crate::apfs_walk::find_catalog_root;
use crate::fletcher::{fletcher64_ok, parse_uuid};
use crate::mailbox::{
    extract_wrapped_vek, fv_unwrap_vek_body, request_frame, FvUnwrapVekReq, Mailbox,
};

// ---- the patched-nvme crypto-read UAPI (KaiT2en modules/t2-nvme) ------------

/// Mirror of `struct nvme_crypto_io` (modules/t2-nvme/nvme_t2_crypto.h). `repr(C)`
/// reproduces the kernel struct's layout (112 bytes; 4-byte pad before `addr`).
#[repr(C)]
struct NvmeCryptoIo {
    opcode: u8, // must be 0x02 (READ); the kernel forces it
    flags: u8,  // bit0 = dump the on-wire SQE to dmesg
    rsvd: [u8; 2],
    nsid: u32,
    slba: u64,  // absolute namespace LBA (4KiB LBAs on T2)
    nlb: u32,   // CDW12 NLB, 0-based (0 = 1 block)
    cdw13: u32, // raw CDW13 crypto selector (0x1300 = securityMode3<<8 | wrapped<<12)
    cdw14: u32, // raw CDW14 = AES-XTS tweak (EFI sets the container-relative paddr)
    data_len: u32,
    ext_len: u32,  // bytes of ext[] to place (<= 64)
    addr: u64,     // user data buffer (decrypted output)
    ext: [u8; 64], // verbatim SQE bytes 64..127
}

const fn iowr(ty: u8, nr: u8, size: usize) -> libc::c_ulong {
    // Linux asm-generic _IOWR: dir=3 (READ|WRITE) << 30 | size << 16 | ty << 8 | nr
    ((3u64 << 30) | ((size as u64) << 16) | ((ty as u64) << 8) | (nr as u64)) as libc::c_ulong
}

/// `_IOWR('N', 0x4a, struct nvme_crypto_io)` = 0xC0704E4A.
const NVME_IOCTL_CRYPTO_IO: libc::c_ulong = iowr(b'N', 0x4a, std::mem::size_of::<NvmeCryptoIo>());

const CDW13_WRAPPED_MODE3: u32 = 0x1300;
const BLOCK: usize = 4096;
const DEFAULT_T2BASE: u64 = 76_806; // nvme0n1p2 first namespace LBA (sfdisk -d)
const DEFAULT_NVME: &str = "/dev/nvme0n1";
const DEFAULT_OUT: &str = "/run/apfs-t2/vek";

// APFS obj_phys o_type base (low 16 bits): a valid catalog-root is a b-tree.
const OBJECT_TYPE_BTREE: u32 = 0x02;
const OBJECT_TYPE_BTREE_NODE: u32 = 0x03;

struct Opts {
    record: Option<Vec<u8>>,
    catroot_paddr: Option<u64>,
    volume_uuid: Option<[u8; 16]>,
    t2base: u64,
    cdw13: u32,
    nvme: String,
    out: String,
    // op-0x41 passthrough
    fv_params: Vec<u8>,
    opts: u32,
    cred: Vec<u8>,
    blob2: Vec<u8>,
    blob4: Vec<u8>,
    session: u64,
    mode: u32,
    device: String,
    preflight: bool,
    commit: bool,
}

fn usage() -> ! {
    eprintln!(
        "t2-apfs-vek vek-refresh — per-boot warm-gated VEK refresh + Fletcher pre-flight\n\
         \n\
         USAGE:\n    \
             t2-apfs-vek vek-refresh --record <HEX|@F> --catroot-paddr <N> [options] [--commit]\n\
         \n\
         OPTIONS:\n    \
             --record <HEX|@F>      KB_TAG_VOLUME_KEY record for the volume (keybag-capture output; op-0x41 input)\n    \
             --volume-uuid <UUID>   data volume UUID; auto-derives the catalog-root paddr via a read-only\n    \
             \x20                     container walk (no SEP op) — use instead of a per-boot-changing paddr\n    \
             --catroot-paddr <N>    explicit catalog-root block number (overrides the --volume-uuid walk)\n    \
             --t2base <N>           partition first namespace LBA (default {DEFAULT_T2BASE})\n    \
             --cdw13 <hex>          raw CDW13 crypto selector (default 0x1300)\n    \
             --nvme <PATH>          patched-nvme crypto-read device (default {DEFAULT_NVME})\n    \
             --out <PATH>           tmpfs VEK file to publish, 0600 (default {DEFAULT_OUT})\n    \
             --cred <HEX|@F>        passcode credential (default empty = no-passcode/warm ONEKEY)\n    \
             --opts N               op-0x41 options word (default 2)\n    \
             --session N            AKS session id (default 1)\n    \
             --mode N               op-0x41 variant: 0=base/noclass (default)\n    \
             --fv-params/--blob2/--blob4 <HEX|@F>   optional op-0x41 blobs (default empty)\n    \
             --device PATH          SEP mailbox device (default /dev/t2sep)\n    \
             --no-preflight         skip the Fletcher pre-flight (DIAGNOSTIC; unsafe - removes the firewall)\n    \
             --commit               actually refresh: ONE op 0x41 + pre-flight + publish\n\
         \n\
         DRY-RUN by default (no SEP op, nothing written). On a cold boot (ep7 not WARM) it\n\
         skips cleanly, exit 0, writing no key - the mount then does not run (no panic)."
    );
    std::process::exit(2);
}

fn parse_blob(s: &str) -> Result<Vec<u8>> {
    if let Some(path) = s.strip_prefix('@') {
        return std::fs::read(path).with_context(|| format!("read blob from {path}"));
    }
    let hx: String = s
        .chars()
        .filter(|c| !c.is_whitespace() && *c != ':' && *c != '-')
        .collect();
    if !hx.len().is_multiple_of(2) {
        bail!("hex blob has odd length");
    }
    (0..hx.len())
        .step_by(2)
        .map(|i| u8::from_str_radix(&hx[i..i + 2], 16).context("invalid hex"))
        .collect()
}

fn parse_u32(s: &str) -> u32 {
    let r = if let Some(h) = s.strip_prefix("0x") {
        u32::from_str_radix(h, 16)
    } else {
        s.parse()
    };
    r.unwrap_or_else(|_| {
        eprintln!("invalid number {s:?}");
        usage()
    })
}

fn parse_u64(s: &str) -> u64 {
    let r = if let Some(h) = s.strip_prefix("0x") {
        u64::from_str_radix(h, 16)
    } else {
        s.parse()
    };
    r.unwrap_or_else(|_| {
        eprintln!("invalid number {s:?}");
        usage()
    })
}

fn parse(argv: Vec<String>) -> Opts {
    let mut o = Opts {
        record: None,
        catroot_paddr: None,
        volume_uuid: None,
        t2base: DEFAULT_T2BASE,
        cdw13: CDW13_WRAPPED_MODE3,
        nvme: DEFAULT_NVME.to_string(),
        out: DEFAULT_OUT.to_string(),
        fv_params: Vec::new(),
        opts: 2,
        cred: Vec::new(),
        blob2: Vec::new(),
        blob4: Vec::new(),
        session: 1,
        mode: 0,
        device: "/dev/t2sep".to_string(),
        preflight: true,
        commit: false,
    };
    let mut it = argv.into_iter();
    let blob_arg = |it: &mut std::vec::IntoIter<String>, name: &str| -> Vec<u8> {
        let v = it.next().unwrap_or_else(|| usage());
        parse_blob(&v).unwrap_or_else(|e| {
            eprintln!("{name}: {e:#}");
            usage()
        })
    };
    while let Some(a) = it.next() {
        match a.as_str() {
            "--record" => o.record = Some(blob_arg(&mut it, "--record")),
            "--catroot-paddr" => {
                o.catroot_paddr = Some(parse_u64(&it.next().unwrap_or_else(|| usage())))
            }
            "--volume-uuid" => {
                let s = it.next().unwrap_or_else(|| usage());
                o.volume_uuid = Some(parse_uuid(&s).unwrap_or_else(|e| {
                    eprintln!("--volume-uuid: {e:#}");
                    usage()
                }));
            }
            "--t2base" => o.t2base = parse_u64(&it.next().unwrap_or_else(|| usage())),
            "--cdw13" => o.cdw13 = parse_u32(&it.next().unwrap_or_else(|| usage())),
            "--nvme" => o.nvme = it.next().unwrap_or_else(|| usage()),
            "--out" => o.out = it.next().unwrap_or_else(|| usage()),
            "--cred" => o.cred = blob_arg(&mut it, "--cred"),
            "--opts" => o.opts = parse_u32(&it.next().unwrap_or_else(|| usage())),
            "--session" => o.session = parse_u64(&it.next().unwrap_or_else(|| usage())),
            "--mode" => o.mode = parse_u32(&it.next().unwrap_or_else(|| usage())),
            "--fv-params" => o.fv_params = blob_arg(&mut it, "--fv-params"),
            "--blob2" => o.blob2 = blob_arg(&mut it, "--blob2"),
            "--blob4" => o.blob4 = blob_arg(&mut it, "--blob4"),
            "--device" => o.device = it.next().unwrap_or_else(|| usage()),
            "--no-preflight" => o.preflight = false,
            "--commit" => o.commit = true,
            "-h" | "--help" => usage(),
            other => {
                eprintln!("unexpected argument {other:?}");
                usage();
            }
        }
    }
    o
}

fn hex(b: &[u8]) -> String {
    b.iter().map(|x| format!("{x:02x}")).collect()
}

/// Remove a stale/previous key so a skip or failure can never leave a mountable
/// file behind. Ignores "not found".
fn remove_out(path: &str) {
    if let Err(e) = std::fs::remove_file(path) {
        if e.kind() != io::ErrorKind::NotFound {
            eprintln!("warning: could not remove stale {path}: {e}");
        }
    }
}

/// One read-only crypto READ of `slba` (absolute LBA) with the 64B wrapped VEK,
/// AES-XTS tweak = `cdw14` (the container-relative paddr). Returns the 4096-byte
/// decrypted block. The ext[] region is the "repack" layout:
/// magic@+0x00, wrapped-key body[0x10:0x40]@+0x10.
fn crypto_read(
    nvme: &str,
    slba: u64,
    cdw14: u32,
    cdw13: u32,
    wrapped_vek: &[u8; 64],
) -> Result<Vec<u8>> {
    let mut buf = vec![0u8; BLOCK];
    let mut ext = [0u8; 64];
    ext[0x00..0x04].copy_from_slice(&wrapped_vek[0x00..0x04]); // magic 0x0001b061
    ext[0x10..0x40].copy_from_slice(&wrapped_vek[0x10..0x40]); // 32B body + 16B tag
    let mut io = NvmeCryptoIo {
        opcode: 0x02,
        flags: 0,
        rsvd: [0; 2],
        nsid: 1,
        slba,
        nlb: 0,
        cdw13,
        cdw14,
        data_len: BLOCK as u32,
        ext_len: 64,
        addr: buf.as_mut_ptr() as u64,
        ext,
    };
    let f = OpenOptions::new()
        .read(true)
        .write(true)
        .open(nvme)
        .with_context(|| format!("open {nvme} (needs the patched t2-nvme + root)"))?;
    let rc = unsafe {
        libc::ioctl(
            f.as_raw_fd(),
            NVME_IOCTL_CRYPTO_IO,
            &mut io as *mut NvmeCryptoIo,
        )
    };
    if rc != 0 {
        // A positive rc is the NVMe completion status; a negative rc is an ioctl
        // errno. Either way: STOP — do not retry, do not publish.
        let e = io::Error::last_os_error();
        bail!("crypto-read ioctl on {nvme} returned rc={rc} (NVMe status / errno {e}); STOP");
    }
    Ok(buf)
}

/// Resolve the catalog-root paddr for the pre-flight: an explicit --catroot-paddr
/// wins; otherwise do a read-only container walk (no SEP op) for --volume-uuid.
/// The catalog root relocates whenever macOS writes the volume, so the walk is
/// the per-boot-correct source.
fn resolve_catroot(o: &Opts) -> Result<u64> {
    if let Some(p) = o.catroot_paddr {
        return Ok(p);
    }
    let uuid = o.volume_uuid.ok_or_else(|| {
        anyhow!("need --volume-uuid (or explicit --catroot-paddr) to locate the pre-flight block")
    })?;
    let vi = find_catalog_root(&o.nvme, o.t2base, &uuid)
        .context("read-only container walk for the catalog-root paddr")?;
    eprintln!(
        "      container walk: volume {:?} → catalog-root paddr {}",
        vi.name, vi.catalog_root
    );
    Ok(vi.catalog_root)
}

pub fn run(argv: Vec<String>) -> Result<()> {
    // Sanity: the UAPI struct must be exactly the kernel's 112 bytes.
    debug_assert_eq!(std::mem::size_of::<NvmeCryptoIo>(), 112);
    debug_assert_eq!(NVME_IOCTL_CRYPTO_IO, 0xC070_4E4A);

    let o = parse(argv);

    // ---- Step 1: warm gate (read-only sysfs; NO SEP op) --------------------
    let (warm, why) = crate::warm_gate::ep7_warm_verdict();
    eprintln!("[1/4] warm gate: {why}");
    if !warm {
        remove_out(&o.out);
        eprintln!(
            "ep7 not WARM → SKIP: no key written, volume will NOT mount. This is the\n\
             clean cold-boot path. Warm-restart from macOS to enable the mount."
        );
        return Ok(()); // clean skip, exit 0
    }

    // ---- dry-run: show the plan, send/write nothing ------------------------
    if !o.commit {
        eprintln!("DRY-RUN (no --commit): ep7 is WARM; here is what --commit WOULD do.");
        match &o.record {
            Some(record) => {
                let paddr = resolve_catroot(&o)?;
                let req = FvUnwrapVekReq {
                    mode: o.mode,
                    session: o.session,
                    fv_params: &o.fv_params,
                    opts: o.opts,
                    cred: &o.cred,
                    blob2: &o.blob2,
                    record,
                    blob4: &o.blob4,
                };
                let body = fv_unwrap_vek_body(&req);
                let frame = request_frame(&body);
                eprintln!(
                    "[2/4] op 0x41 fv_unwrap_vek — {}B frame (record {}B)",
                    frame.len(),
                    record.len()
                );
                eprintln!("      frame hex: {}", hex(&frame));
                eprintln!(
                    "[3/4] pre-flight crypto-read: dev={} slba={} (t2base {} + paddr {}) cdw13={:#06x} cdw14={} layout=repack",
                    o.nvme, o.t2base + paddr, o.t2base, paddr, o.cdw13, paddr
                );
                eprintln!("      require: Fletcher64 match + obj_type = b-tree (ENCRYPTED)");
                eprintln!(
                    "[4/4] would publish 64B wrapped VEK → {} (0600 tmpfs)",
                    o.out
                );
            }
            None => eprintln!(
                "  (supply --record [+ --volume-uuid|--catroot-paddr] to preview the op-0x41 frame + pre-flight)"
            ),
        }
        eprintln!("\nRe-run with --commit to perform ONE op 0x41 + pre-flight + publish.");
        return Ok(());
    }

    // ---- --commit requires the op-0x41 input + the pre-flight target -------
    let record = o.record.as_ref().ok_or_else(|| {
        anyhow!("--commit needs --record (the KB_TAG_VOLUME_KEY record from the keybag capture)")
    })?;
    let paddr = resolve_catroot(&o)?;

    // ---- Step 2: ONE live op 0x41 → fresh 64B wrapped VEK ------------------
    eprintln!("[2/4] op 0x41 fv_unwrap_vek — one warm ep7 op…");
    let req = FvUnwrapVekReq {
        mode: o.mode,
        session: o.session,
        fv_params: &o.fv_params,
        opts: o.opts,
        cred: &o.cred,
        blob2: &o.blob2,
        record,
        blob4: &o.blob4,
    };
    let reply = Mailbox::open(&o.device)?
        .fv_unwrap_vek_reply(&req)
        .context("op 0x41 fv_unwrap_vek (STOP on any SEP error)")?;
    let vek = extract_wrapped_vek(&reply).ok_or_else(|| {
        anyhow!(
            "no 64B wrapped VEK (magic 61 b0 01 00) in the op-0x41 reply ({}B) — STOP",
            reply.len()
        )
    })?;
    eprintln!(
        "      got fresh 64B wrapped VEK {}…{}",
        hex(&vek[..8]),
        hex(&vek[56..])
    );

    // ---- Step 3: pre-flight — the panic firewall --------------------------
    if o.preflight {
        let slba = o.t2base + paddr;
        eprintln!(
            "[3/4] pre-flight crypto-read: slba={slba} cdw14={paddr} cdw13={:#06x}…",
            o.cdw13
        );
        let block = crypto_read(&o.nvme, slba, paddr as u32, o.cdw13, &vek)?;
        let o_type = u32::from_le_bytes(block[24..28].try_into().unwrap());
        let base = o_type & 0x0000_ffff;
        let flet = fletcher64_ok(&block);
        let type_ok = base == OBJECT_TYPE_BTREE || base == OBJECT_TYPE_BTREE_NODE;
        if !(flet && type_ok) {
            remove_out(&o.out);
            bail!(
                "pre-flight FAILED (Fletcher64={flet}, obj_type={o_type:#010x}) — the VEK does\n\
                 NOT decrypt the catalog root. Refusing to publish: the kernel apfs-t2 mount is\n\
                 NEVER handed a bad key. (Wrong key/paddr, or SEP rotated mid-flight.)"
            );
        }
        eprintln!(
            "      pre-flight OK: Fletcher64 match, obj_type {o_type:#010x} (encrypted b-tree)"
        );
    } else {
        eprintln!(
            "[3/4] pre-flight SKIPPED (--no-preflight) — panic firewall disabled; diagnostic only"
        );
    }

    // ---- Step 4: publish to tmpfs, 0600 -----------------------------------
    publish(&o.out, &vek)?;
    eprintln!(
        "[4/4] published 64B wrapped VEK → {} (0600). Mount may proceed.",
        o.out
    );
    Ok(())
}

/// Atomically write the 64B wrapped VEK root-only (0600) to `out`. Creates the
/// parent dir if needed; removes any prior file first so stale perms can't widen
/// access.
fn publish(out: &str, vek: &[u8; 64]) -> Result<()> {
    if let Some(parent) = Path::new(out).parent() {
        std::fs::create_dir_all(parent)
            .with_context(|| format!("mkdir -p {}", parent.display()))?;
    }
    let tmp = format!("{out}.tmp");
    remove_out(&tmp);
    {
        use std::io::Write;
        let mut f = OpenOptions::new()
            .write(true)
            .create(true)
            .truncate(true)
            .mode(0o600)
            .open(&tmp)
            .with_context(|| format!("create {tmp} (0600)"))?;
        f.write_all(vek).with_context(|| format!("write {tmp}"))?;
        f.sync_all().ok();
    }
    std::fs::rename(&tmp, out).with_context(|| format!("rename {tmp} -> {out}"))?;
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ioctl_number_and_struct_size() {
        assert_eq!(std::mem::size_of::<NvmeCryptoIo>(), 112);
        assert_eq!(NVME_IOCTL_CRYPTO_IO, 0xC070_4E4A);
    }

    #[test]
    fn extract_wrapped_vek_finds_the_64b_blob() {
        // reply = u32(version=0) | u32(len=0x40) | 64B{magic|...}
        let mut reply = Vec::new();
        reply.extend_from_slice(&0u32.to_le_bytes());
        reply.extend_from_slice(&64u32.to_le_bytes());
        let mut blob = [0u8; 64];
        blob[0..4].copy_from_slice(&[0x61, 0xb0, 0x01, 0x00]);
        for (i, b) in blob.iter_mut().enumerate().skip(16) {
            *b = i as u8;
        }
        reply.extend_from_slice(&blob);
        reply.extend_from_slice(&[0xaa; 16]); // trailing digest-ish
        assert_eq!(extract_wrapped_vek(&reply), Some(blob));
    }

    #[test]
    fn extract_wrapped_vek_rejects_wrong_magic() {
        let mut reply = Vec::new();
        reply.extend_from_slice(&0u32.to_le_bytes());
        reply.extend_from_slice(&64u32.to_le_bytes());
        reply.extend_from_slice(&[0u8; 64]); // no magic
        assert_eq!(extract_wrapped_vek(&reply), None);
    }
}
