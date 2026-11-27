// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 André Eikmeyer <andre.eikmeyer@kait2en.org>
 *
 * Apple T2 Secure Enclave Processor PCI transport.
 *
 * Reaches the SEP mailbox on device 106b:1802 and, with register_ool=1,
 * exposes /dev/t2sep for opaque request/response exchanges with the
 * AppleKeyStore endpoint. Nothing in KAIT2EN consumes it yet, so it is not
 * shipped and does not autoload; see README.md.
 */

#include <linux/device.h>
#include <linux/ctype.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/iommu.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/sizes.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#include <crypto/hash.h>
#include <crypto/sha2.h>

#include "t2sep_mailbox.h"
#include "t2sep_uapi.h"
#include "t2sep_aks.h"	/* AKS v2 wire format (shared with tests/) */

#define T2SEP_VENDOR_ID   0x106b
#define T2SEP_DEVICE_ID   0x1802
#define T2SEP_MAILBOX_BAR 4
#define T2SEP_DMA_BITS    32
#define T2SEP_OOL_SIZE    SZ_16K

#define T2SEP_CONTROL_ENDPOINT 0
#define T2SEP_AKS_ENDPOINT     7
#define T2SEP_SCRD_ENDPOINT    10
#define T2SEP_OOL_SLOTS        2
#define T2SEP_SET_OOL_IN       2
#define T2SEP_SET_OOL_OUT      3
#define T2SEP_OOL_TOTAL        (T2SEP_OOL_SLOTS * 2 * T2SEP_OOL_SIZE)
#define T2SEP_CONTROL_TIMEOUT  5000
#define T2SEP_PROBE_TIMEOUT    500
#define T2SEP_PROBE_SETTLE_MS  250
#define T2SEP_MAX_SKIPPED      32
#define T2SEP_DISCOVERY_ENDPOINT 0xfd
#define T2SEP_DISCOVERY_MAX      32
#define T2SEP_DISCOVERY_BATCH    64
#define T2SEP_DISCOVERY_POLL_MS  10
#define T2SEP_DISCOVERY_MAX_MS   60000

#define T2SEP_IOP_RESET          0x8040
#define T2SEP_IOP_RUN            0x8048
#define T2SEP_IOP_CONTROL        0x8028
#define T2SEP_IOP_CONTROL_START  5

#define T2SEP_TESTING_ENDPOINT   0x0f
#define T2SEP_TEST_QUERY         0x09
#define T2SEP_TEST_SEQUENCE      1

/* AKS ep7 wire format (constants, struct, layout guards, request builder) is
 * defined once in t2sep_aks.h so the host unit test can exercise it directly. */

struct t2sep_discovery_entry {
	u32 name;
	u32 aux;
	u8 endpoint;
	u8 opcode;
	bool valid;
};

struct t2sep_ool {
	u8 endpoint;
	void *in;
	dma_addr_t in_dma;
	void *out;
	dma_addr_t out_dma;
	bool in_registered;
	bool out_registered;
};

struct t2sep_device {
	struct pci_dev *pdev;
	void __iomem *bar;
	struct t2sep_mailbox mailbox;
	struct mutex mailbox_lock;
	struct mutex discovery_lock;
	struct delayed_work discovery_work;
	unsigned long discovery_deadline;
	struct t2sep_discovery_entry discovery[T2SEP_DISCOVERY_MAX];
	u32 discovery_messages;
	u32 discovery_unknown_messages;
	bool discovery_complete;
	bool sep_start_issued;
	bool testing_complete;
	bool testing_error;
	u8 testing_reply_code;
	u32 testing_reply_word1;
	u32 testing_reply_word2;
	bool control_complete;
	u32 control_result;
	struct t2sep_ool ool[T2SEP_OOL_SLOTS];
	bool ool_pool;
	void *ool_pool_base;
	phys_addr_t ool_pool_phys;
	bool ool_dma_retained;
	bool exchange_poisoned;
	bool capabilities_complete;
	u64 capabilities;
	u16 capabilities_reply_length;
	struct miscdevice miscdev;
	bool miscdev_registered;
	bool early_bme_msi;
	int msi_vectors;
};

static bool register_ool;
module_param(register_ool, bool, 0400);
MODULE_PARM_DESC(register_ool,
	"Register 16 KiB input/output buffers for endpoints 7 and 10 (default: false)");

static bool probe_capabilities;
module_param(probe_capabilities, bool, 0400);
MODULE_PARM_DESC(probe_capabilities,
	"Issue one read-only AKS capability query after OOL registration (default: false)");

static unsigned long long ool_phys;
module_param(ool_phys, ullong, 0400);
MODULE_PARM_DESC(ool_phys,
	"Physical base of a pre-reserved, SEP-reachable OOL DMA region (reserve it out of RAM with memmap=64K$<addr>, addr below the SEP's MDMA reach). 0 (default): allocate a pinned low shared-RAM buffer instead.");

static uint discovery_window_ms;
module_param(discovery_window_ms, uint, 0400);
MODULE_PARM_DESC(discovery_window_ms,
	"Passively collect SEP discovery advertisements for up to 60000 ms (default: 0)");

static bool start_sep;
module_param(start_sep, bool, 0400);
MODULE_PARM_DESC(start_sep,
	"Start the SEP IOP using the recovered Apple Intel startup sequence (default: false)");

static bool probe_testing;
module_param(probe_testing, bool, 0400);
MODULE_PARM_DESC(probe_testing,
	"Issue Apple's read-only EP_TESTING query-tests header request (default: false)");

static bool probe_control;
module_param(probe_control, bool, 0400);
MODULE_PARM_DESC(probe_control,
	"Issue Apple's side-effect-free endpoint-0 control NOP (default: false)");

static bool early_busmaster_msi;
module_param(early_busmaster_msi, bool, 0400);
MODULE_PARM_DESC(early_busmaster_msi,
	"Before observing, fully enable the SEP PCIe function like macOS does: set Bus-Master "
	"and program the function MSI capability (pci_set_master + pci_alloc_irq_vectors). This "
	"supplies the host-side function-enable (Bus-Master for upstream MemWr, MSI for the "
	"advertisement doorbell) that every prior cold Linux test omitted (plan 15.6b). No IRQ "
	"handler is attached and no DMA buffers are registered; intended with discovery_window_ms "
	"for the passive advertise-trigger probe (default: false)");

