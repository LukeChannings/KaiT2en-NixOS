// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 KaiT2en contributors
//! Seats SEP keystore endpoint 7 from EFI, before Linux boots cold.
//!
//! The warm-restart workflow gets `t2sep` a live ep7 because a prior macOS boot
//! created it and the endpoint persists for the SEP's power cycle. A *cold*
//! Linux boot never creates it. Static RE (touch-id-re HYPOTHESES 45.O) showed
//! the macOS kernel obtains ep7 by a purely host-driven
//! `endpointForHandle(7)` + `SET_OOL_IN`/`SET_OOL_OUT` sequence that consults no
//! SEP advertisement -- so this image replays exactly that mailbox sequence on
//! the real `106b:1802` BAR4, then chainloads Linux so `t2sep` finds ep7 up.
//!
//! Safety: the SEP transaction only runs when the owner has *armed* it via the
//! `T2SepEp7Arm` EFI variable (value byte 0 == 1). Unarmed, the image is a
//! transparent chainloader and never touches the SEP. It never writes the IOP
//! start/reset registers (the cold SEP is already running), never hands the SEP
//! a keybag op, and always chainloads so a failure cannot wedge the boot.

#![no_main]
#![no_std]

mod mailbox;
mod pci_io;

use core::ffi::c_void;
use core::mem::MaybeUninit;

use uefi::boot::{
    self, AllocateType, LoadImageSource, OpenProtocolAttributes, OpenProtocolParams,
    ScopedProtocol, SearchType,
};
use uefi::mem::memory_map::MemoryType;
use uefi::proto::device_path::build::{self, DevicePathBuilder};
use uefi::proto::device_path::DevicePath;
use uefi::proto::loaded_image::LoadedImage;
use uefi::proto::BootPolicy;
use uefi::runtime::{self, VariableAttributes, VariableVendor};
use uefi::{cstr16, guid, prelude::*, system, CStr16, Handle, Identify};

use mailbox::{Mailbox, MboxError, AKS_ENDPOINT, SET_OOL_IN, SET_OOL_OUT};
use pci_io::PciIo;

const SEP_VENDOR: u16 = 0x106b;
const SEP_DEVICE: u16 = 0x1802;
/// PCI config dword 0 = (device << 16) | vendor.
const SEP_ID: u32 = ((SEP_DEVICE as u32) << 16) | SEP_VENDOR as u32;

const OOL_SIZE: usize = 0x4000; // 16 KiB, four pages.
const OOL_PAGES: usize = OOL_SIZE / 4096;
const CONTROL_TIMEOUT_MS: u32 = 5000;

/// Our EFI variable namespace.
const T2SEP_VARS: VariableVendor = VariableVendor(guid!("7e1dca1b-5b2e-4c9a-9d3f-5e70ad3c0001"));
const ARM_VAR: &CStr16 = cstr16!("T2SepEp7Arm");
const RESULT_VAR: &CStr16 = cstr16!("T2SepEp7Result");
const DIAG_VAR: &CStr16 = cstr16!("T2SepEp7Diag");

// Where Linux chainloads after ep7 is seated. preboot.nix substitutes these
// (keep exactly two: the constant is a fixed-size array).
const CHAINLOAD: [&CStr16; 2] = [
    cstr16!("\\EFI\\systemd\\systemd-bootx64.efi"),
    cstr16!("\\EFI\\BOOT\\BOOTX64.EFI"),
];

/// One-byte status code per OOL registration, serialized into `T2SepEp7Result`.
fn code(r: &Result<(), MboxError>) -> u8 {
    match r {
        Ok(()) => 0,
        Err(MboxError::Timeout) => 1,
        Err(MboxError::SepResult(_)) => 2,
        Err(MboxError::Flooded) => 3,
        Err(MboxError::Bar) => 4,
    }
}

fn sep_result_word(r: &Result<(), MboxError>) -> u32 {
    match r {
        Err(MboxError::SepResult(w)) => *w,
        _ => 0,
    }
}

fn print(s: &CStr16) {
    let _ = system::with_stdout(|out| out.output_string(s));
}

