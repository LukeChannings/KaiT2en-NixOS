// SPDX-License-Identifier: GPL-2.0
//
// t2-apfs-decrypt — drive the Apple T2 ANS2 inline-AES engine from Linux.
//
// Issues a single read-only NVMe crypto READ (NVME_IOCTL_CRYPTO_IO, added by
// the KaiT2en nvme patch patches/currently-testing/nvme-t2-ans2-crypto-read)
// carrying a 64-byte wrapped key inline in the 128-byte SQE.  The ANS2
// controller unwraps the key with its device key and AES-XTS-decrypts the
// block, so the returned buffer is plaintext even though a raw /dev/nvme0n1p2
// read of the same LBA is ciphertext.
//
// This is the Plan 39 M2 tracer: one block, read-only, non-destructive.
// It never issues a write/format/admin command.
//
// Default target is the APFS container keybag block nx_keylocker
// (paddr 18700963, a 4096-byte LBA) with the op-0x32 wrapped container media
// key (securityMode 3).  Success = the output differs from the encrypted
// oracle AND parses as an APFS keybag (kl_version == 2).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <errno.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <linux/types.h>

// Keep in sync with include/uapi/linux/nvme_ioctl.h in the KaiT2en nvme patch.
struct nvme_crypto_io {
	__u8	opcode;		// must be 0x02 (read)
	__u8	security_mode;	// 0..3; 3 = 64B wrapped key
	__u8	key_tag;	// 0..15, CDW13[3:0]
	__u8	rsvd3;
	__u32	nsid;
	__u64	slba;
	__u32	nlb;		// 0-based
	__u32	data_len;
	__u64	addr;
	__u8	key[64];
};
#define NVME_IOCTL_CRYPTO_IO _IOWR('N', 0x4a, struct nvme_crypto_io)

#define LBA_SIZE   4096
#define NX_KEYLOCKER_PADDR 18700963ULL	// Plan 38 §R; 4KiB-LBA units

static void usage(const char *p)
{
	fprintf(stderr,
"usage: %s --key <64B.bin> [options]\n"
"  --dev <path>     nvme namespace block device (default /dev/nvme0n1)\n"
"  --key <file>     64-byte wrapped key (op-0x32 reply bytes 0x08..0x48)\n"
"  --slba <n>       starting LBA (default %llu = nx_keylocker)\n"
"  --nlb <n>        blocks, 0-based (default 0 = 1 block)\n"
"  --mode <n>       securityMode 0..3 (default 3 = wrapped media key)\n"
"  --tag <n>        key_tag 0..15 (default 0)\n"
"  --nsid <n>       namespace id (default 1)\n"
"  --out <file>     write the returned block(s)\n"
"  --oracle <file>  encrypted on-disk block to diff against (e.g. keylocker.bin)\n",
		p, (unsigned long long)NX_KEYLOCKER_PADDR);
}

static int read_file(const char *path, uint8_t *buf, size_t len)
{
	FILE *f = fopen(path, "rb");
	if (!f) { perror(path); return -1; }
	size_t n = fread(buf, 1, len, f);
	fclose(f);
	if (n != len) {
		fprintf(stderr, "%s: expected %zu bytes, got %zu\n", path, len, n);
		return -1;
	}
	return 0;
}

static void hexdump(const uint8_t *b, size_t n)
{
	for (size_t i = 0; i < n; i += 16) {
		printf("  %04zx: ", i);
		for (size_t j = 0; j < 16 && i + j < n; j++)
			printf("%02x ", b[i + j]);
		printf("\n");
	}
}