static void t2sep_record_discovery(struct t2sep_device *sep,
				   const struct t2sep_message *message);

static void t2sep_start_iop(struct t2sep_device *sep)
{
	/* IOP startup: clear reset, run, then start. */
	writel(0, sep->bar + T2SEP_IOP_RESET);
	writel(1, sep->bar + T2SEP_IOP_RUN);
	wmb();
	writel(T2SEP_IOP_CONTROL_START, sep->bar + T2SEP_IOP_CONTROL);
	/* Flush posted PCI writes before returning to the discovery poller. */
	readl(sep->bar + T2SEP_IOP_CONTROL);
	sep->sep_start_issued = true;
	dev_info(&sep->pdev->dev,
		 "issued Apple SEP IOP startup sequence\n");
}

static int t2sep_probe_testing(struct t2sep_device *sep)
{
	struct t2sep_message request = { };
	struct t2sep_message reply;
	unsigned int skipped = 0;
	u8 endpoint;
	u8 sequence;
	int ret;

	/* Test query: endpoint, command, sequence, zero payload. */
	request.word[0] = T2SEP_TESTING_ENDPOINT |
		(T2SEP_TEST_QUERY << 8) | (T2SEP_TEST_SEQUENCE << 16);

	mutex_lock(&sep->mailbox_lock);
	ret = t2sep_mailbox_send(&sep->mailbox, &request,
				 T2SEP_CONTROL_TIMEOUT);
	if (ret)
		goto out_unlock;

	for (;;) {
		ret = t2sep_mailbox_receive(&sep->mailbox, &reply,
					      T2SEP_CONTROL_TIMEOUT);
		if (ret)
			goto out_unlock;
		endpoint = reply.word[0] & 0xff;
		sequence = (reply.word[0] >> 8) & 0x7f;
		if (endpoint == T2SEP_TESTING_ENDPOINT &&
		    sequence == T2SEP_TEST_SEQUENCE)
			break;
		t2sep_record_discovery(sep, &reply);
		if (++skipped == T2SEP_MAX_SKIPPED) {
			ret = -EOVERFLOW;
			goto out_unlock;
		}
	}

	sep->testing_error = !!(reply.word[0] & BIT(15));
	sep->testing_reply_code = (reply.word[0] >> 16) & 0xff;
	sep->testing_reply_word1 = reply.word[1];
	sep->testing_reply_word2 = reply.word[2];
	sep->testing_complete = true;
	dev_info(&sep->pdev->dev,
		 "SEP testing query replied: error=%u code=%u word1=%#x word2=%#x\n",
		 sep->testing_error, sep->testing_reply_code,
		 sep->testing_reply_word1, sep->testing_reply_word2);

out_unlock:
	mutex_unlock(&sep->mailbox_lock);
	return ret;
}

static int t2sep_probe_control(struct t2sep_device *sep)
{
	struct t2sep_message request = { };
	struct t2sep_message reply;
	unsigned int skipped = 0;
	u8 endpoint;
	u8 tag = 1;
	int ret;

	/* Control NOP: zero message plus the tag. */
	request.word[0] = tag << 8;

	mutex_lock(&sep->mailbox_lock);
	ret = t2sep_mailbox_send(&sep->mailbox, &request,
				 T2SEP_CONTROL_TIMEOUT);
	if (ret)
		goto out_unlock;

	for (;;) {
		ret = t2sep_mailbox_receive(&sep->mailbox, &reply,
					      T2SEP_CONTROL_TIMEOUT);
		if (ret)
			goto out_unlock;
		endpoint = reply.word[0] & 0xff;
		if (endpoint == T2SEP_CONTROL_ENDPOINT &&
		    ((reply.word[0] >> 8) & 0xff) == tag)
			break;
		t2sep_record_discovery(sep, &reply);
		if (++skipped == T2SEP_MAX_SKIPPED) {
			ret = -EOVERFLOW;
			goto out_unlock;
		}
	}

	sep->control_result = reply.word[1];
	sep->control_complete = true;
	dev_info(&sep->pdev->dev,
		 "SEP control NOP replied: result=%#x word2=%#x word3=%#x\n",
		 sep->control_result, reply.word[2], reply.word[3]);
	if (sep->control_result)
		ret = -EREMOTEIO;

out_unlock:
	mutex_unlock(&sep->mailbox_lock);
	return ret;
}

static bool t2sep_fourcc_printable(u32 value)
{
	unsigned int shift;

	for (shift = 0; shift < 32; shift += 8) {
		u8 byte = value >> shift;

		if (!isascii(byte) || byte < 0x20)
			return false;
	}
	return true;
}

static void t2sep_format_fourcc(u32 value, char text[5])
{
	text[0] = value;
	text[1] = value >> 8;
	text[2] = value >> 16;
	text[3] = value >> 24;
	text[4] = '\0';
}

static void t2sep_record_discovery(struct t2sep_device *sep,
				   const struct t2sep_message *message)
{
	u8 wire_endpoint = message->word[0] & 0xff;
	u8 opcode = (message->word[0] >> 16) & 0xff;
	u8 runtime_endpoint = message->word[0] >> 24;
	u32 name = message->word[1];
	char fourcc[5];
	int free_slot = -1;
	int i;

	mutex_lock(&sep->discovery_lock);
	if (wire_endpoint != T2SEP_DISCOVERY_ENDPOINT) {
		sep->discovery_unknown_messages++;
		goto out_unlock;
	}
	sep->discovery_messages++;
	if ((opcode != 0 && opcode != 1) || !t2sep_fourcc_printable(name)) {
		dev_dbg(&sep->pdev->dev,
			"discovery message opcode=%u endpoint=%u name=%#x aux=%#x\n",
			opcode, runtime_endpoint, name, message->word[2]);
		goto out_unlock;
	}

	for (i = 0; i < T2SEP_DISCOVERY_MAX; i++) {
		if (!sep->discovery[i].valid) {
			if (free_slot < 0)
				free_slot = i;
			continue;
		}
		if (sep->discovery[i].name == name ||
		    sep->discovery[i].endpoint == runtime_endpoint) {
			free_slot = i;
			break;
		}
	}
	if (free_slot >= 0) {
		sep->discovery[free_slot].name = name;
		sep->discovery[free_slot].aux = message->word[2];
		sep->discovery[free_slot].endpoint = runtime_endpoint;
		sep->discovery[free_slot].opcode = opcode;
		sep->discovery[free_slot].valid = true;
	}

	t2sep_format_fourcc(name, fourcc);
	dev_info(&sep->pdev->dev,
		 "discovered SEP service '%s' at runtime endpoint %u (opcode=%u aux=%#x)\n",
		 fourcc, runtime_endpoint, opcode, message->word[2]);
out_unlock:
	mutex_unlock(&sep->discovery_lock);
}

