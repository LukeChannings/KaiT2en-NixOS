// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Luke Channings <luke@channings.me>

//! Read-only SEP/matcher state probe.
//!
//! Opens ONE BridgeXPC BiometricKit session and reads the lock/catacomb state
//! the *matcher's own domain* sees, after a host-mailbox unlock. Every
//! command here is a read (GetSKSLockState / GetCatacombState / GetEnabledForUnlock
//! / GetCatacombGroupState / UserIdentities) — the same safety class as the
//! daemon's normal traffic, no host-mailbox SEP write, no password. Stop the
//! daemon first so only one session is open:
//!
//!   sudo systemctl stop  kait2en-t2-touchid
//!   sudo ./t2-bio-state 501
//!   sudo systemctl start kait2en-t2-touchid

use t2_biometrickit::{proto, Session};

fn main() -> anyhow::Result<()> {
    let uid: u32 = std::env::args()
        .nth(1)
        .unwrap_or_else(|| "501".into())
        .parse()?;

    let mut s = Session::open(None, None)?;
    println!("session open, probing uid {uid}");

    // The decisive read: lock state as the matcher sees it.
    match s.sks_lock_state(uid) {
        Ok(v) => println!("GetSKSLockState(0x27)       = {v:#010x} ({v})  [0x0 == unlocked]"),
        Err(e) => println!("GetSKSLockState(0x27)       ERROR: {e:#}"),
    }

    let (st, data) = s.raw_command(proto::GET_ENABLED_FOR_UNLOCK, 0, &[], 1)?;
    println!("GetEnabledForUnlock(48)     status={st:#x} data={data:02x?}");

    let (st, data) = s.raw_command(proto::GET_CATACOMB_STATE, 0, &[], 168)?;
    println!("GetCatacombState(60)        status={st:#x} len={} data={:02x?}", data.len(), &data[..data.len().min(48)]);

    let (st, data) = s.raw_command(proto::GET_CATACOMB_GROUP_STATE, 0, &[], 2800)?;
    println!("GetCatacombGroupState(80)   status={st:#x} len={} head={:02x?}", data.len(), &data[..data.len().min(32)]);

    let ids = s.read_identities(uid)?;
    println!("UserIdentities(0x42)        {} identity record(s)", ids.len());

    Ok(())
}
