/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * t2sep AKS (AppleKeyStore, ep7) request wire format -- version 2.
 *
 * Single source of truth for the request header the SEP's AKS framing layer
 * parses. Deliberately dependency-free (it only needs u8/u32/u64/__le32/__le64,
 * __packed, static_assert and offsetof from the includer) so it compiles both
 * in-kernel (t2sep_main.c) and in the host unit test (tests/t2sep_aks_test.c)
 * that exercises the real builder against the known-good golden vector.
 *
 * Plan 34 (SEPD/MDMA): a silent drift back to the old v1 0x48 / version-1
 * header mis-frames the request -- the SEP reads the body 8 bytes early, derives
 * a bogus sub-buffer length, and faults its MDMA DMA engine on a warm-alive ep7
 * (a deterministic ":SEPD/MDMA:" panic). The known-good userspace path
 * (t2-sep-mint.py / sepctl mailbox.rs, proven warm in HYPOTHESES 09.9) emits
 * exactly the layout below: length-prefix 0x50, version 2, usec_time @ 0x14,
 * clock_id at the tail (@ 0x48), total header 0x50 bytes.
 */
#ifndef T2SEP_AKS_H
#define T2SEP_AKS_H

#define T2SEP_AKS_GET_CAPABILITIES 0x4d
#define T2SEP_AKS_HEADER_VERSION   2
#define T2SEP_AKS_HEADER_SIZE      0x50
#define T2SEP_AKS_WIRE_HEADER_SIZE (sizeof(__le32) + T2SEP_AKS_HEADER_SIZE)
/* read-only cap request body: result u32 + selector u64 + empty-blob u32. */
#define T2SEP_AKS_CAP_REQUEST_BODY 0x10
#define T2SEP_AKS_CAP_REQUEST_SIZE \
	(T2SEP_AKS_WIRE_HEADER_SIZE + T2SEP_AKS_CAP_REQUEST_BODY)

struct t2sep_aks_header {
	u8 digest[16];
	__le32 version;
	__le64 usec_time;
	u8 reserved[44];
	__le64 clock_id;
} __packed;

/* Pin the v2 wire layout at compile time (Plan 34.C); v1 drift won't build. */
static_assert(sizeof(struct t2sep_aks_header) == T2SEP_AKS_HEADER_SIZE);
static_assert(T2SEP_AKS_HEADER_VERSION == 2);
static_assert(T2SEP_AKS_HEADER_SIZE == 0x50);
static_assert(T2SEP_AKS_WIRE_HEADER_SIZE == 0x54);
static_assert(T2SEP_AKS_CAP_REQUEST_SIZE == 0x64);
static_assert(offsetof(struct t2sep_aks_header, version) == 0x10);
static_assert(offsetof(struct t2sep_aks_header, usec_time) == 0x14);
static_assert(offsetof(struct t2sep_aks_header, clock_id) == 0x48);

/*
 * Portable little-endian stores. We write the wire bytes by hand (rather than
 * cpu_to_le / put_unaligned) so this header carries no kernel dependency and
 * the host test exercises byte-for-byte the same code the driver ships.
 */
static inline void t2sep_aks_put_le32(void *p, u32 v)
{
	u8 *b = p;

	b[0] = (u8)v;
	b[1] = (u8)(v >> 8);
	b[2] = (u8)(v >> 16);
	b[3] = (u8)(v >> 24);
}

static inline void t2sep_aks_put_le64(void *p, u64 v)
{
	t2sep_aks_put_le32(p, (u32)v);
	t2sep_aks_put_le32((u8 *)p + 4, (u32)(v >> 32));
}

/*
 * Lay out the read-only GET_CAPABILITIES request at the start of an OOL buffer
 * the caller has already zeroed over [buf, T2SEP_AKS_CAP_REQUEST_SIZE). The two
 * timestamp fields are both derived from a single nanosecond reading `ns`, the
 * same way the proven userspace path does (t2-sep-mint.py `time.time_ns()`):
 *   [0x00] u32  length prefix = header size (0x50)
 *   [0x04] u8[16] digest            (left zero; the caller fills it)
 *   [0x14] u32  version (= 2)
 *   [0x18] u64  usec_time (= ns / 1000)
 *   [0x20] u8[44] reserved          (zero)
 *   [0x4c] u64  clock_id  (= ns / 1000000000)
 *   [0x54] u32  result (= 0) + u64 selector (= 1) + u32 empty-blob len (= 0)
 */
static inline void t2sep_aks_build_cap_request(void *buf, u64 ns)
{
	struct t2sep_aks_header *h =
		(struct t2sep_aks_header *)((u8 *)buf + sizeof(__le32));
	u8 *body = (u8 *)buf + T2SEP_AKS_WIRE_HEADER_SIZE;

	t2sep_aks_put_le32(buf, T2SEP_AKS_HEADER_SIZE);
	t2sep_aks_put_le32(&h->version, T2SEP_AKS_HEADER_VERSION);
	t2sep_aks_put_le64(&h->usec_time, ns / 1000u);
	t2sep_aks_put_le64(&h->clock_id, ns / 1000000000u);
	/* h->reserved[] stays zero. */
	t2sep_aks_put_le32(body, 0);
	t2sep_aks_put_le64(body + sizeof(__le32), 1);
	t2sep_aks_put_le32(body + sizeof(__le32) + sizeof(__le64), 0);
}

#endif /* T2SEP_AKS_H */