static void t2sep_discovery_work(struct work_struct *work)
{
	struct t2sep_device *sep = container_of(to_delayed_work(work),
						struct t2sep_device,
						discovery_work);
	struct t2sep_message message;
	unsigned int count;

	mutex_lock(&sep->mailbox_lock);
	for (count = 0; count < T2SEP_DISCOVERY_BATCH; count++) {
		if (t2sep_mailbox_try_receive(&sep->mailbox, &message))
			break;
		t2sep_record_discovery(sep, &message);
	}
	mutex_unlock(&sep->mailbox_lock);

	if (time_before(jiffies, sep->discovery_deadline)) {
		schedule_delayed_work(&sep->discovery_work,
				      msecs_to_jiffies(T2SEP_DISCOVERY_POLL_MS));
		return;
	}
	mutex_lock(&sep->discovery_lock);
	sep->discovery_complete = true;
	dev_info(&sep->pdev->dev,
		 "passive discovery complete: advertisements=%u other_messages=%u\n",
		 sep->discovery_messages, sep->discovery_unknown_messages);
	mutex_unlock(&sep->discovery_lock);
}

static int t2sep_control(struct t2sep_device *sep, u8 endpoint_id, u8 opcode, u8 tag,
			 dma_addr_t dma, size_t size, bool *posted)
{
	struct t2sep_message request = { };
	struct t2sep_message reply;
	unsigned int skipped = 0;
	u8 endpoint;
	u8 reply_tag;
	int ret;

	*posted = false;
	if (!IS_ALIGNED(dma, PAGE_SIZE) || dma >> T2SEP_DMA_BITS || size > U32_MAX)
		return -ERANGE;

	/* High byte names the endpoint receiving the registered buffers. */
	request.word[0] = T2SEP_CONTROL_ENDPOINT | (tag << 8) |
		(opcode << 16) | (endpoint_id << 24);
	request.word[1] = lower_32_bits(dma >> PAGE_SHIFT);
	request.word[2] = size;

	mutex_lock(&sep->mailbox_lock);
	ret = t2sep_mailbox_send(&sep->mailbox, &request,
				 T2SEP_CONTROL_TIMEOUT);
	if (ret)
		goto out_unlock;
	*posted = true;

	for (;;) {
		ret = t2sep_mailbox_receive(&sep->mailbox, &reply,
					      T2SEP_CONTROL_TIMEOUT);
		if (ret)
			goto out_unlock;

		endpoint = reply.word[0] & GENMASK(4, 0);
		reply_tag = (reply.word[0] >> 8) & 0xff;
		if (endpoint == T2SEP_CONTROL_ENDPOINT && reply_tag == tag)
			break;

		dev_dbg(&sep->pdev->dev,
			"ignored mailbox message from endpoint %u while waiting for tag %u\n",
			endpoint, tag);
		if (++skipped == T2SEP_MAX_SKIPPED) {
			ret = -EOVERFLOW;
			goto out_unlock;
		}
	}

	if (reply.word[1]) {
		dev_err(&sep->pdev->dev,
			"OOL control opcode %u returned SEP result %#x\n",
			opcode, reply.word[1]);
		ret = -EREMOTEIO;
	}

out_unlock:
	mutex_unlock(&sep->mailbox_lock);
	return ret;
}

static void t2sep_free_ool(struct t2sep_device *sep)
{
	int i;

	for (i = 0; i < T2SEP_OOL_SLOTS; i++) {
		struct t2sep_ool *ool = &sep->ool[i];

		/* Pool buffers are slices of the carveout; released with it. */
		if (!sep->ool_pool) {
			if (ool->out)
				dma_free_coherent(&sep->pdev->dev, T2SEP_OOL_SIZE,
						  ool->out, ool->out_dma);
			if (ool->in)
				dma_free_coherent(&sep->pdev->dev, T2SEP_OOL_SIZE,
						  ool->in, ool->in_dma);
		}
		ool->out = NULL;
		ool->in = NULL;
	}
}

/*
 * OOL DMA carveout.
 *
 * SET_OOL hands the SEP a host-physical page frame that its MDMA engine may DMA
 * into until the next power cycle; there is no un-register command. So the pages
 * we register must (a) stay out of the page allocator for good -- otherwise a
 * late/stale SEP write lands in whatever reuses them -- and (b) sit at an
 * address the SEP can actually reach: its MDMA only carries a low host address
 * and faults ("SEP Panic: :SEPD/MDMA:") on anything above its reach (plan 34.E;
 * decompiled/sepdump03_SEPD l.8098-8114), so the region must be below
 * T2SEP_DMA_BITS (macOS registers low IOSlaveMemory for the same reason).
 *
 * The operator reserves such a region out of RAM at a fixed low address with
 * `memmap=<size>$<addr>` and passes it as `ool_phys=<addr>`; we memremap() it
 * here under an identity IOMMU domain (iommu=pt: the SEP is handed the raw
 * physical address as its device address, plan 22.C). reserve_mem= is
 * deliberately NOT used -- it cannot pin the address, and its top-down placement
 * lands above the SEP's reach on >16 GiB machines and panics the SEP (plan 34).
 * When ool_phys= is unset we fall back to a pinned low dma_alloc_coherent()
 * buffer. x86 is DMA-coherent, so the write-back mapping needs no sync beyond
 * the dma_wmb()/dma_rmb() fences around each exchange.
 */