fn get_protocol<P: uefi::proto::ProtocolPointer + ?Sized>(
    handle: Handle,
) -> Option<ScopedProtocol<P>> {
    let params = OpenProtocolParams {
        handle,
        agent: boot::image_handle(),
        controller: None,
    };
    // SAFETY: used only while this image runs; nothing uninstalls it.
    unsafe { boot::open_protocol::<P>(params, OpenProtocolAttributes::GetProtocol) }.ok()
}

/// Find the SEP `106b:1802` PCI function. Returns its open PciIo handle.
fn find_sep() -> Option<(Handle, ScopedProtocol<PciIo>)> {
    let handles = boot::locate_handle_buffer(SearchType::ByProtocol(&PciIo::GUID)).ok()?;
    for &handle in handles.iter() {
        if let Some(pci) = get_protocol::<PciIo>(handle)
            && pci.config_read32(0) == Ok(SEP_ID)
        {
            return Some((handle, pci));
        }
    }
    None
}

/// Allocate a 16 KiB SEP-visible OOL buffer. Returns (device_addr, host_ptr).
/// The pages are `RESERVED` so a chainloaded Linux leaves them alone (matching
/// `t2sep`'s reserved OOL pool), keeping the registered address valid.
fn alloc_ool(pci: &PciIo) -> Result<(u64, *mut u8), MboxError> {
    let host = boot::allocate_pages(AllocateType::AnyPages, MemoryType::RESERVED, OOL_PAGES)
        .map_err(|_| MboxError::Bar)?;
    let host = host.as_ptr();
    // Zero it before the SEP can see it.
    // SAFETY: freshly allocated, OOL_SIZE bytes, we own it.
    unsafe { core::ptr::write_bytes(host, 0, OOL_SIZE) };
    let (device, _mapping) = pci
        .map_common(host as *const c_void, OOL_SIZE)
        .map_err(|_| MboxError::Bar)?;
    // Deliberately leak the mapping: the SEP keeps the address for its power
    // cycle, so we must not unmap/free before (or after) chainloading.
    Ok((device, host))
}

/// Run the ep7 create: SET_OOL_IN then SET_OOL_OUT for endpoint 7.
/// Records the outcome in `T2SepEp7Result` and returns whether both succeeded.
fn st(r: Result<(), uefi::Status>) -> u32 {
    match r {
        Ok(()) => 0,
        Err(s) => s.0 as u32,
    }
}

/// Snapshot the PCI enable/BAR state into `T2SepEp7Diag` so a failure is
/// diagnosable from one boot (config command, BAR4 address, enable status, and
/// a probe read of the outbox-status register).
fn write_diag(pci: &PciIo) {
    let cmd_before = pci.config_read32(0x04).unwrap_or(0xffff_ffff);
    let bar4_lo = pci.config_read32(0x20).unwrap_or(0xffff_ffff);
    let bar4_hi = pci.config_read32(0x24).unwrap_or(0xffff_ffff);
    let en = st(pci.enable_mem_bus_master());
    let cmd_after = pci.config_read32(0x04).unwrap_or(0xffff_ffff);
    let probe = pci.bar_read32(mailbox::MAILBOX_BAR, 0x10c);
    let (probe_st, probe_val) = match probe {
        Ok(v) => (0u32, v),
        Err(s) => (s.0 as u32, 0u32),
    };
    let mut b = [0u8; 32];
    b[0] = 2;
    b[4..8].copy_from_slice(&cmd_before.to_le_bytes());
    b[8..12].copy_from_slice(&cmd_after.to_le_bytes());
    b[12..16].copy_from_slice(&bar4_lo.to_le_bytes());
    b[16..20].copy_from_slice(&bar4_hi.to_le_bytes());
    b[20..24].copy_from_slice(&en.to_le_bytes());
    b[24..28].copy_from_slice(&probe_st.to_le_bytes());
    b[28..32].copy_from_slice(&probe_val.to_le_bytes());
    let _ = runtime::set_variable(
        DIAG_VAR,
        &T2SEP_VARS,
        VariableAttributes::BOOTSERVICE_ACCESS | VariableAttributes::RUNTIME_ACCESS,
        &b,
    );
}

