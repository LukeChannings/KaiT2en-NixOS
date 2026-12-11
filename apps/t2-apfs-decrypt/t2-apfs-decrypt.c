// SPDX-License-Identifier: GPL-2.0
// Copyright (C) 2026 Luke Channings <luke@channings.me>
//
// t2-apfs-decrypt — drive the Apple T2 ANS2 inline-AES engine from Linux, and
// a debug harness for pinning the on-wire crypto SQE encoding.
//
// Issues a read-only NVMe crypto READ via NVME_IOCTL_CRYPTO_IO (KaiT2en
// t2-nvme module): userspace supplies the raw CDW13 crypto selector and the
// exact 64 bytes for the 128-byte SQE's extended region (bytes 64..127). The
// ANS2 controller is meant to unwrap the key with its device key and
// AES-XTS-decrypt the block inline. Read-only / non-destructive (opcode 0x02).
//
// The first-guessed command shape (CDW13 = mode<<8|wrapped<<12, repacked
// key) read back ciphertext (no-op) — so this harness lets us sweep the
// encoding (CDW13 and the extended-region layout) and dump the on-wire SQE.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <errno.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/types.h>

struct nvme_crypto_io {
	__u8  opcode;
	__u8  flags;        // bit0 = dump SQE to dmesg
	__u8  rsvd[2];
	__u32 nsid;
	__u64 slba;
	__u32 nlb;
	__u32 cdw13;
	__u32 cdw14;         // CDW14 = AES-XTS tweak (reftag)
	__u32 data_len;
	__u32 ext_len;
	__u64 addr;
	__u8  ext[64];
};
#define NVME_IOCTL_CRYPTO_IO _IOWR('N', 0x4a, struct nvme_crypto_io)

#define LBA_SIZE 4096

static void usage(const char *p)
{
	fprintf(stderr,
"usage: %s --key <64B.bin> [options]\n"
"  --dev <path>     nvme namespace block device (default /dev/nvme0n1)\n"
"  --key <file>     64-byte wrapped key (op-0x32 reply bytes 0x08..0x48)\n"
"  --slba <n>       absolute namespace LBA (default 18777769 = nx_keylocker)\n"
"  --nlb <n>        CDW12 blocks, 0-based (default 0)\n"
"  --nsid <n>       namespace id (default 1)\n"
"  --layout <L>     extended-region layout from the key:\n"
"                     repack   = magic@+0, key[0x10:0x40]@+0x10 (macOS-RE, default)\n"
"                     verbatim = key[0:64] @ +0\n"
"                     body32   = key[0x10:0x30] @ +0 (32B unwrapped-style)\n"
"                     none     = no extended region\n"
"  --cdw13 <hex>    raw CDW13 (default 0x1300 = securityMode3<<8 | wrapped<<12)\n"
"  --cdw14 <n>      raw CDW14 = AES-XTS tweak (default 0; try paddr 18700963)\n"
"  --mode <n>       if --cdw13 unset: build cdw13 = tag|(mode<<8)|((mode==3)<<12)\n"
"  --tag <n>        key_tag (default 0)\n"
"  --dump           hex-dump the on-wire 128B SQE to dmesg (flags bit0)\n"
"  --out <file>     write the returned block\n"
"  --oracle <file>  encrypted on-disk block to diff against\n",
		p);
}

static int read_file(const char *path, uint8_t *buf, size_t len)
{
	FILE *f = fopen(path, "rb");
	if (!f) { perror(path); return -1; }
	size_t n = fread(buf, 1, len, f);
	fclose(f);
	if (n != len) { fprintf(stderr, "%s: want %zu got %zu\n", path, len, n); return -1; }
	return 0;
}

static void hexdump(const uint8_t *b, size_t n)
{
	for (size_t i = 0; i < n; i += 16) {
		printf("  %04zx: ", i);
		for (size_t j = 0; j < 16 && i + j < n; j++) printf("%02x ", b[i + j]);
		printf("\n");
	}
}

