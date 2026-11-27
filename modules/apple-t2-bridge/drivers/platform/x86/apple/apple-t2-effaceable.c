// SPDX-License-Identifier: GPL-2.0
/*
 * Apple T2 effaceable-storage reader (read-only).
 *
 * The T2 keeps a small NOR "effaceable storage" unit that holds wrapped keys
 * as tagged "lockers". macOS reads it over the Buffer Copy Engine (BCE) via the
 * named message queues "OSXEffaceableMessageQueue" (host->T2) and
 * "gOSEffaceableMessageQueue" (T2->host); the on-NOR read command and the
 * locker format were reverse-engineered from the owner's own macOS
 * AppleEffaceableStorage / AppleEffaceableNOR (see the touch-id-re project,
 * HYPOTHESES 38.A/38.B, sep-re/plan38-*.md).
 *
 * This driver issues ONLY the effaceable READ command (opcode 3). It never
 * writes, erases or effaces a locker, and never talks to the SEP. It exposes
 * the raw unit and the individual lockers read-only under debugfs (root only),
 * so a userspace tool can pull the owner's own wrapped APFS media key
 * ("MODKEY" locker) for an interoperable Linux APFS mount.
 *
 * Copyright (C) 2026 touch-id-re (interoperability RE, owner's own hardware)
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/apple-t2-bridge.h>
#include <linux/auxiliary_bus.h>
#include <linux/completion.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/hex.h>
#include <linux/kstrtox.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>

/* effaceable unit + locker format (38.A: AppleEffaceableStorage) */
#define EFF_UNIT_SIZE	0x1000		/* getEffaceableStorageSize() */
#define EFF_HDR_SIZE	0x40		/* header before the locker list */
#define EFF_LK_MAGIC	0x4c6b		/* 'Lk' locker magic */
#define EFF_LK_DONE	0x444f4e45	/* 'DONE' sentinel tag */
#define EFF_TAG_MASK	0x7fffffff	/* top bit = protected/private locker */

/* BCE message-queue element counts + buffer sizes */
#define EFF_QUEUE_COUNT	4
#define EFF_CMD_SIZE	0x40		/* command message (fields up to 0x24) */
#define EFF_REP_SIZE	0x4000		/* reply buffer; T2 gOS response is a fixed 0x3000 (38.D) */

/*
 * READ command, as built by AppleBCENORFlashDevice::BuildCommandReadRegion
 * (38.A). Absolute field offsets within the command buffer:
 *   [0x00] u16  queue/channel id  (macOS: *(u16*)(dev+0xa0))
 *   [0x04] u32  class = 4
 *   [0x08] u16  opcode = 3 (READ)
 *   [0x0c] u64  region index
 *   [0x14] u64  offset within region
 *   [0x1c] u64  length
 */
#define EFF_CMD_OFF_QID		0x00
#define EFF_CMD_OFF_CLASS	0x04
#define EFF_CMD_OFF_OP		0x08
#define EFF_CMD_OFF_REGION	0x0c
#define EFF_CMD_OFF_OFFSET	0x14
#define EFF_CMD_OFF_LENGTH	0x1c
#define EFF_CMD_CLASS		4
#define EFF_CMD_OP_READ		3

static ushort eff_queue_id;
module_param_named(queue_id, eff_queue_id, ushort, 0444);
MODULE_PARM_DESC(queue_id, "effaceable command channel id (cmd+0x00); default 0");

static int eff_region;
module_param_named(region, eff_region, int, 0444);
MODULE_PARM_DESC(region, "NOR region holding the lockers. >=0 reads exactly that region. -1 = DISCOVER: handshake -> GetRegionCount -> read only the real regions 0..count-1 (38.J) -- this never touches a nonexistent region, so it does NOT wedge like the old blind 0..7 scan (38.F). 38.I showed the MODKEY is NOT in region 0, so use -1 (or a specific higher index) to find it.");

static uint eff_read_len = EFF_UNIT_SIZE;
module_param_named(read_len, eff_read_len, uint, 0444);
MODULE_PARM_DESC(read_len, "bytes to read per region (default 0x1000)");