fn seat_ep7(pci: &PciIo) -> bool {
    // Turn on the function's memory decode + bus-master. Nothing binds this
    // device, so without this the BAR4 mailbox is not decoded and the SEP
    // cannot DMA the OOL buffers. Best-effort: a failure surfaces as a BAR
    // error in the per-op result codes below.
    write_diag(pci);
    let _ = pci.enable_mem_bus_master();

    let mbox = Mailbox::new(pci);

    let in_dma = alloc_ool(pci);
    let out_dma = alloc_ool(pci);

    let (in_res, in_addr) = match in_dma {
        Ok((addr, _)) => (
            mbox.control(SET_OOL_IN, 1, AKS_ENDPOINT, addr, OOL_SIZE as u32, CONTROL_TIMEOUT_MS),
            addr,
        ),
        Err(e) => (Err(e), 0),
    };
    let (out_res, out_addr) = match out_dma {
        Ok((addr, _)) => (
            mbox.control(SET_OOL_OUT, 2, AKS_ENDPOINT, addr, OOL_SIZE as u32, CONTROL_TIMEOUT_MS),
            addr,
        ),
        Err(e) => (Err(e), 0),
    };

    // Serialize result: [ver, found=1, in_code, out_code, in_sepword(4),
    // out_sepword(4), in_addr(8), out_addr(8)] = 28 bytes.
    let mut buf = [0u8; 28];
    buf[0] = 1;
    buf[1] = 1;
    buf[2] = code(&in_res);
    buf[3] = code(&out_res);
    buf[4..8].copy_from_slice(&sep_result_word(&in_res).to_le_bytes());
    buf[8..12].copy_from_slice(&sep_result_word(&out_res).to_le_bytes());
    buf[12..20].copy_from_slice(&in_addr.to_le_bytes());
    buf[20..28].copy_from_slice(&out_addr.to_le_bytes());
    let _ = runtime::set_variable(
        RESULT_VAR,
        &T2SEP_VARS,
        VariableAttributes::BOOTSERVICE_ACCESS | VariableAttributes::RUNTIME_ACCESS,
        &buf,
    );

    if in_res.is_ok() && out_res.is_ok() {
        print(cstr16!("[t2sep-preboot] ep7 OOL registered; SEP accepted cold.\r\n"));
        true
    } else {
        print(cstr16!("[t2sep-preboot] ep7 OOL registration failed (see T2SepEp7Result).\r\n"));
        false
    }
}

fn armed() -> bool {
    let mut buf = [0u8; 1];
    matches!(
        runtime::get_variable(ARM_VAR, &T2SEP_VARS, &mut buf),
        Ok((data, _)) if data.first() == Some(&1)
    )
}

fn chainload() -> Status {
    let Some(device) =
        get_protocol::<LoadedImage>(boot::image_handle()).and_then(|image| image.device())
    else {
        return Status::NOT_FOUND;
    };
    let Some(device_path) = get_protocol::<DevicePath>(device) else {
        return Status::NOT_FOUND;
    };

    let mut status = Status::NOT_FOUND;
    for file in CHAINLOAD {
        let mut storage = [MaybeUninit::<u8>::uninit(); 1024];
        let mut builder = DevicePathBuilder::with_buf(&mut storage);
        for node in device_path.node_iter() {
            let Ok(next) = builder.push(&node) else {
                return Status::BUFFER_TOO_SMALL;
            };
            builder = next;
        }
        let Ok(path) = builder
            .push(&build::media::FilePath { path_name: file })
            .and_then(|builder| builder.finalize())
        else {
            return Status::BUFFER_TOO_SMALL;
        };

        let source = LoadImageSource::FromDevicePath {
            device_path: path,
            boot_policy: BootPolicy::ExactMatch,
        };
        match boot::load_image(boot::image_handle(), source) {
            Ok(image) => return boot::start_image(image).status(),
            Err(error) => status = error.status(),
        }
    }
    // An error return lets the firmware fall through to the next BootOrder
    // entry, so a missing loader never strands the machine.
    status
}

#[entry]
fn main() -> Status {
    if armed()
        && let Some((_handle, pci)) = find_sep()
    {
        seat_ep7(&pci);
    }
    chainload()
}
