// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Luke Channings <luke@channings.me>
//
//! `t2-apfs-vek` — per-boot, warm-gated refresh of the SEP-wrapped APFS volume
//! encryption key (VEK) for the T2 ANS2 inline-AES mount (`apfs-t2`).
//!
//! Self-contained: only the per-boot VEK-refresh path, nothing else. The
//! wire-producing code (AKS v2 framing, op-0x41 body, NVMe crypto-read
//! ioctl) is pinned byte-for-byte by the golden tests in each module.
//!
//! One subcommand: `vek-refresh`.

use anyhow::Result;

mod apfs_walk;
mod fletcher;
mod mailbox;
mod vek_refresh;
mod warm_gate;

fn usage() -> ! {
    eprintln!(
        "t2-apfs-vek — per-boot SEP-wrapped APFS VEK refresh for the T2 inline-AES mount\n\
         \n\
         USAGE:\n    t2-apfs-vek <command> [args]\n\
         \n\
         COMMANDS:\n    \
             vek-refresh      per-boot warm-gated VEK refresh + Fletcher pre-flight -> tmpfs (ep7 op 0x41; dry-run default)\n\
         \n\
         `t2-apfs-vek vek-refresh --help` for options."
    );
    std::process::exit(2);
}

fn main() -> Result<()> {
    let mut args = std::env::args().skip(1);
    let sub = args.next();
    let rest: Vec<String> = args.collect();
    match sub.as_deref() {
        Some("vek-refresh") => vek_refresh::run(rest),
        None | Some("-h") | Some("--help") => usage(),
        Some(other) => {
            eprintln!("unknown command {other:?}");
            usage();
        }
    }
}