int main(int argc, char **argv)
{
	const char *dev = "/dev/nvme0n1", *keyf = NULL, *outf = NULL, *oraclef = NULL;
	const char *layout = "repack";
	uint64_t slba = 18777769ULL;
	unsigned nlb = 0, nsid = 1, mode = 3, tag = 0, dump = 0;
	long cdw13 = -1;
	uint64_t cdw14 = 0;

	for (int i = 1; i < argc; i++) {
		if      (!strcmp(argv[i], "--dev")    && i+1 < argc) dev = argv[++i];
		else if (!strcmp(argv[i], "--key")    && i+1 < argc) keyf = argv[++i];
		else if (!strcmp(argv[i], "--slba")   && i+1 < argc) slba = strtoull(argv[++i], 0, 0);
		else if (!strcmp(argv[i], "--nlb")    && i+1 < argc) nlb = strtoul(argv[++i], 0, 0);
		else if (!strcmp(argv[i], "--nsid")   && i+1 < argc) nsid = strtoul(argv[++i], 0, 0);
		else if (!strcmp(argv[i], "--layout") && i+1 < argc) layout = argv[++i];
		else if (!strcmp(argv[i], "--cdw13")  && i+1 < argc) cdw13 = strtol(argv[++i], 0, 0);
		else if (!strcmp(argv[i], "--cdw14")  && i+1 < argc) cdw14 = strtoull(argv[++i], 0, 0);
		else if (!strcmp(argv[i], "--mode")   && i+1 < argc) mode = strtoul(argv[++i], 0, 0);
		else if (!strcmp(argv[i], "--tag")    && i+1 < argc) tag = strtoul(argv[++i], 0, 0);
		else if (!strcmp(argv[i], "--dump")) dump = 1;
		else if (!strcmp(argv[i], "--out")    && i+1 < argc) outf = argv[++i];
		else if (!strcmp(argv[i], "--oracle") && i+1 < argc) oraclef = argv[++i];
		else { usage(argv[0]); return 2; }
	}
	if (!keyf) { usage(argv[0]); return 2; }

	uint8_t key[64];
	if (read_file(keyf, key, sizeof(key))) return 1;

	struct nvme_crypto_io io;
	memset(&io, 0, sizeof(io));
	if (!strcmp(layout, "repack")) {
		memcpy(io.ext + 0x00, key + 0x00, 4);    // magic word 0x0001b061
		memcpy(io.ext + 0x10, key + 0x10, 0x30); // 32B body + 16B tag
		io.ext_len = 64;
	} else if (!strcmp(layout, "verbatim")) {
		memcpy(io.ext, key, 64); io.ext_len = 64;
	} else if (!strcmp(layout, "body32")) {
		memcpy(io.ext, key + 0x10, 0x20); io.ext_len = 64;
	} else if (!strcmp(layout, "none")) {
		io.ext_len = 0;
	} else { fprintf(stderr, "bad --layout\n"); return 2; }

	if (cdw13 < 0)
		cdw13 = (long)(tag | (mode << 8) | ((mode == 3 ? 1u : 0u) << 12));

	size_t len = (size_t)(nlb + 1) * LBA_SIZE;
	uint8_t *buf = NULL;
	if (posix_memalign((void **)&buf, 4096, len)) { perror("posix_memalign"); return 1; }
	memset(buf, 0, len);

	io.opcode = 0x02;
	io.flags = dump ? 1 : 0;
	io.nsid = nsid;
	io.slba = slba;
	io.nlb = nlb;
	io.cdw13 = (uint32_t)cdw13;
	io.cdw14 = (uint32_t)cdw14;
	io.data_len = (uint32_t)len;
	io.addr = (uint64_t)(uintptr_t)buf;

	printf("crypto READ dev=%s slba=%llu nlb=%u nsid=%u layout=%s cdw13=0x%x cdw14=%u ext_len=%u dump=%u\n",
	       dev, (unsigned long long)slba, nlb, nsid, layout, io.cdw13, io.cdw14, io.ext_len, dump);

	int fd = open(dev, O_RDONLY);
	if (fd < 0) { perror(dev); free(buf); return 1; }
	int rc = ioctl(fd, NVME_IOCTL_CRYPTO_IO, &io);
	int e = errno;
	close(fd);
	if (rc) {
		fprintf(stderr, "ioctl failed rc=%d errno=%d(%s) nvme_status=0x%x\n", rc, e, strerror(e), rc);
		free(buf); return 1;
	}
	printf("ioctl OK (status 0)\nfirst 64 bytes:\n");
	hexdump(buf, 64);

	int decrypted = -1;
	if (oraclef) {
		uint8_t *orc = malloc(len);
		if (orc && !read_file(oraclef, orc, len))
			decrypted = memcmp(orc, buf, len) ? 1 : 0;
		free(orc);
		printf(decrypted == 0 ? "RESULT: IDENTICAL to oracle (no decryption)\n"
		     : decrypted == 1 ? "RESULT: DIFFERS from oracle (decryption happened!)\n"
		     : "RESULT: oracle read failed\n");
	}
	uint16_t v0 = buf[0] | (buf[1] << 8), v20 = buf[0x20] | (buf[0x21] << 8);
	printf("kl_version @0x00=%u @0x20=%u %s\n", v0, v20,
	       (v0 == 2 || v20 == 2) ? "<-- kl_version==2 (keylocker decrypted!)" : "");

	if (outf) {
		FILE *f = fopen(outf, "wb");
		if (f) { fwrite(buf, 1, len, f); fclose(f); printf("wrote %s\n", outf); }
	}
	free(buf);
	return (decrypted == 1 || v0 == 2 || v20 == 2) ? 0 : 1;
}
