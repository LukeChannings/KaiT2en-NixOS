/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Apple T2 ANS2 inline-AES crypto read — shared UAPI for the out-of-tree
 * t2-nvme build and its userspace client (apps/t2-apfs-decrypt).
 *
 * Out-of-tree we cannot edit the kernel's installed <linux/nvme_ioctl.h>, so
 * the new ioctl lives here and is included by the patched ioctl.c.  The ioctl
 * number (0x4a) matches the in-tree form in
 * patches/currently-testing/nvme-t2-ans2-crypto-read (kept as the clean,
 * upstream-submittable variant).
 */
#ifndef NVME_T2_CRYPTO_H
#define NVME_T2_CRYPTO_H

#include <linux/types.h>
#include <linux/ioctl.h>

struct nvme_crypto_io {
	__u8	opcode;		/* must be 0x02 (nvme_cmd_read) */
	__u8	security_mode;	/* 0..3; 3 = 64B wrapped key (media key / VEK) */
	__u8	key_tag;	/* 0..15, CDW13[3:0] */
	__u8	rsvd3;
	__u32	nsid;
	__u64	slba;		/* starting LBA (4KiB LBAs on T2) */
	__u32	nlb;		/* number of blocks, 0-based (0 = 1 block) */
	__u32	data_len;	/* bytes of the user data buffer */
	__u64	addr;		/* user data buffer (decrypted output) */
	__u8	key[64];	/* wrapped key: {16B hdr 0x0001b061|32B|16B} */
};

#define NVME_IOCTL_CRYPTO_IO	_IOWR('N', 0x4a, struct nvme_crypto_io)

#endif /* NVME_T2_CRYPTO_H */
