// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 KaiT2en contributors
//! The T2 SEP AKF mailbox, driven from EFI to create keystore endpoint 7.
//!
//! This mirrors `modules/t2sep/t2sep_mailbox.c` and the `t2sep_control()`
//! endpoint-0 dialogue in `t2sep_main.c` register-for-register, so the bytes an
//! EFI boot puts on the wire are identical to what the Linux driver puts there
//! warm. The static RE behind the message format lives in the touch-id-re repo
//! (HYPOTHESES.csv 45.M/45.N and 45.O): the macOS kernel obtains ep7 by a
//! purely host-driven `endpointForHandle(7)` + `SET_OOL_IN`/`SET_OOL_OUT`
//! sequence that needs *no* SEP advertisement — so an EFI image can seat it
//! before Linux boots cold.
//!
//! Control-EP0 message (128-bit, four BAR4 dwords; word[3] posts / pops):
//!   word[0] = ctrl_ep(0) | tag<<8 | opcode<<16 | target_ep<<24
//!   word[1] = dma_device_address >> 12   (page frame number)
//!   word[2] = size in bytes              (0x4000)
//!   word[3] = 0
//! opcode 2 = SET_OOL_IN (host->SEP buffer), 3 = SET_OOL_OUT (SEP->host buffer).

use core::time::Duration;

use uefi::boot;

use crate::pci_io::PciIo;

pub const MAILBOX_BAR: u8 = 4;

// Register offsets inside BAR4 (t2sep_mailbox.c).
const INBOX_STATUS: u64 = 0x0108;
const OUTBOX_STATUS: u64 = 0x010c;
const INBOX_DATA: u64 = 0x0810;
const OUTBOX_DATA: u64 = 0x0820;
const INBOX_EMPTY: u32 = 1 << 17;
const OUTBOX_FULL: u32 = 1 << 16;

// Protocol constants (t2sep_main.c).
pub const CONTROL_ENDPOINT: u8 = 0;
pub const AKS_ENDPOINT: u8 = 7;
pub const SET_OOL_IN: u8 = 2;
pub const SET_OOL_OUT: u8 = 3;

const POLL: Duration = Duration::from_micros(100);

#[derive(Clone, Copy, Debug)]
pub enum MboxError {
    /// BAR access failed.
    Bar,
    /// Timed out waiting for the outbox to drain or the inbox to fill.
    Timeout,
    /// SEP replied but with a non-zero result word.
    SepResult(u32),
    /// Too many unrelated messages arrived while waiting for our tag.
    Flooded,
}

pub struct Mailbox<'a> {
    pci: &'a PciIo,
}

impl<'a> Mailbox<'a> {
    pub fn new(pci: &'a PciIo) -> Self {
        Self { pci }
    }

    fn r(&self, off: u64) -> Result<u32, MboxError> {
        self.pci.bar_read32(MAILBOX_BAR, off).map_err(|_| MboxError::Bar)
    }

    fn w(&self, off: u64, val: u32) -> Result<(), MboxError> {
        self.pci.bar_write32(MAILBOX_BAR, off, val).map_err(|_| MboxError::Bar)
    }

    fn outbox_full(&self) -> Result<bool, MboxError> {
        Ok(self.r(OUTBOX_STATUS)? & OUTBOX_FULL != 0)
    }

    fn inbox_empty(&self) -> Result<bool, MboxError> {
        Ok(self.r(INBOX_STATUS)? & INBOX_EMPTY != 0)
    }

    /// Post a four-dword message, waiting for outbox space. word[3] last.
    fn send(&self, msg: [u32; 4], timeout_ms: u32) -> Result<(), MboxError> {
        let mut waited = 0u32;
        while self.outbox_full()? {
            if waited >= timeout_ms * 1000 {
                return Err(MboxError::Timeout);
            }
            boot::stall(POLL);
            waited += 100;
        }
        self.w(OUTBOX_DATA + 0x0, msg[0])?;
        self.w(OUTBOX_DATA + 0x4, msg[1])?;
        self.w(OUTBOX_DATA + 0x8, msg[2])?;
        self.w(OUTBOX_DATA + 0xc, msg[3])?; // posts
        Ok(())
    }

    /// Wait for and read one message. word[3] last (advances the FIFO).
    fn receive(&self, timeout_ms: u32) -> Result<[u32; 4], MboxError> {
        let mut waited = 0u32;
        while self.inbox_empty()? {
            if waited >= timeout_ms * 1000 {
                return Err(MboxError::Timeout);
            }
            boot::stall(POLL);
            waited += 100;
        }
        Ok([
            self.r(INBOX_DATA + 0x0)?,
            self.r(INBOX_DATA + 0x4)?,
            self.r(INBOX_DATA + 0x8)?,
            self.r(INBOX_DATA + 0xc)?, // pops
        ])
    }

    /// One endpoint-0 OOL control transaction (the ep7 create step).
    ///
    /// `dma_device_addr` is the SEP-visible address from `PciIo::map_common`,
    /// `size` the buffer size (0x4000). Blocks for the tagged reply like
    /// `t2sep_control()`.
    pub fn control(
        &self,
        opcode: u8,
        tag: u8,
        target_ep: u8,
        dma_device_addr: u64,
        size: u32,
        timeout_ms: u32,
    ) -> Result<(), MboxError> {
        let word0 = (CONTROL_ENDPOINT as u32)
            | ((tag as u32) << 8)
            | ((opcode as u32) << 16)
            | ((target_ep as u32) << 24);
        let msg = [word0, (dma_device_addr >> 12) as u32, size, 0];
        self.send(msg, timeout_ms)?;

        let mut skipped = 0u32;
        loop {
            let reply = self.receive(timeout_ms)?;
            let endpoint = (reply[0] & 0x1f) as u8;
            let reply_tag = ((reply[0] >> 8) & 0xff) as u8;
            if endpoint == CONTROL_ENDPOINT && reply_tag == tag {
                // word[1] is the SEP result: 0 = success (t2sep_control).
                if reply[1] != 0 {
                    return Err(MboxError::SepResult(reply[1]));
                }
                return Ok(());
            }
            skipped += 1;
            if skipped >= 32 {
                return Err(MboxError::Flooded);
            }
        }
    }
}
