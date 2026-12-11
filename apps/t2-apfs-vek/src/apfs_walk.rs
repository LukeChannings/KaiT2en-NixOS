// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Luke Channings <luke@channings.me>
//
//! Read-only APFS container walk — resolve a volume's **catalog-root paddr** from
//! its volume UUID, using only **plaintext container metadata** (the APFS
//! container metadata is plaintext on raw disk). **No SEP op, no crypto,
//! read-only.**
//!
//! WHY. The catalog-root is a copy-on-write b-tree root: it
//! **relocates every time macOS writes the volume**, so its paddr cannot be
//! cached across boots. `vek-refresh`'s pre-flight needs the *current* paddr to
//! Fletcher-check the freshly-minted VEK, so it derives it live here each boot.
//!
//! Structure offsets are from the kernel driver (`linux-apfs-rw/apfs_raw.h`):
//! nx_superblock{nx_omap_oid@0xA0, nx_max_file_systems@0xB4, nx_fs_oid[]@0xB8},
//! omap_phys{om_tree_oid@0x30}, apfs_superblock{apfs_omap_oid@0x80,
//! apfs_root_tree_oid@0x88, apfs_vol_uuid@0xF0, apfs_volname@0x2C0}, and the
//! fixed-kv-size b-tree node layout (btn header @0x20, btn_data @0x38).

use anyhow::{bail, Context, Result};
use std::fs::File;
use std::io::{Read, Seek, SeekFrom};

use crate::fletcher::fletcher64_ok;

const BS: u64 = 4096;
const INFO: usize = 0x28; // sizeof(apfs_btree_info) trailer in a root node

struct Dev {
    f: File,
    t2base: u64,
}
impl Dev {
    fn open(path: &str, t2base: u64) -> Result<Self> {
        Ok(Self {
            f: File::open(path).with_context(|| format!("open {path} (needs root)"))?,
            t2base,
        })
    }
    /// Read one 4096-byte block at container-relative `paddr` (abs LBA = t2base+paddr).
    fn read(&mut self, paddr: u64) -> Result<Vec<u8>> {
        let mut b = vec![0u8; BS as usize];
        self.f.seek(SeekFrom::Start((self.t2base + paddr) * BS))?;
        self.f.read_exact(&mut b)?;
        Ok(b)
    }
}

fn u16(b: &[u8], o: usize) -> u16 {
    u16::from_le_bytes(b[o..o + 2].try_into().unwrap())
}
fn u32(b: &[u8], o: usize) -> u32 {
    u32::from_le_bytes(b[o..o + 4].try_into().unwrap())
}
fn u64(b: &[u8], o: usize) -> u64 {
    u64::from_le_bytes(b[o..o + 8].try_into().unwrap())
}

/// Decode a b-tree node's entries into (key_off, val_off) byte offsets. Handles
/// both fixed-kv-size (kvoff: 2+2) and variable (kvloc: 4+4) TOC entries; value
/// offsets count down from the node end (minus the info trailer for a root node).
fn btree_entries(node: &[u8]) -> (u16, Vec<(usize, usize)>) {
    let flags = u16(node, 0x20);
    let level = u16(node, 0x22);
    let nkeys = u32(node, 0x24) as usize;
    let ts_off = u16(node, 0x28) as usize;
    let ts_len = u16(node, 0x2a) as usize;
    let fixed = flags & 0x4 != 0;
    let is_root = flags & 0x1 != 0;
    let toc = 0x38 + ts_off;
    let karea = 0x38 + ts_off + ts_len;
    let vbase = node.len() - if is_root { INFO } else { 0 };
    let mut out = Vec::with_capacity(nkeys);
    for i in 0..nkeys {
        let (koff, voff) = if fixed {
            (
                karea + u16(node, toc + i * 4) as usize,
                vbase - u16(node, toc + i * 4 + 2) as usize,
            )
        } else {
            (
                karea + u16(node, toc + i * 8) as usize,
                vbase - u16(node, toc + i * 8 + 4) as usize,
            )
        };
        out.push((koff, voff));
    }
    (level, out)
}

