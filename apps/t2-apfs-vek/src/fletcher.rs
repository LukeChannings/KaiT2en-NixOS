// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Luke Channings <luke@channings.me>
//
//! APFS **Fletcher64** (obj_phys o_cksum) + volume-UUID parsing — the two
//! helpers `vek-refresh` and the container walk need.

use anyhow::{bail, Context, Result};

/// APFS Fletcher64 self-check: checksum stored in the first 8 bytes; computed
/// over the rest. The correctness oracle for both the plaintext container walk
/// and the VEK pre-flight (a wrong key ⇒ garbage block ⇒ Fletcher mismatch).
pub fn fletcher64_ok(block: &[u8]) -> bool {
    let data = &block[8..];
    let mut lo: u64 = 0;
    let mut hi: u64 = 0;
    for chunk in data.chunks(4) {
        let mut w = [0u8; 4];
        w[..chunk.len()].copy_from_slice(chunk);
        let v = u32::from_le_bytes(w) as u64;
        lo = (lo + v) % 0xFFFF_FFFF;
        hi = (hi + lo) % 0xFFFF_FFFF;
    }
    let c1 = 0xFFFF_FFFF - ((lo + hi) % 0xFFFF_FFFF);
    let c2 = 0xFFFF_FFFF - ((lo + c1) % 0xFFFF_FFFF);
    let cksum = (c2 << 32) | c1;
    u64::from_le_bytes(block[0..8].try_into().unwrap()) == cksum
}

/// Parse a canonical (dash-separated or bare hex) volume UUID into 16 bytes.
pub fn parse_uuid(s: &str) -> Result<[u8; 16]> {
    let clean: String = s.chars().filter(|c| *c != '-').collect();
    if clean.len() != 32 {
        bail!("bad UUID {s:?}");
    }
    let mut out = [0u8; 16];
    for i in 0..16 {
        out[i] = u8::from_str_radix(&clean[i * 2..i * 2 + 2], 16)
            .with_context(|| format!("bad UUID hex {s:?}"))?;
    }
    Ok(out)
}

#[cfg(test)]
mod tests {
    use super::*;

    // test helper: compute+store the APFS Fletcher64 checksum in block[0..8].
    fn set_fletcher64(block: &mut [u8]) {
        let data = &block[8..];
        let mut lo: u64 = 0;
        let mut hi: u64 = 0;
        for chunk in data.chunks(4) {
            let mut w = [0u8; 4];
            w[..chunk.len()].copy_from_slice(chunk);
            let v = u32::from_le_bytes(w) as u64;
            lo = (lo + v) % 0xFFFF_FFFF;
            hi = (hi + lo) % 0xFFFF_FFFF;
        }
        let c1 = 0xFFFF_FFFF - ((lo + hi) % 0xFFFF_FFFF);
        let c2 = 0xFFFF_FFFF - ((lo + c1) % 0xFFFF_FFFF);
        let cksum = (c2 << 32) | c1;
        block[0..8].copy_from_slice(&cksum.to_le_bytes());
    }

    #[test]
    fn fletcher64_accepts_a_valid_block_and_rejects_corruption() {
        let mut block = vec![0u8; 4096];
        for (i, b) in block.iter_mut().enumerate().skip(8) {
            *b = (i * 7 + 3) as u8;
        }
        set_fletcher64(&mut block);
        assert!(fletcher64_ok(&block), "synthetic Fletcher64 self-check");
        block[100] ^= 0x01;
        assert!(!fletcher64_ok(&block), "one flipped bit must fail");
    }

    #[test]
    fn parse_uuid_roundtrip_and_rejects() {
        let u = parse_uuid("16b88c92-1639-4ac8-8572-b7eaa7551924").unwrap();
        assert_eq!(u[0..4], [0x16, 0xb8, 0x8c, 0x92]);
        assert_eq!(u[12..16], [0xa7, 0x55, 0x19, 0x24]);
        // bare hex (no dashes) parses identically
        assert_eq!(parse_uuid("16b88c9216394ac88572b7eaa7551924").unwrap(), u);
        assert!(parse_uuid("not-a-uuid").is_err());
        assert!(parse_uuid("16b88c92-1639-4ac8-8572-b7eaa755192").is_err()); // short
        assert!(parse_uuid("zzb88c92-1639-4ac8-8572-b7eaa7551924").is_err()); // bad hex
    }
}