static int t2sep_setup_ool_pool(struct t2sep_device *sep)
{
	struct device *dev = &sep->pdev->dev;
	struct iommu_domain *domain;
	phys_addr_t phys = ool_phys;

	if (!phys) {
		dev_info(dev,
			 "no ool_phys= region; using pinned shared-RAM OOL buffers (reserve one with memmap=%uK$<addr> + ool_phys=<addr>, addr < %u GiB, for safe teardown)\n",
			 T2SEP_OOL_TOTAL / SZ_1K, 1u << (T2SEP_DMA_BITS - 30));
		return -ENODEV;
	}
	if (!IS_ALIGNED(phys, PAGE_SIZE)) {
		dev_err(dev, "ool_phys=%pa is not page-aligned\n", &phys);
		return -EINVAL;
	}

	if ((phys + T2SEP_OOL_TOTAL - 1) >> T2SEP_DMA_BITS) {
		dev_err(dev,
			"ool_phys=%pa is above the SEP's %d-bit MDMA reach; the SEP cannot DMA there (would panic: SEPD/MDMA). Reserve the region below %u GiB.\n",
			&phys, T2SEP_DMA_BITS, 1u << (T2SEP_DMA_BITS - 30));
		return -ERANGE;
	}

	if (region_intersects(phys, T2SEP_OOL_TOTAL, IORESOURCE_SYSTEM_RAM,
			      IORES_DESC_NONE) != REGION_DISJOINT) {
		dev_err(dev,
			"ool_phys=%pa overlaps usable System RAM; reserve it out of the allocator first (memmap=%uK$0x%llx)\n",
			&phys, T2SEP_OOL_TOTAL / SZ_1K, (unsigned long long)phys);
		return -EBUSY;
	}

	domain = iommu_get_domain_for_dev(dev);
	if (domain && domain->type != IOMMU_DOMAIN_IDENTITY) {
		dev_err(dev,
			"OOL region needs an identity IOMMU domain (boot iommu=pt); domain type %u\n",
			(unsigned int)domain->type);
		return -EINVAL;
	}

	sep->ool_pool_base = memremap(phys, T2SEP_OOL_TOTAL, MEMREMAP_WB);
	if (!sep->ool_pool_base) {
		dev_err(dev, "cannot map OOL region at %pa\n", &phys);
		return -ENOMEM;
	}
	sep->ool_pool_phys = phys;
	sep->ool_pool = true;
	/* Identity domain: the physical address is also the SEP's device address. */
	dev_info(dev, "OOL DMA pool: %u KiB reserved region at %pa (SEP-reachable, safe teardown)\n",
		 T2SEP_OOL_TOTAL / SZ_1K, &phys);
	return 0;
}

static void t2sep_release_ool_pool(struct t2sep_device *sep)
{
	if (sep->ool_pool) {
		if (sep->ool_pool_base)
			memunmap(sep->ool_pool_base);
		sep->ool_pool_base = NULL;
		sep->ool_pool = false;
	}
}

static int t2sep_register_ool(struct t2sep_device *sep)
{
	static const u8 endpoints[T2SEP_OOL_SLOTS] = {
		T2SEP_AKS_ENDPOINT, T2SEP_SCRD_ENDPOINT,
	};
	bool posted, retained = false;
	int i, ret;

	ret = t2sep_probe_control(sep);
	if (ret)
		return dev_err_probe(&sep->pdev->dev, ret, "control NOP failed\n");
	ret = dma_set_mask_and_coherent(&sep->pdev->dev, DMA_BIT_MASK(T2SEP_DMA_BITS));
	if (ret)
		return dev_err_probe(&sep->pdev->dev, ret, "44-bit DMA unavailable\n");

	/*
	 * Prefer a boot-reserved carveout so dma_alloc_coherent() draws from a
	 * private pool and teardown is safe; fall back to pinned shared RAM.
	 */
	t2sep_setup_ool_pool(sep);

	/* Allocate all buffers before the first irreversible registration. */
	for (i = 0; i < T2SEP_OOL_SLOTS; i++) {
		struct t2sep_ool *ool = &sep->ool[i];

		ool->endpoint = endpoints[i];
		if (sep->ool_pool) {
			/* Two page-aligned 16 KiB slices per slot (in, out). */
			size_t in_off = (size_t)(2 * i) * T2SEP_OOL_SIZE;
			size_t out_off = (size_t)(2 * i + 1) * T2SEP_OOL_SIZE;

			ool->in = sep->ool_pool_base + in_off;
			ool->in_dma = sep->ool_pool_phys + in_off;
			ool->out = sep->ool_pool_base + out_off;
			ool->out_dma = sep->ool_pool_phys + out_off;
		} else {
			ool->in = dma_alloc_coherent(&sep->pdev->dev, T2SEP_OOL_SIZE,
						     &ool->in_dma, GFP_KERNEL);
			ool->out = dma_alloc_coherent(&sep->pdev->dev, T2SEP_OOL_SIZE,
						      &ool->out_dma, GFP_KERNEL);
		}
		if (!ool->in || !ool->out) {
			ret = -ENOMEM;
			goto err_free;
		}
		if (!IS_ALIGNED(ool->in_dma, PAGE_SIZE) ||
		    !IS_ALIGNED(ool->out_dma, PAGE_SIZE)) {
			ret = -ERANGE;
			goto err_free;
		}
	}
	pci_set_master(sep->pdev);
	for (i = 0; i < T2SEP_OOL_SLOTS; i++) {
		struct t2sep_ool *ool = &sep->ool[i];

		ret = t2sep_control(sep, ool->endpoint, T2SEP_SET_OOL_IN,
				    2 * i + 1, ool->in_dma, T2SEP_OOL_SIZE, &posted);
		if (ret) {
			retained |= posted && ret != -EREMOTEIO;
			goto registration_failed;
		}
		retained = true;
		ool->in_registered = true;
		ret = t2sep_control(sep, ool->endpoint, T2SEP_SET_OOL_OUT,
				    2 * i + 2, ool->out_dma, T2SEP_OOL_SIZE, &posted);
		if (ret)
			goto registration_failed;
		ool->out_registered = true;
	}
	if (!sep->ool_pool) {
		/*
		 * Shared-RAM buffers cannot be freed while the SEP still owns
		 * the registration (no unregister command), so leak them and pin
		 * the module until the next reboot.
		 */
		sep->ool_dma_retained = true;
		__module_get(THIS_MODULE);
	}
	dev_info(&sep->pdev->dev,
		 "registered OOL buffers for endpoints 7 and 10 (%s)\n",
		 sep->ool_pool ? "reserved carveout, safe teardown" :
				 "pinned shared RAM, reboot to reclaim");
	return 0;

registration_failed:
	if (retained) {
		/* A posted request can have succeeded even if its reply was lost. */
		sep->exchange_poisoned = true;
		if (sep->ool_pool) {
			/*
			 * A stale SEP DMA lands in the reserved carveout, so the
			 * dangling registration is harmless and the module stays
			 * cleanly reloadable.
			 */
			dev_err(&sep->pdev->dev,
				"OOL registration incomplete (%d); reload to retry\n",
				ret);
		} else {
			sep->ool_dma_retained = true;
			__module_get(THIS_MODULE);
			dev_err(&sep->pdev->dev,
				"OOL registration incomplete (%d); reboot required\n",
				ret);
		}
		return 0;
	}
	pci_clear_master(sep->pdev);
err_free:
	t2sep_free_ool(sep);
	t2sep_release_ool_pool(sep);
	return ret;
}