/// Object-map lookup: map a virtual `want_oid` to its physical paddr, choosing
/// the newest xid. Descends internal nodes; expects fixed-kv-size omap b-trees.
fn omap_lookup(dev: &mut Dev, tree_paddr: u64, want_oid: u64) -> Result<Option<u64>> {
    let node = dev.read(tree_paddr)?;
    if !fletcher64_ok(&node) {
        bail!("omap node Fletcher64 fail @paddr {tree_paddr}");
    }
    let (level, ents) = btree_entries(&node);
    if level > 0 {
        // internal: last child whose key.oid <= want_oid
        let mut best = None;
        for (koff, voff) in &ents {
            if u64(&node, *koff) <= want_oid {
                best = Some(*voff);
            } else {
                break;
            }
        }
        let Some(voff) = best else { return Ok(None) };
        return omap_lookup(dev, u64(&node, voff), want_oid);
    }
    // leaf: omap_key{ok_oid,ok_xid} -> omap_val{flags,size,paddr@+8}
    let mut best = None;
    let mut best_xid = 0u64;
    for (koff, voff) in &ents {
        if u64(&node, *koff) == want_oid {
            let xid = u64(&node, *koff + 8);
            if best.is_none() || xid > best_xid {
                best_xid = xid;
                best = Some(*voff);
            }
        }
    }
    Ok(best.map(|voff| u64(&node, voff + 8)))
}

pub struct VolInfo {
    pub name: String,
    pub catalog_root: u64,
}

/// Walk the container (read-only, plaintext) and return the catalog-root paddr of
/// the volume whose `apfs_vol_uuid == target_uuid`.
pub fn find_catalog_root(nvme: &str, t2base: u64, target_uuid: &[u8; 16]) -> Result<VolInfo> {
    let mut dev = Dev::open(nvme, t2base)?;
    let nx = dev.read(0)?;
    if &nx[0x20..0x24] != b"NXSB" {
        bail!("no NXSB magic at container block 0 (wrong t2base/device?)");
    }
    if !fletcher64_ok(&nx) {
        bail!("nx_superblock Fletcher64 fail");
    }
    let com = dev.read(u64(&nx, 0xA0))?; // nx_omap_oid (physical)
    if !fletcher64_ok(&com) {
        bail!("container omap Fletcher64 fail");
    }
    let com_tree = u64(&com, 0x30); // om_tree_oid
    let maxfs = u32(&nx, 0xB4) as usize;
    for i in 0..maxfs {
        let voli = u64(&nx, 0xB8 + 8 * i); // nx_fs_oid[i] (virtual)
        if voli == 0 {
            continue;
        }
        let Some(apsb_paddr) = omap_lookup(&mut dev, com_tree, voli)? else {
            continue;
        };
        let apsb = dev.read(apsb_paddr)?;
        if &apsb[0x20..0x24] != b"APSB" {
            continue;
        }
        if &apsb[0xF0..0x100] != &target_uuid[..] {
            continue;
        }
        let vom = dev.read(u64(&apsb, 0x80))?; // apfs_omap_oid (physical)
        if !fletcher64_ok(&vom) {
            bail!("volume omap Fletcher64 fail");
        }
        let root_oid = u64(&apsb, 0x88); // apfs_root_tree_oid (virtual)
        let Some(catroot) = omap_lookup(&mut dev, u64(&vom, 0x30), root_oid)? else {
            bail!("catalog root oid {root_oid} not found in the volume omap");
        };
        let name = apsb[0x2C0..0x2C0 + 256]
            .split(|&c| c == 0)
            .next()
            .unwrap_or(&[]);
        return Ok(VolInfo {
            name: String::from_utf8_lossy(name).into_owned(),
            catalog_root: catroot,
        });
    }
    let u = target_uuid;
    bail!(
        "no volume with uuid {:02x}{:02x}{:02x}{:02x}-… found in the container",
        u[0],
        u[1],
        u[2],
        u[3]
    )
}
