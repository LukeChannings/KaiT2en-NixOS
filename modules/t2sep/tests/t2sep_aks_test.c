// SPDX-License-Identifier: GPL-2.0-only
/*
 * Host unit test for the t2sep AKS ep7 request wire format (Plan 34).
 *
 * This compiles the REAL driver builder from ../t2sep_aks.h on the host (with a
 * tiny kernel-type shim) and checks it emits the exact v2 GET_CAPABILITIES
 * frame the SEP accepts -- byte-identical to the proven userspace golden shared
 * with t2-sep-mint.py (test_get_capabilities_frame_golden) and sepctl
 * mailbox.rs (get_capabilities_frame_golden). A regression to the old v1
 * 0x48/version-1 header (which panics the SEP's MDMA DMA engine on a warm ep7)
 * fails either this test or the compile-time static_asserts in t2sep_aks.h.
 *
 * Build + run:  tests/run.sh   (or: cc -std=c11 t2sep_aks_test.c && ./a.out)
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* --- minimal kernel-type shim so t2sep_aks.h compiles unchanged on host --- */
typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef uint32_t __le32;
typedef uint64_t __le64;
#ifndef __packed
#define __packed __attribute__((packed))
#endif
#include <assert.h>		/* provides static_assert in C11 */

#include "../t2sep_aks.h"

/* --- compact SHA-256 (public domain, Brad Conte style) -------------------- */
struct sha256 {
	u8  data[64];
	u32 datalen;
	u64 bitlen;
	u32 state[8];
};
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static const u32 K256[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
	0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
	0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
	0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
	0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
	0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
	0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
	0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
	0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};
static void sha256_block(struct sha256 *c, const u8 *d)
{
	u32 a, b, e, f, g, h, i, t1, t2, m[64], cc, dd;

	for (i = 0; i < 16; i++)
		m[i] = (d[i * 4] << 24) | (d[i * 4 + 1] << 16) |
		       (d[i * 4 + 2] << 8) | d[i * 4 + 3];
	for (; i < 64; i++)
		m[i] = (ROR(m[i - 2], 17) ^ ROR(m[i - 2], 19) ^ (m[i - 2] >> 10)) +
		       m[i - 7] +
		       (ROR(m[i - 15], 7) ^ ROR(m[i - 15], 18) ^ (m[i - 15] >> 3)) +
		       m[i - 16];
	a = c->state[0]; b = c->state[1]; cc = c->state[2]; dd = c->state[3];
	e = c->state[4]; f = c->state[5]; g = c->state[6]; h = c->state[7];
	for (i = 0; i < 64; i++) {
		t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) +
		     ((e & f) ^ (~e & g)) + K256[i] + m[i];
		t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) +
		     ((a & b) ^ (a & cc) ^ (b & cc));
		h = g; g = f; f = e; e = dd + t1;
		dd = cc; cc = b; b = a; a = t1 + t2;
	}
	c->state[0] += a; c->state[1] += b; c->state[2] += cc; c->state[3] += dd;
	c->state[4] += e; c->state[5] += f; c->state[6] += g; c->state[7] += h;
}
static void sha256(const u8 *data, size_t len, u8 out[32])
{
	struct sha256 c = { .state = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372,
		0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 } };
	size_t i;

	for (i = 0; i < len; i++) {
		c.data[c.datalen++] = data[i];
		if (c.datalen == 64) {
			sha256_block(&c, c.data);
			c.bitlen += 512;
			c.datalen = 0;
		}
	}
	c.bitlen += (u64)c.datalen * 8;
	c.data[c.datalen++] = 0x80;
	if (c.datalen > 56) {
		while (c.datalen < 64)
			c.data[c.datalen++] = 0;
		sha256_block(&c, c.data);
		c.datalen = 0;
	}
	while (c.datalen < 56)
		c.data[c.datalen++] = 0;
	for (i = 0; i < 8; i++)
		c.data[56 + i] = (u8)(c.bitlen >> (56 - 8 * i));
	sha256_block(&c, c.data);
	for (i = 0; i < 8; i++)
		for (size_t j = 0; j < 4; j++)
			out[i * 4 + j] = (u8)(c.state[i] >> (24 - 8 * j));
}

/* --- the test ------------------------------------------------------------- */
static int fails;

static void check(int cond, const char *name)
{
	printf("%s %s\n", cond ? "ok  " : "FAIL", name);
	if (!cond)
		fails++;
}

static void to_hex(const u8 *b, size_t n, char *out)
{
	for (size_t i = 0; i < n; i++)
		sprintf(out + i * 2, "%02x", b[i]);
}

int main(void)
{
	/* Pinned clock shared with the mint/sepctl golden tests. */
	const u64 now_ns = 1700000000123456789ULL;
	/* The exact 0x64-byte GET_CAPABILITIES frame all three implementations
	 * must produce (header + result/selector/empty-blob body). */
	const char *golden =
		"500000002f0bd89eefbbe27e3a9825c9e72e87fd0200000040222018240a0600"
		"0000000000000000000000000000000000000000000000000000000000000000"
		"00000000000000000000000000f1536500000000000000000100000000000000"
		"00000000";
	u8 frame[T2SEP_AKS_CAP_REQUEST_SIZE];
	char hex[2 * sizeof(frame) + 1];

	memset(frame, 0, sizeof(frame));
	t2sep_aks_build_cap_request(frame, now_ns);

	/* builder must leave the digest window zero for the caller to fill */
	u8 zero16[16] = { 0 };
	check(memcmp(frame + 4, zero16, 16) == 0, "builder leaves digest zero");

	/* layout the SEP's AKS framing keys on (Plan 34.C) */
	check(sizeof(frame) == 0x64, "frame size 0x64");
	check(frame[0] == 0x50 && frame[1] == 0 && frame[2] == 0 && frame[3] == 0,
	      "length prefix == 0x50");
	check(frame[0x14] == 2 && frame[0x15] == 0, "version field == 2");

	/* fill the digest over [0x14, end] exactly as t2sep_aks_digest() does */
	u8 dg[32];
	sha256(frame + 0x14, sizeof(frame) - 0x14, dg);
	memcpy(frame + 4, dg, 16);

	to_hex(frame, sizeof(frame), hex);
	check(strcmp(hex, golden) == 0, "full frame matches cross-impl golden");
	if (strcmp(hex, golden) != 0) {
		printf("  got: %s\n", hex);
		printf("  exp: %s\n", golden);
	}

	printf(fails ? "\n%d check(s) FAILED\n" : "\nall checks passed\n", fails);
	return fails ? 1 : 0;
}