static bool eff_handshake = true;
module_param_named(handshake, eff_handshake, bool, 0444);
MODULE_PARM_DESC(handshake, "issue ExchangeProtocolVersion before scanning (default Y; 38.I proved it SUCCEEDS with the 0x4000 buffer and is required macOS start setup -- it is the gate for region-count/size queries, not the empty-region-0 read)");

static bool eff_flush_en = true;
module_param_named(flush, eff_flush_en, bool, 0444);
MODULE_PARM_DESC(flush, "flush (abort) the BCE queues after each op + before teardown, so the T2 effaceable endpoint does not wedge across reads/reloads (default Y)");

struct eff_dev {
	struct device *dev;
	struct apple_bce *bce;
	struct apple_bce_cq *cq;
	struct apple_bce_sq *sq_cmd;	/* OSXEffaceableMessageQueue (host->T2) */
	struct apple_bce_sq *sq_rep;	/* gOSEffaceableMessageQueue (T2->host) */

	void *cmd;
	dma_addr_t cmd_dma;
	void *rep;
	dma_addr_t rep_dma;

	struct mutex io_lock;		/* serialises one read at a time */
	struct mutex scan_lock;		/* serialises a full region scan */
	struct completion reply;	/* signalled by the reply completion */
	u64 reply_size;			/* bytes the T2 wrote */
	int reply_status;

	/* runtime-tunable (debugfs); seeded from the module params */
	int cfg_region;			/* -1 = auto-scan 0..7 */
	u16 cfg_queue_id;		/* command qid (cmd+0x00) */

	/* parsed results, for debugfs */
	u8 unit[EFF_REP_SIZE];		/* holds the full raw reply for inspection */
	size_t unit_len;
	u8 modkey[EFF_UNIT_SIZE];
	size_t modkey_len;

	struct dentry *dbg;
};

/* ---- BCE completions ---------------------------------------------------- */

static void eff_cmd_completion(struct apple_bce_sq *sq)
{
	struct eff_dev *e = apple_bce_sq_priv(sq);
	struct apple_bce_completion *cd;

	/* The command submission just needs to be drained/acked. */
	while ((cd = apple_bce_sq_next_completion(sq))) {
		if (e)
			dev_info(e->dev, "cmd completion: status %d size %llu\n",
				 cd->status, cd->data_size);
		apple_bce_sq_complete(sq);
	}
}

static void eff_rep_completion(struct apple_bce_sq *sq)
{
	struct eff_dev *e = apple_bce_sq_priv(sq);
	struct apple_bce_completion *cd;

	while ((cd = apple_bce_sq_next_completion(sq))) {
		e->reply_status = cd->status;
		e->reply_size = cd->data_size;
		apple_bce_sq_complete(sq);
		complete(&e->reply);
	}
}

/* ---- BCE queue flush (anti-wedge flow-control) -------------------------- */

/*
 * Abort a queue's pending submissions on the T2 (BCE_CMD_FLUSH_MEMORY_QUEUE),
 * reclaiming our slots via the ABORTED completions the callbacks drain.
 *
 * Why this exists: the effaceable endpoint does NOT raise a completion on the
 * host->T2 command queue (observed: one successful read, never a cmd
 * completion -- 38.E), so that slot stays reserved forever, and an unanswered
 * (timed-out) read leaves the T2 mid-transaction. Worse, destroying the
 * queues on unload without first flushing leaves the T2 holding dangling
 * effaceable submissions, so the NEXT module load collides and every read
 * times out -- the cross-reload wedge seen in 38.E that a warm reset cleared.
 * Flushing after every op and before teardown keeps both sides clean.
 */
static void eff_flush(struct eff_dev *e, bool cmd, bool rep)
{
	if (!eff_flush_en)
		return;
	if (cmd)
		apple_bce_sq_flush(e->sq_cmd);
	if (rep)
		apple_bce_sq_flush(e->sq_rep);
	/* let the ABORTED completions drain + the T2 endpoint settle before the
	 * next transaction (the flush cmd completing does not guarantee the
	 * data-queue aborts have been processed yet). */
	msleep(20);
}

/* ---- one effaceable command (cmd already built in e->cmd) --------------- */