static int t2sep_aks_digest(void *message, size_t length)
{
	struct t2sep_aks_header *header = message + sizeof(__le32);
	struct crypto_shash *tfm;
	struct shash_desc *desc;
	u8 digest[SHA256_DIGEST_SIZE];
	int ret;

	if (length < T2SEP_AKS_WIRE_HEADER_SIZE)
		return -EINVAL;

	tfm = crypto_alloc_shash("sha256", 0, 0);
	if (IS_ERR(tfm))
		return PTR_ERR(tfm);
	desc = kmalloc(sizeof(*desc) + crypto_shash_descsize(tfm), GFP_KERNEL);
	if (!desc) {
		crypto_free_shash(tfm);
		return -ENOMEM;
	}
	desc->tfm = tfm;

	ret = crypto_shash_init(desc);
	if (!ret)
		ret = crypto_shash_update(desc,
					 (u8 *)header + sizeof(header->digest),
					 T2SEP_AKS_HEADER_SIZE - sizeof(header->digest));
	if (!ret)
		ret = crypto_shash_update(desc,
					 message + T2SEP_AKS_WIRE_HEADER_SIZE,
					 length - T2SEP_AKS_WIRE_HEADER_SIZE);
	if (!ret)
		ret = crypto_shash_final(desc, digest);
	if (!ret)
		memcpy(header->digest, digest, sizeof(header->digest));

	memzero_explicit(digest, sizeof(digest));
	kfree(desc);
	crypto_free_shash(tfm);
	return ret;
}

/*
 * Post a request that is already staged in the OOL input buffer and wait for
 * the matching reply descriptor. The caller holds mailbox_lock and owns the
 * OOL buffers; on success the response is in the OOL output buffer and its
 * length is returned in reply_length.
 */
static int t2sep_ool_exchange(struct t2sep_device *sep, u8 endpoint,
			      u8 operation, u32 request_length,
			      unsigned int timeout_ms, u16 *reply_length,
			      s32 *sep_status)
{
	struct t2sep_message request = { };
	struct t2sep_message reply;
	unsigned int skipped = 0;
	bool credential = endpoint != T2SEP_AKS_ENDPOINT;
	int ret;

	/*
	 * Two descriptor shapes.
	 *
	 * AKS (endpoint 7): word0 = endpoint | op<<8 | 1<<16, word1 = len<<16.
	 *
	 * Credential endpoint (10, scrd): a live dtrace of the mailbox
	 * shows word0 = endpoint | 1<<8 | len<<16, word1 = 0. byte1 is a constant 1
	 * and byte2 is the OOL request length; the command id is never in the
	 * mailbox, it lives in the DRCS framing in the OOL input. The reply carries
	 * the same shape, with the high 16 bits holding the reply length, and
	 * word1 contains the signed SEP status, not the length. The command byte is not
	 * echoed, so the reply is matched on the endpoint and the constant byte1.
	 */
	if (credential) {
		request.word[0] = endpoint | (1 << 8) | (request_length << 16);
		request.word[1] = 0;
	} else {
		request.word[0] = endpoint | (operation << 8) | (1 << 16);
		request.word[1] = request_length << 16;
	}

	/* Publish the coherent request before notifying SEP through MMIO. */
	dma_wmb();
	ret = t2sep_mailbox_send(&sep->mailbox, &request, timeout_ms);
	if (ret)
		return ret;

	for (;;) {
		ret = t2sep_mailbox_receive(&sep->mailbox, &reply, timeout_ms);
		if (ret)
			return ret;
		if (credential) {
			if ((reply.word[0] & 0xff) == endpoint &&
			    ((reply.word[0] >> 8) & 0xff) == 1)
				break;
		} else if ((reply.word[0] & 0xff) == endpoint &&
			   (reply.word[0] & BIT(15)) &&
			   ((reply.word[0] >> 8) & 0x7f) == operation &&
			   ((reply.word[0] >> 16) & 0xff) == 1) {
			break;
		}
		if (++skipped == T2SEP_MAX_SKIPPED)
			return -EOVERFLOW;
	}
	/* SEP completed the descriptor before publishing the OOL response. */
	dma_rmb();

	*reply_length = credential ? ((reply.word[0] >> 16) & 0xffff)
				   : (reply.word[1] >> 16);
	/* AKS byte 3 is a signed operation result, not part of the sequence. */
	*sep_status = credential ? (s32)reply.word[1] : (s8)(reply.word[0] >> 24);
	return 0;
}

