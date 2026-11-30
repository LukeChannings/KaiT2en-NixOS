/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (C) 2026 Luke Channings <luke@channings.me> */
/*
 * Apple T2 ANS2 inline-AES crypto read — shared UAPI for the out-of-tree
 * t2-nvme build and its userspace client (apps/t2-apfs-decrypt).
 *
 * DEBUG-HARNESS form: userspace supplies the raw CDW13 crypto selector and the
 * exact 64 bytes that go into the 128-byte SQE's extended region (bytes
 * 64..127), so the on-wire crypto encoding can be swept from userspace without
 * rebooting. `flags` bit0 asks the kernel to hex-dump the on-wire SQE to dmesg.
 * Read-only: the kernel forces opcode READ (0x02).
 */
#ifndef NVME_T2_CRYPTO_H
#define NVME_T2_CRYPTO_H

#include <linux/types.h>
#include <linux/ioctl.h>

struct nvme_crypto_io {
	__u8	opcode;		/* must be 0x02 (nvme_cmd_read) */
	__u8	flags;		/* bit0 = dump the 128B SQE to dmesg */
	__u8	rsvd[2];
	__u32	nsid;
	__u64	slba;		/* absolute namespace LBA (4KiB LBAs on T2) */
	__u32	nlb;		/* CDW12 NLB, 0-based (0 = 1 block) */
	__u32	cdw13;		/* raw CDW13 crypto selector */
	__u32	cdw14;		/* raw CDW14 = AES-XTS tweak (reftag); EFI sets paddr */
	__u32	data_len;	/* bytes of the user data buffer */
	__u32	ext_len;	/* bytes of ext[] to place (<= 64) */
	__u64	addr;		/* user data buffer (decrypted output) */
	__u8	ext[64];	/* verbatim SQE bytes 64..127 */
};

#define NVME_IOCTL_CRYPTO_IO	_IOWR('N', 0x4a, struct nvme_crypto_io)

#endif /* NVME_T2_CRYPTO_H */