/*
 * Arm the T2->host reply buffer, submit the (already-built) command on the
 * host->T2 queue, and wait for the reply completion. Logs status + data_size
 * and hexdumps the head of the reply buffer so a failing run is diagnosable.
 * Flushes to keep the endpoint from wedging (see eff_flush). @tag names the
 * command for the log lines.
 */
static int eff_submit(struct eff_dev *e, const char *tag, size_t *out_len)
{
	unsigned long to = 1000;
	int ret;

	mutex_lock(&e->io_lock);

	/* pre-submit the reply buffer on the T2->host queue */
	memset(e->rep, 0, EFF_REP_SIZE);
	reinit_completion(&e->reply);
	e->reply_status = -1;
	e->reply_size = 0;
	if (apple_bce_sq_reserve(e->sq_rep, &to)) {
		ret = -EBUSY;
		goto out_fail;
	}
	apple_bce_sq_add(e->sq_rep, e->rep_dma, EFF_REP_SIZE);
	apple_bce_sq_submit(e->sq_rep);

	to = 1000;
	if (apple_bce_sq_reserve(e->sq_cmd, &to)) {
		ret = -EBUSY;
		goto out_fail;
	}
	apple_bce_sq_add(e->sq_cmd, e->cmd_dma, EFF_CMD_SIZE);
	apple_bce_sq_submit(e->sq_cmd);

	if (!wait_for_completion_timeout(&e->reply, msecs_to_jiffies(2000))) {
		dev_warn(e->dev, "%s: timed out\n", tag);
		ret = -ETIMEDOUT;
		goto out_fail;
	}
	dev_info(e->dev, "%s: reply status %d data_size %llu\n",
		 tag, e->reply_status, e->reply_size);
	print_hex_dump(KERN_INFO, "eff reply: ", DUMP_PREFIX_OFFSET, 16, 1,
		       e->rep, 0x40, false);
	if (e->reply_status != APPLE_BCE_STATUS_SUCCESS) {
		ret = -EIO;
		goto out_fail;
	}
	*out_len = min_t(size_t, e->reply_size, EFF_REP_SIZE);
	/* success: the reply slot was freed by its completion; reclaim the
	 * never-completed command slot so the next read starts clean. */
	eff_flush(e, true, false);
	mutex_unlock(&e->io_lock);
	return 0;

out_fail:
	/* leave no dangling submission on either queue, so the next read (and
	 * the next module load) start from a clean endpoint, not a wedged one. */
	eff_flush(e, true, true);
	mutex_unlock(&e->io_lock);
	return ret;
}

/* ---- one effaceable READ ------------------------------------------------ */

static int eff_read_region(struct eff_dev *e, u64 region, u64 off, u64 len,
			   size_t *out_len)
{
	char tag[48];

	if (len > EFF_REP_SIZE)
		return -EINVAL;

	/* build the READ command on the host->T2 queue */
	memset(e->cmd, 0, EFF_CMD_SIZE);
	put_unaligned_le16(e->cfg_queue_id, e->cmd + EFF_CMD_OFF_QID);
	put_unaligned_le32(EFF_CMD_CLASS, e->cmd + EFF_CMD_OFF_CLASS);
	put_unaligned_le16(EFF_CMD_OP_READ, e->cmd + EFF_CMD_OFF_OP);
	put_unaligned_le64(region, e->cmd + EFF_CMD_OFF_REGION);
	put_unaligned_le64(off, e->cmd + EFF_CMD_OFF_OFFSET);
	put_unaligned_le64(len, e->cmd + EFF_CMD_OFF_LENGTH);

	snprintf(tag, sizeof(tag), "read region %llu len %llu", region, len);
	return eff_submit(e, tag, out_len);
}

/*
 * ExchangeProtocolVersion (AppleBCENORFlashDevice::start): class=0, op=1,
 * payload@0xc = requested protocol version (1). macOS issues this before any
 * region read; probe whether the T2 effaceable endpoint requires it.
 */