static int t2sep_probe_capabilities(struct t2sep_device *sep)
{
	u8 expected_digest[16];
	u8 *payload;
	u16 reply_length;
	s32 sep_status;
	struct t2sep_ool *ool = &sep->ool[0];
	int ret;

	if (!ool->in_registered || !ool->out_registered)
		return -ENXIO;

	memset(ool->in, 0, T2SEP_OOL_SIZE);
	memset(ool->out, 0, T2SEP_OOL_SIZE);
	t2sep_aks_build_cap_request(ool->in, ktime_get_real_ns());
	ret = t2sep_aks_digest(ool->in, T2SEP_AKS_CAP_REQUEST_SIZE);
	if (ret)
		return ret;

	mutex_lock(&sep->mailbox_lock);
	ret = t2sep_ool_exchange(sep, T2SEP_AKS_ENDPOINT,
				 T2SEP_AKS_GET_CAPABILITIES,
				 T2SEP_AKS_CAP_REQUEST_SIZE, T2SEP_PROBE_TIMEOUT,
				 &reply_length, &sep_status);
	if (ret) {
		if (ret == -ETIMEDOUT) {
			struct t2sep_message stale;
			int drained = 0;

			msleep(T2SEP_PROBE_SETTLE_MS);
			while (drained++ < T2SEP_MAX_SKIPPED &&
			       t2sep_mailbox_try_receive(&sep->mailbox,
							 &stale) == 0)
				;
		} else {
			sep->exchange_poisoned = true;
		}
		goto out_unlock;
	}
	if (sep_status) {
		ret = -EREMOTEIO;
		goto out_unlock;
	}
	if (reply_length < T2SEP_AKS_WIRE_HEADER_SIZE ||
	    reply_length > T2SEP_OOL_SIZE ||
	    get_unaligned_le32(ool->out) != T2SEP_AKS_HEADER_SIZE ||
	    get_unaligned_le32(ool->out + sizeof(__le32) + 0x10) !=
	    T2SEP_AKS_HEADER_VERSION) {
		ret = -EPROTO;
		goto out_unlock;
	}

	memcpy(expected_digest, ool->out + sizeof(__le32),
	       sizeof(expected_digest));
	memset(ool->out + sizeof(__le32), 0, sizeof(expected_digest));
	ret = t2sep_aks_digest(ool->out, reply_length);
	if (!ret && memcmp(expected_digest, ool->out + sizeof(__le32),
			   sizeof(expected_digest)))
		ret = -EBADMSG;
	memzero_explicit(expected_digest, sizeof(expected_digest));
	if (ret)
		goto out_unlock;

	if (reply_length < T2SEP_AKS_CAP_REQUEST_SIZE) {
		ret = -EPROTO;
		goto out_unlock;
	}
	payload = ool->out + T2SEP_AKS_WIRE_HEADER_SIZE;
	if (get_unaligned_le32(payload)) {
		dev_warn(&sep->pdev->dev,
			 "AKS capability query returned status %#x\n",
			 get_unaligned_le32(payload));
		ret = -EREMOTEIO;
		goto out_unlock;
	}

	sep->capabilities = get_unaligned_le64(payload + sizeof(__le32));
	sep->capabilities_reply_length = reply_length;
	sep->capabilities_complete = true;
	dev_info(&sep->pdev->dev,
		 "AKS capabilities=%#llx reply_length=%u (integrity verified)\n",
		 (unsigned long long)sep->capabilities, reply_length);

out_unlock:
	/* A timed-out SEP may still own the buffers; don't race its DMA. */
	if (!sep->exchange_poisoned) {
		memzero_explicit(ool->in, T2SEP_OOL_SIZE);
		memzero_explicit(ool->out, T2SEP_OOL_SIZE);
	}
	mutex_unlock(&sep->mailbox_lock);
	return ret;
}

static ssize_t mailbox_status_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct t2sep_device *sep = pci_get_drvdata(to_pci_dev(dev));
	u32 inbox = t2sep_mailbox_inbox_status(&sep->mailbox);
	u32 outbox = t2sep_mailbox_outbox_status(&sep->mailbox);

	return sysfs_emit(buf, "inbox=0x%08x empty=%u outbox=0x%08x full=%u\n",
			  inbox, t2sep_mailbox_inbox_empty(&sep->mailbox),
			  outbox, t2sep_mailbox_outbox_full(&sep->mailbox));
}
static DEVICE_ATTR_RO(mailbox_status);

static ssize_t ool_status_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct t2sep_device *sep = pci_get_drvdata(to_pci_dev(dev));

	return sysfs_emit(buf,
			  "requested=%u ep7_in=%u ep7_out=%u ep10_in=%u ep10_out=%u pool=%u retained=%u size=%u\n",
			  register_ool, sep->ool[0].in_registered, sep->ool[0].out_registered,
			  sep->ool[1].in_registered, sep->ool[1].out_registered, sep->ool_pool,
			  sep->ool_dma_retained, T2SEP_OOL_SIZE);
}
static DEVICE_ATTR_RO(ool_status);

static ssize_t capabilities_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct t2sep_device *sep = pci_get_drvdata(to_pci_dev(dev));

	if (!sep->capabilities_complete)
		return sysfs_emit(buf, "requested=%u complete=0\n",
				  probe_capabilities);
	return sysfs_emit(buf,
			  "requested=1 complete=1 value=0x%016llx reply_length=%u\n",
			  (unsigned long long)sep->capabilities,
			  sep->capabilities_reply_length);
}
static DEVICE_ATTR_RO(capabilities);

static ssize_t discovery_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct t2sep_device *sep = pci_get_drvdata(to_pci_dev(dev));
	ssize_t length = 0;
	char fourcc[5];
	int i;

	mutex_lock(&sep->discovery_lock);
	length += sysfs_emit_at(buf, length,
		"requested_ms=%u start_issued=%u complete=%u advertisements=%u other_messages=%u\n",
		discovery_window_ms, sep->sep_start_issued,
		sep->discovery_complete,
		sep->discovery_messages, sep->discovery_unknown_messages);
	for (i = 0; i < T2SEP_DISCOVERY_MAX && length < PAGE_SIZE; i++) {
		if (!sep->discovery[i].valid)
			continue;
		t2sep_format_fourcc(sep->discovery[i].name, fourcc);
		length += sysfs_emit_at(buf, length,
			"name=%s endpoint=%u opcode=%u aux=0x%08x\n",
			fourcc, sep->discovery[i].endpoint,
			sep->discovery[i].opcode, sep->discovery[i].aux);
	}
	mutex_unlock(&sep->discovery_lock);
	return length;
}
static DEVICE_ATTR(discovery, 0400, discovery_show, NULL);

static ssize_t testing_show(struct device *dev,
			    struct device_attribute *attr, char *buf)
{
	struct t2sep_device *sep = pci_get_drvdata(to_pci_dev(dev));

	if (!sep->testing_complete)
		return sysfs_emit(buf, "requested=%u complete=0\n", probe_testing);
	return sysfs_emit(buf,
			  "requested=1 complete=1 error=%u code=%u word1=0x%08x word2=0x%08x\n",
			  sep->testing_error, sep->testing_reply_code,
			  sep->testing_reply_word1, sep->testing_reply_word2);
}
static DEVICE_ATTR(testing, 0400, testing_show, NULL);

