// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Luke Channings <luke@channings.me>
//
//! The ep7 **warm gate** — the read-only sysfs warmth verdict `vek-refresh`
//! consults before doing anything. Issues **no SEP op**: it reads the t2sep
//! driver's *cached* `capabilities` attribute, populated at module load iff
//! `probe_capabilities=1`.

use std::fs;
use std::path::Path;

/// The bound t2sep PCI device dir (e.g. /sys/bus/pci/drivers/t2sep/0000:04:00.2),
/// where the driver publishes its live mailbox status attributes.
fn t2sep_pci_dir() -> Option<std::path::PathBuf> {
    let drv = Path::new("/sys/bus/pci/drivers/t2sep");
    for e in fs::read_dir(drv).ok()?.flatten() {
        let s = e.file_name().to_string_lossy().into_owned();
        if s.contains(':') && s.contains('.') {
            return Some(drv.join(s));
        }
    }
    None
}

/// Read one sysfs status attribute, distinguishing root-only (0400) from absent.
fn read_attr(dir: &Path, name: &str) -> Option<String> {
    match fs::read_to_string(dir.join(name)) {
        Ok(s) => Some(s.trim().to_string()),
        Err(e) if e.kind() == std::io::ErrorKind::PermissionDenied => {
            Some("<root-only>".to_string())
        }
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => None,
        Err(_) => Some("<unreadable>".to_string()),
    }
}

/// Read-only ep7 warmth verdict for the `vek-refresh` warm gate (step 1).
/// Reads the t2sep driver's **cached** `capabilities` sysfs attr — it
/// issues NO SEP op here (the driver probed ep7 at load, iff loaded with
/// `probe_capabilities=1`). WARM only when ep7 answered GET_CAPABILITIES
/// (`complete=1`); every other state (cold, unprobed, driver absent) returns
/// `false` so the gate fail-safes to "skip, do not mount".
pub fn ep7_warm_verdict() -> (bool, String) {
    let Some(dir) = t2sep_pci_dir() else {
        return (
            false,
            "t2sep not bound (no /sys/bus/pci/drivers/t2sep/*) — load it register_ool=1 probe_capabilities=1".to_string(),
        );
    };
    match read_attr(&dir, "capabilities").as_deref() {
        Some(s) if s.contains("complete=1") => (true, format!("ep7 WARM (capabilities: {s})")),
        Some(s) if s.contains("requested=1") => (
            false,
            format!("ep7 COLD — GET_CAPABILITIES issued, no reply ({s})"),
        ),
        Some(s) => (
            false,
            format!("ep7 UNKNOWN — not probed this load; reload probe_capabilities=1 ({s})"),
        ),
        None => (false, "ep7 capabilities attr absent/unreadable".to_string()),
    }
}