static void eff_exchange_proto(struct eff_dev *e)
{
	size_t rlen = 0;

	memset(e->cmd, 0, EFF_CMD_SIZE);
	put_unaligned_le16(e->cfg_queue_id, e->cmd + EFF_CMD_OFF_QID);
	put_unaligned_le32(0, e->cmd + EFF_CMD_OFF_CLASS);
	put_unaligned_le16(1, e->cmd + EFF_CMD_OFF_OP);
	put_unaligned_le64(1, e->cmd + EFF_CMD_OFF_REGION); /* +0xc = version 1 */

	if (eff_submit(e, "ExchangeProtocolVersion", &rlen))
		return;
	dev_info(e->dev, "proto: numparams %u version %u\n",
		 get_unaligned_le16(e->rep + 8),
		 get_unaligned_le32(e->rep + 0xc));
}

/* ---- region discovery (faithful macOS start sequence, 38.H/38.J) -------- */

/*
 * GetRegionCount (AppleBCENORFlashDevice::BuildCommandGetRegionCount @0x1970c18):
 * command class 2, no payload. Reply envelope: numparams@+0x08 == 1,
 * count@+0x0c. macOS runs this (after ExchangeProtocolVersion) to learn how
 * many REAL regions exist, so reads never touch a nonexistent region -- which
 * is exactly what wedged the endpoint in 38.F. 38.I proved region 0 is empty,
 * so the MODKEY lives in a higher real region; this tells us the safe range.
 */
static int eff_get_region_count(struct eff_dev *e, u32 *count)
{
	size_t rlen = 0;
	u16 np;

	memset(e->cmd, 0, EFF_CMD_SIZE);
	put_unaligned_le16(e->cfg_queue_id, e->cmd + EFF_CMD_OFF_QID);
	put_unaligned_le32(2, e->cmd + EFF_CMD_OFF_CLASS); /* class 2 = GetRegionCount */

	if (eff_submit(e, "GetRegionCount", &rlen))
		return -EIO;
	np = get_unaligned_le16(e->rep + 8);
	if (np != 1) {
		dev_warn(e->dev, "GetRegionCount: numparams %u (expected 1)\n", np);
		return -EIO;
	}
	*count = get_unaligned_le32(e->rep + 0xc);
	dev_info(e->dev, "region count = %u\n", *count);
	return 0;
}

/*
 * GetRegionSize (BuildCommandGetRegionSize @0x1970c8e): command class 3,
 * (u16)1@+0x08, (u64)region@+0x0c. Reply: numparams@+0x08 == 1, size@+0x0c.
 * Used for logging + to bound the per-region read length.
 */
static int eff_get_region_size(struct eff_dev *e, u32 region, u64 *size)
{
	size_t rlen = 0;
	char tag[32];
	u16 np;

	memset(e->cmd, 0, EFF_CMD_SIZE);
	put_unaligned_le16(e->cfg_queue_id, e->cmd + EFF_CMD_OFF_QID);
	put_unaligned_le32(3, e->cmd + EFF_CMD_OFF_CLASS); /* class 3 = GetRegionSize */
	put_unaligned_le16(1, e->cmd + EFF_CMD_OFF_OP);     /* +0x08 = 1 */
	put_unaligned_le64(region, e->cmd + EFF_CMD_OFF_REGION); /* +0x0c = region */

	snprintf(tag, sizeof(tag), "GetRegionSize r%u", region);
	if (eff_submit(e, tag, &rlen))
		return -EIO;
	np = get_unaligned_le16(e->rep + 8);
	if (np != 1)
		return -EIO;
	*size = get_unaligned_le64(e->rep + 0xc);
	dev_info(e->dev, "region %u size = %llu (%#llx)\n", region, *size, *size);
	return 0;
}

/* ---- locate the Lk locker list + the MODKEY locker --------------------- */

/*
 * Find the 'Lk' locker list in a reply buffer. apple-bce writes the T2 reply
 * at the start of the submitted buffer, but the macOS path saw the unit at a
 * +0x1000 sub-offset; scan both the raw start and 0x1000 so run #1 does not
 * depend on which framing the T2 uses.
 */
static const u8 *eff_find_unit(const u8 *buf, size_t len, size_t *unit_len)
{
	static const size_t cand[] = { 0, 0x1000 };
	size_t i;

	for (i = 0; i < ARRAY_SIZE(cand); i++) {
		size_t base = cand[i];

		if (base + EFF_HDR_SIZE + 2 > len)
			continue;
		if (get_unaligned_le16(buf + base + EFF_HDR_SIZE) == EFF_LK_MAGIC) {
			*unit_len = min_t(size_t, len - base, EFF_UNIT_SIZE);
			return buf + base;
		}
	}
	return NULL;
}