static ssize_t control_show(struct device *dev,
			    struct device_attribute *attr, char *buf)
{
	struct t2sep_device *sep = pci_get_drvdata(to_pci_dev(dev));

	if (!sep->control_complete)
		return sysfs_emit(buf, "requested=%u complete=0\n",
				  probe_control || register_ool);
	return sysfs_emit(buf, "requested=1 complete=1 result=0x%08x\n",
			  sep->control_result);
}
static DEVICE_ATTR(control, 0400, control_show, NULL);

static struct attribute *t2sep_attrs[] = {
	&dev_attr_mailbox_status.attr,
	&dev_attr_ool_status.attr,
	&dev_attr_capabilities.attr,
	&dev_attr_discovery.attr,
	&dev_attr_testing.attr,
	&dev_attr_control.attr,
	NULL,
};

static const struct attribute_group t2sep_attr_group = {
	.attrs = t2sep_attrs,
};

static long t2sep_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct t2sep_device *sep =
		container_of(file->private_data, struct t2sep_device, miscdev);
	struct t2sep_exchange_v2 v2 = { };
	struct t2sep_exchange *ex = &v2.exchange;
	struct t2sep_ool *ool;
	u16 reply_length;
	s32 status;
	int ret;
	bool extended = cmd == T2SEP_IOC_EXCHANGE_V2;

	if (cmd != T2SEP_IOC_EXCHANGE && !extended)
		return -ENOTTY;
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (copy_from_user(ex, (void __user *)arg, sizeof(*ex)))
		return -EFAULT;
	if (ex->request_length == 0 || ex->request_length > T2SEP_OOL_SIZE ||
	    ex->response_capacity > T2SEP_OOL_SIZE)
		return -EINVAL;
	if (ex->endpoint == T2SEP_AKS_ENDPOINT)
		ool = &sep->ool[0];
	else if (ex->endpoint == T2SEP_SCRD_ENDPOINT)
		ool = &sep->ool[1];
	else
		return -ENXIO;
	if (!ool->in_registered || !ool->out_registered)
		return -ENXIO;

	mutex_lock(&sep->mailbox_lock);
	if (sep->exchange_poisoned) {
		ret = -EIO;
		goto out_unlock;
	}
	memset(ool->in, 0, T2SEP_OOL_SIZE);
	memset(ool->out, 0, T2SEP_OOL_SIZE);
	if (copy_from_user(ool->in, (void __user *)(uintptr_t)ex->request,
			   ex->request_length)) {
		ret = -EFAULT;
		goto out_unlock;
	}
	ret = t2sep_ool_exchange(sep, ex->endpoint, ex->operation,
				 ex->request_length, T2SEP_CONTROL_TIMEOUT,
				 &reply_length, &status);
	if (ret) {
		/* A late reply could otherwise be mistaken for the next request. */
		sep->exchange_poisoned = true;
		goto out_unlock;
	}
	if (!extended && status) {
		ret = -EREMOTEIO;
		goto out_unlock;
	}
	v2.sep_status = status;
	ex->response_length = reply_length;
	if (reply_length > T2SEP_OOL_SIZE) {
		ret = -EPROTO;
		goto out_unlock;
	}
	if (reply_length > ex->response_capacity) {
		ret = -ENOSPC;
		goto out_unlock;
	}
	if (reply_length && (!ex->response ||
	    copy_to_user((void __user *)(uintptr_t)ex->response, ool->out, reply_length))) {
		ret = -EFAULT;
		goto out_unlock;
	}
	ret = 0;
out_unlock:
	/* After an uncertain exchange SEP may still be accessing the buffers. */
	if (!sep->exchange_poisoned) {
		memzero_explicit(ool->in, T2SEP_OOL_SIZE);
		memzero_explicit(ool->out, T2SEP_OOL_SIZE);
	}
	mutex_unlock(&sep->mailbox_lock);
	if (ret)
		return ret;
	if (copy_to_user((void __user *)arg, &v2, extended ? sizeof(v2) : sizeof(*ex)))
		return -EFAULT;
	return 0;
}

static const struct file_operations t2sep_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = t2sep_ioctl,
	/* The uapi uses fixed-width fields, so a 32-bit caller needs only the
	 * pointer-argument fixup, not a separate translation. */
	.compat_ioctl = compat_ptr_ioctl,
};