int main(int argc, char **argv)
{
	const char *dev = "/dev/nvme0n1";
	const char *keyf = NULL, *outf = NULL, *oraclef = NULL;
	uint64_t slba = NX_KEYLOCKER_PADDR;
	unsigned nlb = 0, mode = 3, tag = 0, nsid = 1;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--dev") && i + 1 < argc) dev = argv[++i];
		else if (!strcmp(argv[i], "--key") && i + 1 < argc) keyf = argv[++i];
		else if (!strcmp(argv[i], "--slba") && i + 1 < argc) slba = strtoull(argv[++i], 0, 0);
		else if (!strcmp(argv[i], "--nlb") && i + 1 < argc) nlb = strtoul(argv[++i], 0, 0);
		else if (!strcmp(argv[i], "--mode") && i + 1 < argc) mode = strtoul(argv[++i], 0, 0);
		else if (!strcmp(argv[i], "--tag") && i + 1 < argc) tag = strtoul(argv[++i], 0, 0);
		else if (!strcmp(argv[i], "--nsid") && i + 1 < argc) nsid = strtoul(argv[++i], 0, 0);
		else if (!strcmp(argv[i], "--out") && i + 1 < argc) outf = argv[++i];
		else if (!strcmp(argv[i], "--oracle") && i + 1 < argc) oraclef = argv[++i];
		else { usage(argv[0]); return 2; }
	}
	if (!keyf) { usage(argv[0]); return 2; }

	uint8_t key[64];
	if (read_file(keyf, key, sizeof(key)))
		return 1;
	printf("key[0:4] = %02x %02x %02x %02x (expect 61 b0 01 00 = 0x0001b061 hdr)\n",
	       key[0], key[1], key[2], key[3]);

	size_t len = (size_t)(nlb + 1) * LBA_SIZE;
	uint8_t *buf = NULL;
	if (posix_memalign((void **)&buf, 4096, len)) { perror("posix_memalign"); return 1; }
	memset(buf, 0, len);

	int fd = open(dev, O_RDONLY);
	if (fd < 0) { perror(dev); free(buf); return 1; }

	struct nvme_crypto_io io;
	memset(&io, 0, sizeof(io));
	io.opcode = 0x02;			// READ, read-only by construction
	io.security_mode = (uint8_t)mode;
	io.key_tag = (uint8_t)tag;
	io.nsid = nsid;
	io.slba = slba;
	io.nlb = nlb;
	io.data_len = (uint32_t)len;
	io.addr = (uint64_t)(uintptr_t)buf;
	memcpy(io.key, key, 64);

	printf("crypto READ: dev=%s nsid=%u slba=%llu nlb=%u mode=%u tag=%u len=%zu\n",
	       dev, nsid, (unsigned long long)slba, nlb, mode, tag, len);

	int rc = ioctl(fd, NVME_IOCTL_CRYPTO_IO, &io);
	int saved = errno;
	close(fd);
	if (rc) {
		fprintf(stderr, "ioctl NVME_IOCTL_CRYPTO_IO failed: rc=%d errno=%d (%s) nvme_status=0x%x\n",
			rc, saved, strerror(saved), rc);
		fprintf(stderr, "(positive rc = NVMe completion status; STOP and re-check mode/key/LBA)\n");
		free(buf);
		return 1;
	}
	printf("ioctl OK (completion status 0)\n");

	printf("returned block, first 64 bytes:\n");
	hexdump(buf, 64);

	int ok = 1;

	if (oraclef) {
		uint8_t *orc = malloc(len);
		if (orc && !read_file(oraclef, orc, len)) {
			if (!memcmp(orc, buf, len)) {
				printf("FAIL: output IDENTICAL to oracle %s -> NOT decrypted\n", oraclef);
				ok = 0;
			} else {
				printf("PASS: output DIFFERS from encrypted oracle (decryption happened)\n");
			}
		}
		free(orc);
	}

	// APFS keybag self-check: kb_locker.kl_version == 2, typically after the
	// 32-byte obj_phys header (offset 0x20), occasionally at 0x00.
	uint16_t v0 = (uint16_t)(buf[0x00] | (buf[0x01] << 8));
	uint16_t v20 = (uint16_t)(buf[0x20] | (buf[0x21] << 8));
	printf("kl_version candidates: @0x00=%u @0x20=%u\n", v0, v20);
	if (v20 == 2 || v0 == 2)
		printf("PASS: APFS keybag kl_version == 2 (nx_keylocker decrypted)\n");
	else
		printf("note: no kl_version==2 at 0x00/0x20; inspect --out dump "
		       "(layout may differ for non-keylocker LBAs)\n");

	if (outf) {
		FILE *f = fopen(outf, "wb");
		if (f) { fwrite(buf, 1, len, f); fclose(f); printf("wrote %s\n", outf); }
		else perror(outf);
	}

	free(buf);
	return ok ? 0 : 1;
}