/*
 * Is this locker's data the APFS media-key keybag? 38.A/36.F: the "APFS/
 * effaceable" keybag is ~0x400 bytes and its on-disk keybag version word is 2.
 * The keybag starts with a 0x20 obj_phys header, then kb_locker{ u16 version,
 * u16 nkeys, ... }, so version lives at offset 0x20.
 */
static bool eff_is_media_keybag(const u8 *data, u16 len)
{
	return len >= 0x22 && get_unaligned_le16(data + 0x20) == 2;
}

/* Walk {u16 magic, u16 len, u32 tag} + data; stop at 'DONE'. */
static void eff_parse_lockers(struct eff_dev *e, const u8 *unit, size_t len)
{
	size_t p = EFF_HDR_SIZE;

	e->modkey_len = 0;
	while (p + 8 <= len) {
		u16 magic = get_unaligned_le16(unit + p);
		u16 llen = get_unaligned_le16(unit + p + 2);
		u32 tag = get_unaligned_le32(unit + p + 4);
		const u8 *data = unit + p + 8;
		char t[5] = { (u8)tag, (u8)(tag >> 8), (u8)(tag >> 16),
			      (u8)(tag >> 24), 0 };

		if (magic != EFF_LK_MAGIC)
			break;
		if ((tag & EFF_TAG_MASK) == EFF_LK_DONE)
			break;
		if (p + 8 + llen > len)
			break;

		dev_info(e->dev, "locker '%s' (tag %#x) len %u%s\n", t, tag, llen,
			 eff_is_media_keybag(data, llen) ? " [media keybag]" : "");

		/*
		 * The APFS media-key locker (38.A names it MODKEY). The 4-byte
		 * tag can't hold the full name, so match a 'MODK' tag prefix OR,
		 * more reliably, the keybag shape. Every locker is also logged
		 * above and the full unit is dumped to debugfs, so the operator
		 * can confirm/override against sepctl's Fletcher64 check.
		 */
		if (!e->modkey_len &&
		    (!strncmp(t, "MODK", 4) || eff_is_media_keybag(data, llen))) {
			e->modkey_len = min_t(size_t, llen, EFF_UNIT_SIZE);
			memcpy(e->modkey, data, e->modkey_len);
		}
		p += 8 + llen;
	}
}

static int eff_scan(struct eff_dev *e)
{
	int r, rlo = 0, rhi = 0, ret = -ENODEV;
	size_t rlen, ulen;

	mutex_lock(&e->scan_lock);
	e->unit_len = 0;
	e->modkey_len = 0;

	/*
	 * Faithful macOS start sequence (38.H): ExchangeProtocolVersion BEFORE
	 * any region query/read. 38.I proved the handshake succeeds (numparams 1,
	 * version 1) and is required setup, though region 0 is still empty.
	 */
	if (eff_handshake)
		eff_exchange_proto(e);

	if (e->cfg_region >= 0) {
		/* manual override: read exactly the requested region. */
		rlo = rhi = e->cfg_region;
	} else {
		/*
		 * Discovery: ask the T2 how many REAL regions exist (38.J), so we
		 * read 0..count-1 and NEVER touch a nonexistent region -- which is
		 * exactly what wedged the endpoint in 38.F. 38.I showed the MODKEY
		 * is not in region 0, so the count-bounded sweep finds it safely.
		 */
		u32 count = 0;

		if (eff_get_region_count(e, &count) || count == 0) {
			dev_warn(e->dev, "region-count query failed; reading region 0 only\n");
			rlo = rhi = 0;
		} else {
			rlo = 0;
			rhi = min_t(u32, count, 8) - 1;
		}
	}

	dev_info(e->dev, "scan: region %d..%d, queue_id %u, read_len %u\n", rlo,
		 rhi, e->cfg_queue_id, eff_read_len);

	for (r = rlo; r <= rhi; r++) {
		const u8 *unit;
		u64 rsize = 0;
		u64 rl = eff_read_len;

		/* bound the read to the real region size when the T2 reports it. */
		if (!eff_get_region_size(e, r, &rsize) && rsize &&
		    rsize <= EFF_REP_SIZE - EFF_UNIT_SIZE)
			rl = rsize;

		if (eff_read_region(e, r, 0, rl, &rlen))
			continue;

		/* always expose the raw reply (so debugfs 'unit' is inspectable
		 * even when the Lk auto-locate misses). */
		e->unit_len = min_t(size_t, rlen, EFF_REP_SIZE);
		memcpy(e->unit, e->rep, e->unit_len);
		dev_info(e->dev, "region %d: raw reply %zu B stored to debugfs 'unit'\n",
			 r, e->unit_len);

		unit = eff_find_unit(e->rep, rlen, &ulen);
		if (!unit)
			continue;

		memcpy(e->unit, unit, ulen);
		e->unit_len = ulen;
		dev_info(e->dev, "effaceable lockers found in NOR region %d (%zu B)\n",
			 r, ulen);
		eff_parse_lockers(e, e->unit, ulen);
		if (e->modkey_len)
			dev_info(e->dev, "MODKEY locker read: %zu bytes\n",
				 e->modkey_len);
		else
			dev_warn(e->dev, "no MODKEY locker in the unit\n");
		ret = 0;
		goto out;
	}
	dev_warn(e->dev, "no 'Lk' locker list found in NOR regions %d..%d\n",
		 rlo, rhi);
out:
	mutex_unlock(&e->scan_lock);
	return ret;
}