static int t2sep_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct t2sep_device *sep;
	int ret;

	if (discovery_window_ms > T2SEP_DISCOVERY_MAX_MS)
		return dev_err_probe(&pdev->dev, -EINVAL,
				     "discovery_window_ms exceeds 60000\n");
	if (discovery_window_ms && (register_ool || probe_capabilities))
		return dev_err_probe(&pdev->dev, -EINVAL,
				     "passive discovery cannot be combined with active OOL or AKS probing\n");
	if (probe_testing &&
	    (discovery_window_ms || register_ool || probe_capabilities))
		return dev_err_probe(&pdev->dev, -EINVAL,
				     "testing query cannot be combined with discovery, OOL, or AKS probing\n");
	if (probe_control &&
	    (discovery_window_ms || register_ool || probe_capabilities ||
	     probe_testing))
		return dev_err_probe(&pdev->dev, -EINVAL,
				     "control NOP cannot be combined with another probe\n");
	if (start_sep && !discovery_window_ms && !probe_testing && !probe_control)
		return dev_err_probe(&pdev->dev, -EINVAL,
				     "start_sep requires discovery or the testing query\n");

	if (pci_resource_len(pdev, T2SEP_MAILBOX_BAR) < T2SEP_MAILBOX_MIN_SIZE)
		return dev_err_probe(&pdev->dev, -ENODEV,
				     "BAR4 is too small for the SEP mailbox\n");

	ret = pci_enable_device_mem(pdev);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "cannot enable SEP PCI memory resources\n");

	ret = pci_request_region(pdev, T2SEP_MAILBOX_BAR, "t2sep");
	if (ret) {
		dev_err_probe(&pdev->dev, ret, "cannot claim SEP BAR4\n");
		goto err_disable_device;
	}

	sep = devm_kzalloc(&pdev->dev, sizeof(*sep), GFP_KERNEL);
	if (!sep) {
		ret = -ENOMEM;
		goto err_release_region;
	}

	sep->bar = pci_iomap(pdev, T2SEP_MAILBOX_BAR, 0);
	if (!sep->bar) {
		ret = -ENOMEM;
		dev_err(&pdev->dev, "cannot map SEP BAR4\n");
		goto err_release_region;
	}

	sep->pdev = pdev;
	t2sep_mailbox_init(&sep->mailbox, sep->bar);
	mutex_init(&sep->mailbox_lock);
	mutex_init(&sep->discovery_lock);
	INIT_DELAYED_WORK(&sep->discovery_work, t2sep_discovery_work);
	pci_set_drvdata(pdev, sep);

	ret = sysfs_create_group(&pdev->dev.kobj, &t2sep_attr_group);
	if (ret) {
		dev_err_probe(&pdev->dev, ret,
			      "cannot create SEP status attributes\n");
		goto err_unmap;
	}

	dev_info(&pdev->dev,
		 "SEP mailbox ready: inbox %#x (%s), outbox %#x (%s)\n",
		 t2sep_mailbox_inbox_status(&sep->mailbox),
		 t2sep_mailbox_inbox_empty(&sep->mailbox) ? "empty" : "data pending",
		 t2sep_mailbox_outbox_status(&sep->mailbox),
		 t2sep_mailbox_outbox_full(&sep->mailbox) ? "full" : "ready");

	if (early_busmaster_msi) {
		int nvec;

		pci_set_master(pdev);
		nvec = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI);
		sep->early_bme_msi = true;
		sep->msi_vectors = nvec > 0 ? nvec : 0;
		dev_info(&pdev->dev,
			 "early function enable: Bus-Master set, MSI vectors=%d (host-ready probe)\n",
			 nvec);
	}

	if (discovery_window_ms) {
		sep->discovery_deadline = jiffies +
			msecs_to_jiffies(discovery_window_ms);
		schedule_delayed_work(&sep->discovery_work, 0);
		dev_info(&pdev->dev,
			 "%s SEP discovery for %u ms\n",
			 start_sep ? "starting IOP and observing" :
			 "passively observing", discovery_window_ms);
		if (start_sep)
			t2sep_start_iop(sep);
	} else {
		if (start_sep)
			t2sep_start_iop(sep);
		if (probe_testing) {
			ret = t2sep_probe_testing(sep);
			if (ret)
				dev_warn(&pdev->dev,
					 "read-only SEP testing query failed: %d\n",
					 ret);
		}
		if (probe_control) {
			ret = t2sep_probe_control(sep);
			if (ret)
				dev_warn(&pdev->dev,
					 "SEP control NOP failed: %d\n", ret);
		}
	}

	if (register_ool) {
		/* Reserve the device node before handing irreversible DMA addresses to SEP. */
		sep->miscdev.minor = MISC_DYNAMIC_MINOR;
		sep->miscdev.name = "t2sep";
		sep->miscdev.fops = &t2sep_fops;
		sep->miscdev.mode = 0600;
		ret = misc_register(&sep->miscdev);
		if (ret)
			goto err_remove_group;
		sep->miscdev_registered = true;
		ret = t2sep_register_ool(sep);
		if (ret) {
			misc_deregister(&sep->miscdev);
			sep->miscdev_registered = false;
			goto err_remove_group;
		}
		if (probe_capabilities && sep->ool[0].in_registered &&
		    sep->ool[0].out_registered) {
			ret = t2sep_probe_capabilities(sep);
			if (ret)
				dev_warn(&pdev->dev, "read-only AKS capability query failed: %d\n", ret);
		}
	} else if (probe_capabilities) {
		dev_warn(&pdev->dev,
			 "probe_capabilities requires register_ool=1\n");
	}
	return 0;

err_remove_group:
	sysfs_remove_group(&pdev->dev.kobj, &t2sep_attr_group);
err_unmap:
	pci_iounmap(pdev, sep->bar);
err_release_region:
	pci_release_region(pdev, T2SEP_MAILBOX_BAR);
err_disable_device:
	if (early_busmaster_msi) {
		pci_free_irq_vectors(pdev);
		pci_clear_master(pdev);
	}
	pci_disable_device(pdev);
	return ret;
}

static void t2sep_remove(struct pci_dev *pdev)
{
	struct t2sep_device *sep = pci_get_drvdata(pdev);

	cancel_delayed_work_sync(&sep->discovery_work);
	if (sep->miscdev_registered)
		misc_deregister(&sep->miscdev);
	sysfs_remove_group(&pdev->dev.kobj, &t2sep_attr_group);
	if (sep->ool_dma_retained) {
		dev_warn(&pdev->dev,
			 "SEP still owns OOL DMA buffers; refusing unsafe cleanup\n");
		return;
	}
	t2sep_free_ool(sep);
	t2sep_release_ool_pool(sep);
	if (sep->early_bme_msi)
		pci_free_irq_vectors(pdev);
	pci_clear_master(pdev);
	pci_iounmap(pdev, sep->bar);
	pci_release_region(pdev, T2SEP_MAILBOX_BAR);
	pci_disable_device(pdev);
}

static const struct pci_device_id t2sep_ids[] = {
	{ PCI_DEVICE(T2SEP_VENDOR_ID, T2SEP_DEVICE_ID) },
	{ }
};
/* No MODULE_DEVICE_TABLE: the driver must not autoload onto the SEP while it
 * has no consumer. Load it by hand for SEP work. */

static struct pci_driver t2sep_driver = {
	.name = "t2sep",
	.id_table = t2sep_ids,
	.probe = t2sep_probe,
	.remove = t2sep_remove,
	.driver = {
		.suppress_bind_attrs = true,
	},
};
module_pci_driver(t2sep_driver);

MODULE_AUTHOR("Andre Eikmeyer <andre.eikmeyer@kait2en.org>");
MODULE_DESCRIPTION("Apple T2 SEP PCI mailbox and OOL transport");
MODULE_LICENSE("GPL");
MODULE_VERSION("0.9");
MODULE_INFO(endpoint, "control 0, AppleKeyStore 7, testing 15");
MODULE_INFO(transport, "128-bit SEP mailbox with 16 KiB coherent OOL DMA");
MODULE_INFO(safety, "active MMIO only through explicit module parameters");
MODULE_INFO(scope, "AppleKeyStore transport; Touch ID uses BCE/BridgeXPC");
