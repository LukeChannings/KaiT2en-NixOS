// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 KaiT2en contributors
//! Minimal FFI binding for `EFI_PCI_IO_PROTOCOL`.
//!
//! The `uefi` crate's high-level PCI wrappers have moved between releases, so
//! this image speaks the stable UEFI-spec ABI directly: only the handful of
//! members this shim needs (config-space read, BAR memory read/write, and the
//! common-buffer DMA mapping used for the SEP out-of-line buffers). The struct
//! lays out *every* member in spec order so the ones we call sit at the right
//! offset; the unused ones are opaque pointers we never dereference.

use core::ffi::c_void;

use uefi::proto::unsafe_protocol;
use uefi::{Status, StatusExt};

/// `EFI_PCI_IO_PROTOCOL_WIDTH`: we only ever touch 32-bit registers.
pub const WIDTH_U32: u32 = 2;
/// `EFI_PCI_IO_PROTOCOL_OPERATION::BusMasterCommonBuffer` — the SEP both reads
/// (its input OOL) and writes (its output OOL) the mapped buffers.
pub const OP_COMMON_BUFFER: u32 = 2;

/// `EFI_PCI_IO_PROTOCOL_ATTRIBUTE_OPERATION::Enable`.
pub const ATTR_OP_ENABLE: u32 = 2;
/// `EFI_PCI_IO_ATTRIBUTE_MEMORY` | `EFI_PCI_IO_ATTRIBUTE_BUS_MASTER` — turn on
/// the function's memory decode (so BAR reads/writes reach it) and bus-master
/// (so the SEP can DMA the OOL buffers). An unbound device has neither.
pub const ATTR_MEMORY_BUS_MASTER: u64 = 0x0002 | 0x0004;

/// `EFI_PCI_IO_PROTOCOL_GUID` string, for the `unsafe_protocol` attribute.

type MemFn = unsafe extern "efiapi" fn(
    this: *mut PciIo,
    width: u32,
    bar: u8,
    offset: u64,
    count: usize,
    buffer: *mut c_void,
) -> Status;

type ConfigFn = unsafe extern "efiapi" fn(
    this: *mut PciIo,
    width: u32,
    offset: u32,
    count: usize,
    buffer: *mut c_void,
) -> Status;

type MapFn = unsafe extern "efiapi" fn(
    this: *mut PciIo,
    operation: u32,
    host_address: *const c_void,
    number_of_bytes: *mut usize,
    device_address: *mut u64,
    mapping: *mut *mut c_void,
) -> Status;

type UnmapFn = unsafe extern "efiapi" fn(this: *mut PciIo, mapping: *mut c_void) -> Status;

type AttrFn = unsafe extern "efiapi" fn(
    this: *mut PciIo,
    operation: u32,
    attributes: u64,
    result: *mut u64,
) -> Status;

/// `EFI_PCI_IO_PROTOCOL`. Field order is load-bearing (ABI offsets).
///
/// `unsafe_protocol` wires up the `Protocol`/`Identify` (GUID) impls that
/// `boot::open_protocol::<PciIo>` requires.
#[repr(C)]
#[unsafe_protocol("4cf5b200-68b8-4ca5-9eec-b23e3f50029a")]
pub struct PciIo {
    poll_mem: *const c_void,
    poll_io: *const c_void,
    mem_read: MemFn,
    mem_write: MemFn,
    io_read: *const c_void,
    io_write: *const c_void,
    pci_read: ConfigFn,
    pci_write: ConfigFn,
    copy_mem: *const c_void,
    map: MapFn,
    unmap: UnmapFn,
    allocate_buffer: *const c_void,
    free_buffer: *const c_void,
    flush: *const c_void,
    get_location: *const c_void,
    attributes: AttrFn,
    get_bar_attributes: *const c_void,
    set_bar_attributes: *const c_void,
    rom_size: u64,
    rom_image: *const c_void,
}

impl PciIo {
    fn as_mut_ptr(&self) -> *mut PciIo {
        self as *const PciIo as *mut PciIo
    }

    /// Enable memory decode + bus-master on the function (an unbound device has
    /// them off, so BAR MMIO would fault and the SEP could not DMA).
    pub fn enable_mem_bus_master(&self) -> Result<(), Status> {
        let st = unsafe {
            (self.attributes)(
                self.as_mut_ptr(),
                ATTR_OP_ENABLE,
                ATTR_MEMORY_BUS_MASTER,
                core::ptr::null_mut(),
            )
        };
        st.to_result().map_err(|e| e.status())
    }

    /// Read the 32-bit PCI config dword at `offset` (byte offset).
    pub fn config_read32(&self, offset: u32) -> Result<u32, Status> {
        let mut val: u32 = 0;
        let st = unsafe {
            (self.pci_read)(
                self.as_mut_ptr(),
                WIDTH_U32,
                offset,
                1,
                &mut val as *mut u32 as *mut c_void,
            )
        };
        st.to_result().map(|()| val).map_err(|e| e.status())
    }

    /// Read a 32-bit register from `bar` at `offset`.
    pub fn bar_read32(&self, bar: u8, offset: u64) -> Result<u32, Status> {
        let mut val: u32 = 0;
        let st = unsafe {
            (self.mem_read)(
                self.as_mut_ptr(),
                WIDTH_U32,
                bar,
                offset,
                1,
                &mut val as *mut u32 as *mut c_void,
            )
        };
        st.to_result().map(|()| val).map_err(|e| e.status())
    }

    /// Write a 32-bit register to `bar` at `offset`.
    pub fn bar_write32(&self, bar: u8, offset: u64, val: u32) -> Result<(), Status> {
        let mut v = val;
        let st = unsafe {
            (self.mem_write)(
                self.as_mut_ptr(),
                WIDTH_U32,
                bar,
                offset,
                1,
                &mut v as *mut u32 as *mut c_void,
            )
        };
        st.to_result().map_err(|e| e.status())
    }

    /// Map `host`/`len` for common-buffer DMA; returns the device (SEP-visible)
    /// address and the opaque mapping handle to pass to [`PciIo::unmap`].
    pub fn map_common(
        &self,
        host: *const c_void,
        len: usize,
    ) -> Result<(u64, *mut c_void), Status> {
        let mut bytes = len;
        let mut device: u64 = 0;
        let mut mapping: *mut c_void = core::ptr::null_mut();
        let st = unsafe {
            (self.map)(
                self.as_mut_ptr(),
                OP_COMMON_BUFFER,
                host,
                &mut bytes,
                &mut device,
                &mut mapping,
            )
        };
        st.to_result().map_err(|e| e.status())?;
        // A short mapping would mean the buffer was bounced/split; we need the
        // whole 16 KiB contiguous and SEP-visible, so treat that as a failure.
        if bytes < len {
            unsafe {
                let _ = (self.unmap)(self.as_mut_ptr(), mapping);
            }
            return Err(Status::OUT_OF_RESOURCES);
        }
        Ok((device, mapping))
    }

    /// Release a DMA mapping. Unused by the shim (it deliberately leaks the
    /// ep7 OOL mappings so the SEP keeps them past chainload), but kept for the
    /// error path in [`PciIo::map_common`] and future reuse.
    #[allow(dead_code)]
    pub fn unmap(&self, mapping: *mut c_void) {
        unsafe {
            let _ = (self.unmap)(self.as_mut_ptr(), mapping);
        }
    }
}