/* ---- debugfs (root-only, read-only) ------------------------------------ */

static ssize_t eff_dbg_read(struct file *f, char __user *ubuf, size_t count,
			    loff_t *ppos, const u8 *data, size_t len)
{
	char *hex;
	ssize_t ret;

	if (!len)
		return 0;
	hex = kmalloc(len * 2 + 2, GFP_KERNEL);
	if (!hex)
		return -ENOMEM;
	bin2hex(hex, data, len);
	hex[len * 2] = '\n';
	ret = simple_read_from_buffer(ubuf, count, ppos, hex, len * 2 + 1);
	kfree(hex);
	return ret;
}

static ssize_t eff_modkey_read(struct file *f, char __user *u, size_t c, loff_t *p)
{
	struct eff_dev *e = f->private_data;

	return eff_dbg_read(f, u, c, p, e->modkey, e->modkey_len);
}
static ssize_t eff_unit_read(struct file *f, char __user *u, size_t c, loff_t *p)
{
	struct eff_dev *e = f->private_data;

	return eff_dbg_read(f, u, c, p, e->unit, e->unit_len);
}

static const struct file_operations eff_modkey_fops = {
	.owner = THIS_MODULE, .open = simple_open, .read = eff_modkey_read,
};
static const struct file_operations eff_unit_fops = {
	.owner = THIS_MODULE, .open = simple_open, .read = eff_unit_read,
};

/*
 * Re-run the read on demand for run-#1 framing tuning, without reloading the
 * module. Write e.g.:  echo 'region=0 qid=1' > scan   (tokens optional; a bare
 * integer is taken as the region; 'region=-1' re-enables the 0..7 auto-scan).
 */
static ssize_t eff_scan_write(struct file *f, const char __user *ubuf,
			      size_t count, loff_t *ppos)
{
	struct eff_dev *e = f->private_data;
	char buf[64], *p, *tok;
	int iv;
	u16 qv;

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';

	p = buf;
	while ((tok = strsep(&p, " \t\n"))) {
		if (!*tok)
			continue;
		if (!strncmp(tok, "region=", 7)) {
			if (!kstrtoint(tok + 7, 0, &iv))
				e->cfg_region = iv;
		} else if (!strncmp(tok, "qid=", 4)) {
			if (!kstrtou16(tok + 4, 0, &qv))
				e->cfg_queue_id = qv;
		} else if (!kstrtoint(tok, 0, &iv)) {
			e->cfg_region = iv;
		}
	}

	eff_scan(e);
	return count;
}

static const struct file_operations eff_scan_fops = {
	.owner = THIS_MODULE, .open = simple_open, .write = eff_scan_write,
};

/* ---- aux driver lifecycle ---------------------------------------------- */

static void eff_free_queues(struct eff_dev *e)
{
	if (e->rep)
		dma_free_coherent(apple_bce_dma_device(e->bce), EFF_REP_SIZE,
				  e->rep, e->rep_dma);
	if (e->cmd)
		dma_free_coherent(apple_bce_dma_device(e->bce), EFF_CMD_SIZE,
				  e->cmd, e->cmd_dma);
	if (e->sq_rep)
		apple_bce_sq_destroy(e->sq_rep);
	if (e->sq_cmd)
		apple_bce_sq_destroy(e->sq_cmd);
	if (e->cq)
		apple_bce_cq_destroy(e->cq);
}

static int eff_alloc_queues(struct eff_dev *e)
{
	struct device *dma = apple_bce_dma_device(e->bce);

	e->cq = apple_bce_cq_create(e->bce, EFF_QUEUE_COUNT);
	if (!e->cq)
		return -ENODEV;
	e->sq_cmd = apple_bce_sq_create(e->bce, e->cq,
					"OSXEffaceableMessageQueue",
					EFF_QUEUE_COUNT, DMA_TO_DEVICE,
					eff_cmd_completion, e);
	e->sq_rep = apple_bce_sq_create(e->bce, e->cq,
					"gOSEffaceableMessageQueue",
					EFF_QUEUE_COUNT, DMA_FROM_DEVICE,
					eff_rep_completion, e);
	if (!e->sq_cmd || !e->sq_rep)
		goto err;
	e->cmd = dma_alloc_coherent(dma, EFF_CMD_SIZE, &e->cmd_dma, GFP_KERNEL);
	e->rep = dma_alloc_coherent(dma, EFF_REP_SIZE, &e->rep_dma, GFP_KERNEL);
	if (!e->cmd || !e->rep)
		goto err;
	return 0;
err:
	eff_free_queues(e);
	return -ENODEV;
}

static int eff_probe(struct auxiliary_device *adev,
		     const struct auxiliary_device_id *id)
{
	struct eff_dev *e;
	int ret;

	e = devm_kzalloc(&adev->dev, sizeof(*e), GFP_KERNEL);
	if (!e)
		return -ENOMEM;
	e->dev = &adev->dev;
	e->bce = dev_get_platdata(&adev->dev);
	if (!e->bce)
		return -ENODEV;
	mutex_init(&e->io_lock);
	mutex_init(&e->scan_lock);
	init_completion(&e->reply);
	e->cfg_region = eff_region;
	e->cfg_queue_id = eff_queue_id;
	auxiliary_set_drvdata(adev, e);

	ret = eff_alloc_queues(e);
	if (ret)
		return ret;

	/* One read-only scan at probe; results live under debugfs. */
	eff_scan(e);

	e->dbg = debugfs_create_dir("apple_t2_effaceable", NULL);
	debugfs_create_file("modkey", 0400, e->dbg, e, &eff_modkey_fops);
	debugfs_create_file("unit", 0400, e->dbg, e, &eff_unit_fops);
	debugfs_create_file("scan", 0200, e->dbg, e, &eff_scan_fops);
	debugfs_create_u16("queue_id", 0600, e->dbg, &e->cfg_queue_id);
	return 0;
}

static void eff_remove(struct auxiliary_device *adev)
{
	struct eff_dev *e = auxiliary_get_drvdata(adev);

	debugfs_remove_recursive(e->dbg);
	/* abort any pending effaceable submission on the T2 BEFORE destroying
	 * the queues, so the endpoint does not carry dangling work into the
	 * next module load (the cross-reload wedge, 38.E). */
	if (e->sq_cmd && e->sq_rep)
		eff_flush(e, true, true);
	eff_free_queues(e);
}

static const struct auxiliary_device_id eff_ids[] = {
	{ .name = "apple_t2_bridge.effaceable" },
	{}
};
MODULE_DEVICE_TABLE(auxiliary, eff_ids);

static struct auxiliary_driver eff_aux_driver = {
	.name = "effaceable",
	.id_table = eff_ids,
	.probe = eff_probe,
	.remove = eff_remove,
};
module_auxiliary_driver(eff_aux_driver);

MODULE_DESCRIPTION("Apple T2 effaceable-storage reader (read-only)");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("APPLE_T2_BRIDGE");
