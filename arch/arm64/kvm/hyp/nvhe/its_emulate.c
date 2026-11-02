// SPDX-License-Identifier: GPL-2.0-only
/*
 * Emulation of the host's accesses to a GICv3 ITS in protected KVM.
 *
 * Copyright (C) 2026 Google LLC
 * Author: Sebastian Ene <sebastianene@google.com>
 */

#include <linux/bitfield.h>
#include <linux/io.h>
#include <linux/irqchip/arm-gic-v3.h>

#include <asm/kvm_pkvm.h>

#include <nvhe/its_emulate.h>
#include <nvhe/mem_protect.h>
#include <nvhe/memory.h>
#include <nvhe/spinlock.h>

#define GITS_CWRITER_OFFSET	GENMASK_ULL(19, 5)
#define GITS_CWRITER_RETRY	BIT_ULL(0)
#define GITS_CREADR_OFFSET	GENMASK_ULL(19, 5)
#define GITS_CBASER_SIZE	GENMASK_ULL(7, 0)
#define GITS_LVL1_ADDRESS	GENMASK_ULL(51, 12)
/* Erratum 0065: the ITS writes 16-byte ITEs where GITS_TYPER says 8. */
#define GITS_IIDR_QDF2400_R1	0x00001070

/* A GITS_BASER<n> table, as the register described it at setup. */
struct its_table {
	/* hw is hyp-owned; l1_copy is the host's level-1 copy, pinned. */
	void			*hw;
	void			*l1_copy;
	u64			baser;
	size_t			size;
	u32			psz;
	u8			esz;
	bool			indirect;
};

/* A mapped device; its ITT pages are hyp-owned until the ITS consumes the unmap. */
struct its_device_map {
	u64			itt_pa;
	u64			release_seq;
	u32			device_id;
	u32			nr_pages;
	u8			event_bits;
	bool			release_pending;
};

/* Per-ITS state, in the pages the host donated at setup. */
struct its_priv {
	hyp_spinlock_t		lock;
	void __iomem		*base;
	u64			typer;
	u64			cbaser;
	u8			id_bits;
	u8			itt_entry_size;
	u8			dev_bits;
	u8			icid_bits;
	u32			max_collections;
	struct its_table	tables[GITS_BASER_NR_REGS];
	struct its_table	*dev_table;
	struct its_table	*coll_table;

	/* Sorted by device_id, in the rest of the donated pages. */
	struct its_device_map	*devices;
	u32			nr_devices;
	u32			max_devices;
	u32			nr_pending;

	/* cmdq_hw is hyp-owned; cmdq_copy is the host's copy, pinned. */
	void			*cmdq_hw;
	void			*cmdq_copy;
	u32			cmdq_size;

	/* The next slot to forward, at the offset last written to GITS_CWRITER. */
	u32			cmd_offset;

	/* The GITS_CREADR offset last read. */
	u32			hw_creadr;
	/* Commands forwarded to the ITS, and consumed by it. */
	u64			seq_submitted;
	u64			seq_completed;
};

static int its_pin_host_pages(phys_addr_t pa, u64 nr_pages)
{
	void *va = hyp_phys_to_virt(pa);
	u64 pfn = PHYS_PFN(pa), i;
	int ret;

	for (i = 0; i < nr_pages; i++) {
		ret = __pkvm_host_share_hyp(pfn + i);
		if (ret)
			return ret;
	}

	return hyp_pin_shared_mem(va, va + (nr_pages << PAGE_SHIFT));
}

static size_t its_l2_size(struct its_table *t)
{
	return DIV_ROUND_UP(t->psz, PAGE_SIZE) << PAGE_SHIFT;
}

/*
 * The ITS discards a device table write through an invalid level-1 entry, so
 * make the entry for device_id valid from the host's copy. A hardware entry
 * only ever goes from invalid to valid.
 */
static bool its_publish_l1(struct its_priv *its, u32 device_id)
{
	struct its_table *t = its->dev_table;
	size_t l2_size;
	u64 idx, entry;
	phys_addr_t pa;
	__le64 *hw;

	/* No device table in memory, so no level-1 entry to publish. */
	if (!t)
		return true;

	if (!t->indirect)
		return device_id < t->size / t->esz;

	idx = device_id / (t->psz / t->esz);
	if (idx >= t->size / GITS_LVL1_ENTRY_SIZE)
		return false;

	hw = t->hw;
	if (le64_to_cpu(hw[idx]) & GITS_BASER_VALID)
		return true;

	/* The host can change its copy: read the entry once. */
	entry = le64_to_cpu(READ_ONCE(((__le64 *)t->l1_copy)[idx]));

	l2_size = its_l2_size(t);
	pa = entry & GITS_LVL1_ADDRESS;
	if (entry != (pa | GITS_BASER_VALID) || !IS_ALIGNED(pa, l2_size))
		return false;
	if (__pkvm_host_donate_hyp(PHYS_PFN(pa), l2_size >> PAGE_SHIFT))
		return false;

	/* Using a new level-2 table that isn't all zeros is UNPREDICTABLE (IHI 0069H.b 5.2.1). */
	memset(hyp_phys_to_virt(pa), 0, l2_size);
	if (!(t->baser & GITS_BASER_SHAREABILITY_MASK))
		gic_flush_dcache_to_poc(hyp_phys_to_virt(pa), l2_size);
	/* Zero the page before the entry is valid: the ITS can walk it at any time. */
	dma_wmb();
	hw[idx] = cpu_to_le64(entry);
	if (!(t->baser & GITS_BASER_SHAREABILITY_MASK))
		gic_flush_dcache_to_poc(&hw[idx], sizeof(*hw));
	/* Visible to the ITS before the command that relies on it is queued. */
	dsb(sy);
	return true;
}

/* The index of device_id, or where it would be inserted. */
static u32 its_dev_search(struct its_priv *its, u32 device_id, bool *found)
{
	u32 lo = 0, hi = its->nr_devices;

	while (lo < hi) {
		u32 mid = lo + (hi - lo) / 2;

		if (its->devices[mid].device_id < device_id)
			lo = mid + 1;
		else
			hi = mid;
	}

	*found = lo < its->nr_devices && its->devices[lo].device_id == device_id;
	return lo;
}

static void its_dev_remove(struct its_priv *its, u32 idx)
{
	its->nr_devices--;
	memmove(&its->devices[idx], &its->devices[idx + 1],
		(its->nr_devices - idx) * sizeof(*its->devices));
}

/*
 * The driver page-aligns ITTs under protected mode. A MAPD on an ITT that isn't
 * all zeros is UNPREDICTABLE, so @zero is set for a runtime MAPD.
 */
static int its_take_itt(struct its_priv *its, u32 device_id, u8 event_bits,
			phys_addr_t itt_pa, bool zero)
{
	struct its_device_map dev = {
		.itt_pa = itt_pa,
		.device_id = device_id,
		.event_bits = event_bits,
	};
	size_t size;
	bool found;
	u32 idx;
	int ret;

	if (event_bits > its->id_bits || !PAGE_ALIGNED(itt_pa))
		return -EINVAL;

	idx = its_dev_search(its, device_id, &found);
	if (found)
		return -EEXIST;
	if (its->nr_devices == its->max_devices)
		return -ENOSPC;

	size = PAGE_ALIGN((1UL << event_bits) * its->itt_entry_size);
	dev.nr_pages = size >> PAGE_SHIFT;
	ret = __pkvm_host_donate_hyp(PHYS_PFN(itt_pa), dev.nr_pages);
	if (ret)
		return ret;

	if (zero) {
		memset(hyp_phys_to_virt(itt_pa), 0, size);
		gic_flush_dcache_to_poc(hyp_phys_to_virt(itt_pa), size);
	}

	memmove(&its->devices[idx + 1], &its->devices[idx], (its->nr_devices - idx) * sizeof(dev));
	its->devices[idx] = dev;
	its->nr_devices++;
	return 0;
}

/* The ITT goes back to the host once the ITS has consumed this unmap. */
static void its_arm_release(struct its_priv *its, u32 device_id)
{
	struct its_device_map *dev;
	bool found;

	dev = &its->devices[its_dev_search(its, device_id, &found)];
	if (!found || dev->release_pending)
		return;

	dev->release_pending = true;
	dev->release_seq = its->seq_submitted + 1;
	its->nr_pending++;
}

static void its_retire_releases(struct its_priv *its)
{
	u32 i = its->nr_devices;

	while (its->nr_pending && i--) {
		struct its_device_map *dev = &its->devices[i];

		if (!dev->release_pending || dev->release_seq > its->seq_completed)
			continue;

		WARN_ON(__pkvm_hyp_donate_host(PHYS_PFN(dev->itt_pa), dev->nr_pages));
		its->nr_pending--;
		its_dev_remove(its, i);
	}
}

static bool its_mapd(struct its_priv *its, struct its_cmd_block *cmd)
{
	u32 device_id = its_cmd_get_deviceid(cmd->raw_cmd);

	if (device_id >= BIT_ULL(its->dev_bits) || !its_publish_l1(its, device_id))
		return false;

	if (its_cmd_get_validbit(cmd->raw_cmd))
		return !its_take_itt(its, device_id, its_cmd_get_size(cmd->raw_cmd),
				     its_cmd_get_ittaddr(cmd->raw_cmd), true);

	its_arm_release(its, device_id);
	return true;
}

/* An event of a device whose unmap is queued is out of range too. */
static bool its_event_in_range(struct its_priv *its, struct its_cmd_block *cmd)
{
	struct its_device_map *dev;
	bool found;

	dev = &its->devices[its_dev_search(its, its_cmd_get_deviceid(cmd->raw_cmd), &found)];
	return found && !dev->release_pending &&
	       its_cmd_get_id(cmd->raw_cmd) < BIT_ULL(dev->event_bits);
}

static bool its_collection_in_range(struct its_priv *its, struct its_cmd_block *cmd)
{
	u32 icid = its_cmd_get_collection(cmd->raw_cmd);

	return icid < BIT_ULL(its->icid_bits) && icid < its->max_collections;
}

static bool its_process_cmd(struct its_priv *its, struct its_cmd_block *cmd)
{
	switch (its_cmd_get_command(cmd->raw_cmd)) {
	case GITS_CMD_MAPD:
		return its_mapd(its, cmd);
	case GITS_CMD_MAPC:
	case GITS_CMD_INVALL:
		return its_collection_in_range(its, cmd);
	case GITS_CMD_MAPTI:
	case GITS_CMD_MAPI:
	case GITS_CMD_MOVI:
		return its_event_in_range(its, cmd) && its_collection_in_range(its, cmd);
	case GITS_CMD_DISCARD:
	case GITS_CMD_INV:
	case GITS_CMD_INT:
	case GITS_CMD_CLEAR:
		return its_event_in_range(its, cmd);
	case GITS_CMD_MOVALL:
	case GITS_CMD_SYNC:
		return true;
	default:
		/* The vLPI commands and anything unknown. */
		return false;
	}
}

/* Count the commands consumed since the last read, and release the ITTs they unmapped. */
static u64 its_read_creadr(struct its_priv *its)
{
	u64 creadr = readq_relaxed(its->base + GITS_CREADR);
	u32 offset = creadr & GITS_CREADR_OFFSET;

	/*
	 * A disabled ITS consumes no commands, so GITS_CREADR moving while it is
	 * disabled, as after a reset behind the hypervisor, isn't progress.
	 */
	if (readl_relaxed(its->base + GITS_CTLR) & GITS_CTLR_ENABLE)
		its->seq_completed += ((offset + its->cmdq_size - its->hw_creadr) %
				       its->cmdq_size) / sizeof(struct its_cmd_block);
	its->hw_creadr = offset;
	its_retire_releases(its);

	return creadr;
}

/* Returns false on a rejected command, after forwarding the ones before it. */
static bool its_cwriter_write(struct its_priv *its, u64 val)
{
	u32 new = val & GITS_CWRITER_OFFSET;
	struct its_cmd_block cmd;
	bool rejected = false;
	unsigned int i;
	u64 *slot;

	if (new >= its->cmdq_size)
		return false;

	its_read_creadr(its);

	/* The queue is full 32 bytes behind GITS_CREADR (IHI 0069H.b 5.2.8): reject an overrun. */
	if ((its->cmd_offset + its->cmdq_size - its->hw_creadr) % its->cmdq_size +
	    (new + its->cmdq_size - its->cmd_offset) % its->cmdq_size >
	    its->cmdq_size - sizeof(cmd))
		return false;

	/*
	 * A value below cmd_offset wraps around the queue, for the ITS too. The
	 * driver writes one only as the 0 after a GITS_CBASER write, which has
	 * already reset cmd_offset to 0.
	 */
	while (its->cmd_offset != new) {
		/* The host can change its copy: read the command once. */
		slot = its->cmdq_copy + its->cmd_offset;
		for (i = 0; i < ARRAY_SIZE(cmd.raw_cmd); i++)
			cmd.raw_cmd[i] = READ_ONCE(slot[i]);
		if (!its_process_cmd(its, &cmd)) {
			rejected = true;
			break;
		}

		memcpy(its->cmdq_hw + its->cmd_offset, &cmd, sizeof(cmd));
		/*
		 * Whatever GITS_CBASER says: it can read shareable on an ITS the
		 * driver treats as non-coherent (ITS_FLAGS_CMDQ_NEEDS_FLUSHING).
		 */
		gic_flush_dcache_to_poc(its->cmdq_hw + its->cmd_offset, sizeof(cmd));
		its->cmd_offset = (its->cmd_offset + sizeof(cmd)) % its->cmdq_size;
		its->seq_submitted++;
	}

	/* Retry has no effect unless the hardware stalled on a command error. */
	dsb(ishst);
	writeq_relaxed(its->cmd_offset | (val & GITS_CWRITER_RETRY), its->base + GITS_CWRITER);
	return !rejected;
}

/*
 * A reset clears the Valid bits of GITS_CBASER and GITS_BASER<n>, and an enable
 * with GITS_CBASER's or the device table's clear is UNPREDICTABLE.
 */
static bool its_bases_intact(struct its_priv *its)
{
	unsigned int n;

	if (readq_relaxed(its->base + GITS_CBASER) != its->cbaser)
		return false;

	for (n = 0; n < GITS_BASER_NR_REGS; n++) {
		u64 baser = its->tables[n].baser;

		if ((baser & GITS_BASER_VALID) &&
		    readq_relaxed(its->base + GITS_BASER + n * sizeof(u64)) != baser)
			return false;
	}

	return true;
}

static bool its_ctlr_write(struct its_priv *its, u64 val)
{
	u32 ctlr;

	/* Read while still disabled, so a reset GITS_CREADR isn't counted as progress. */
	its_read_creadr(its);
	ctlr = readl_relaxed(its->base + GITS_CTLR);

	if ((val & GITS_CTLR_ENABLE) && !(ctlr & GITS_CTLR_ENABLE)) {
		/*
		 * Enabling while not Quiescent is UNPREDICTABLE. Dropped, not
		 * rejected: the driver writes it when a quiesce times out on suspend.
		 */
		if (!(ctlr & GITS_CTLR_QUIESCENT))
			return true;
		if (!its_bases_intact(its))
			return false;
	}

	writel_relaxed(val, its->base + GITS_CTLR);
	return true;
}

/* GITS_CBASER and GITS_BASER<n> are UNPREDICTABLE to write otherwise. */
static bool its_disabled_quiescent(struct its_priv *its)
{
	u32 ctlr = readl_relaxed(its->base + GITS_CTLR);

	return !(ctlr & GITS_CTLR_ENABLE) && (ctlr & GITS_CTLR_QUIESCENT);
}

static bool its_cbaser_write(struct its_priv *its)
{
	/* The write resets the queue, dropping any command the ITS hasn't consumed. */
	if (!its_disabled_quiescent(its) || its->seq_completed != its->seq_submitted)
		return false;

	writeq_relaxed(its->cbaser, its->base + GITS_CBASER);

	/* The write reset GITS_CREADR to 0. */
	its->cmd_offset = 0;
	its->hw_creadr = 0;
	writeq_relaxed(0, its->base + GITS_CWRITER);
	return true;
}

static bool its_baser_write(struct its_priv *its, unsigned int index)
{
	u64 baser = its->tables[index].baser;

	if (!its_disabled_quiescent(its))
		return false;

	/* Refuse a table the hypervisor didn't take: the driver never restores one. */
	if (!(baser & GITS_BASER_VALID))
		return false;

	writeq_relaxed(baser, its->base + GITS_BASER + index * sizeof(u64));
	return true;
}

static bool its_emulate(struct its_priv *its, u64 offset, bool write, u64 *val, u8 size)
{
	if (write) {
		switch (offset) {
		case GITS_CTLR:
			return size == sizeof(u32) && its_ctlr_write(its, *val);
		case GITS_CBASER:
			return size == sizeof(u64) && its_cbaser_write(its);
		case GITS_CWRITER:
			/* The driver writes the low word; the high word is RES0. */
			return its_cwriter_write(its, *val);
		case GITS_BASER ... GITS_BASER + (GITS_BASER_NR_REGS - 1) * sizeof(u64):
			return size == sizeof(u64) &&
			       its_baser_write(its, (offset - GITS_BASER) / sizeof(u64));
		default:
			return false;
		}
	}

	if (offset == GITS_CREADR) {
		*val = its_read_creadr(its);
		if (size == sizeof(u32))
			*val = lower_32_bits(*val);
		return true;
	}

	*val = size == sizeof(u64) ? readq_relaxed(its->base + offset) :
				     readl_relaxed(its->base + offset);
	return true;
}

bool pkvm_its_emulate_handler(struct pkvm_protected_reg *region, u64 offset,
			      bool write, u64 *val, u8 size)
{
	struct its_priv *its = region->priv;
	bool ret;

	if (size < sizeof(u32) || !IS_ALIGNED(offset, size))
		return false;

	hyp_spin_lock(&its->lock);
	ret = its_emulate(its, offset, write, val, size);
	hyp_spin_unlock(&its->lock);

	return ret;
}

static struct pkvm_protected_reg *its_find_region(phys_addr_t its_base)
{
	int i;

	for (i = 0; i < num_protected_reg; i++) {
		if (PFN_PHYS(pkvm_protected_regs[i].pfn) == its_base)
			return &pkvm_protected_regs[i];
	}

	return NULL;
}

static int its_take_cmdq(struct its_priv *its, phys_addr_t copy_pa)
{
	phys_addr_t hw_pa = GITS_CBASER_ADDRESS(its->cbaser);
	size_t size = SZ_4K * (FIELD_GET(GITS_CBASER_SIZE, its->cbaser) + 1);
	u32 cwriter = readq_relaxed(its->base + GITS_CWRITER) & GITS_CWRITER_OFFSET;
	u32 creadr = readq_relaxed(its->base + GITS_CREADR) & GITS_CREADR_OFFSET;
	u64 nr_pages = size >> PAGE_SHIFT;
	int ret;

	ret = __pkvm_host_donate_hyp(PHYS_PFN(hw_pa), nr_pages);
	if (ret)
		return ret;

	ret = its_pin_host_pages(copy_pa, nr_pages);
	if (ret)
		return ret;

	its->cmdq_hw = hyp_phys_to_virt(hw_pa);
	its->cmdq_copy = hyp_phys_to_virt(copy_pa);
	its->cmdq_size = size;
	its->cmd_offset = cwriter;
	its->hw_creadr = creadr;
	/* Commands the host queued before setup are submitted, not yet consumed. */
	its->seq_submitted = ((cwriter + size - creadr) % size) / sizeof(struct its_cmd_block);
	return 0;
}

static u32 its_baser_psz(u64 baser)
{
	switch (FIELD_GET(GITS_BASER_PAGE_SIZE_MASK, baser)) {
	case GIC_PAGE_SIZE_4K:
		return SZ_4K;
	case GIC_PAGE_SIZE_16K:
		return SZ_16K;
	default:
		/* 0b11 is reserved and treated as 64K. */
		return SZ_64K;
	}
}

static phys_addr_t its_baser_pa(u64 baser, u32 psz)
{
	/* With 64K pages, bits [15:12] of the register hold PA[51:48]. */
	if (psz == SZ_64K)
		return GITS_BASER_ADDR_48_to_52(baser);

	return baser & GENMASK_ULL(47, 12);
}

static int its_take_level2(struct its_table *t, u64 nr_entries)
{
	u64 l2_pages = its_l2_size(t) >> PAGE_SHIFT;
	__le64 *table = t->hw;
	u64 i, entry;
	int ret;

	for (i = 0; i < nr_entries; i++) {
		entry = le64_to_cpu(table[i]);
		if (!(entry & GITS_BASER_VALID))
			continue;

		ret = __pkvm_host_donate_hyp(PHYS_PFN(entry & GITS_LVL1_ADDRESS), l2_pages);
		if (ret)
			return ret;
	}

	return 0;
}

static int its_take_table(struct its_table *t, phys_addr_t copy_pa)
{
	u64 baser = t->baser, nr_pages;
	phys_addr_t pa;
	int ret;

	t->psz = its_baser_psz(baser);
	t->esz = GITS_BASER_ENTRY_SIZE(baser);
	t->size = GITS_BASER_NR_PAGES(baser) * t->psz;
	t->indirect = baser & GITS_BASER_INDIRECT;
	pa = its_baser_pa(baser, t->psz);
	nr_pages = DIV_ROUND_UP(t->size, PAGE_SIZE);

	ret = __pkvm_host_donate_hyp(PHYS_PFN(pa), nr_pages);
	if (ret)
		return ret;
	t->hw = hyp_phys_to_virt(pa);

	if (!t->indirect)
		return 0;

	if (copy_pa) {
		ret = its_pin_host_pages(copy_pa, nr_pages);
		if (ret)
			return ret;
		t->l1_copy = hyp_phys_to_virt(copy_pa);
	}

	return its_take_level2(t, t->size / GITS_LVL1_ENTRY_SIZE);
}

/* GICv4.1 ITSes with a common affinity share one vPE table (GITS_TYPER.SVPET). */
static bool its_vpe_table_taken(u64 baser)
{
	unsigned int i, n;

	for (i = 0; i < num_protected_reg; i++) {
		struct its_priv *its = pkvm_protected_regs[i].priv;

		if (!its)
			continue;

		for (n = 0; n < GITS_BASER_NR_REGS; n++) {
			if (its->tables[n].hw && its->tables[n].baser == baser)
				return true;
		}
	}

	return false;
}

static int its_take_tables(struct its_priv *its, struct its_pkvm_desc *desc)
{
	unsigned int n;
	int ret;

	for (n = 0; n < GITS_BASER_NR_REGS; n++) {
		struct its_table *t = &its->tables[n];
		phys_addr_t copy_pa = 0;

		t->baser = readq_relaxed(its->base + GITS_BASER + n * sizeof(u64));
		if (!(t->baser & GITS_BASER_VALID))
			continue;

		switch (GITS_BASER_TYPE(t->baser)) {
		case GITS_BASER_TYPE_DEVICE:
			/* The driver publishes level-1 entries through its copy. */
			copy_pa = desc->dev_l1_copy_pa;
			its->dev_table = t;
			break;
		case GITS_BASER_TYPE_COLLECTION:
			its->coll_table = t;
			break;
		case GITS_BASER_TYPE_VCPU:
			/* Taken: writing it while the ITS is enabled is UNPREDICTABLE (5.2.1). */
			if (its_vpe_table_taken(t->baser))
				continue;
			break;
		}

		ret = its_take_table(t, copy_pa);
		if (ret)
			return ret;
	}

	return 0;
}

/* GITS_TYPER.CCT indicates whether the ITS's HCC collections add to the memory table's. */
static u32 its_collection_count(struct its_priv *its)
{
	u32 hcc = GITS_TYPER_HCC(its->typer), in_mem = 0;

	if (its->coll_table)
		in_mem = its->coll_table->size / its->coll_table->esz;

	return its->typer & GITS_TYPER_CCT ? hcc + in_mem : max(hcc, in_mem);
}

static int its_take_devices(struct its_priv *its, struct its_pkvm_desc *desc)
{
	u32 i;
	int ret;

	for (i = 0; i < desc->nr_devices; i++) {
		struct its_pkvm_device dev = desc->devices[i];

		ret = its_take_itt(its, dev.device_id, dev.event_bits, dev.itt_pa, false);
		if (ret)
			return ret;
	}

	return 0;
}

int pkvm_its_emulate_setup(phys_addr_t its_base, phys_addr_t desc_pa,
			   size_t desc_size)
{
	u64 desc_pages = desc_size >> PAGE_SHIFT;
	struct pkvm_protected_reg *region;
	struct its_pkvm_desc *desc;
	struct its_priv *its;
	u64 priv_pages;
	int ret;

	region = its_find_region(its_base);
	if (!region)
		return -ENODEV;
	if (region->priv)
		return -EBUSY;

	/*
	 * Called once per ITS by the still-privileged host, so its arguments and
	 * the registers it programmed are trusted. No unwind on failure: the host
	 * is then never deprivileged.
	 */
	ret = __pkvm_host_donate_hyp(PHYS_PFN(desc_pa), desc_pages);
	if (ret)
		return ret;
	desc = hyp_phys_to_virt(desc_pa);

	priv_pages = desc->priv_pages;
	ret = __pkvm_host_donate_hyp(PHYS_PFN(desc->priv_pa), priv_pages);
	if (ret)
		return ret;
	its = hyp_phys_to_virt(desc->priv_pa);
	memset(its, 0, priv_pages * PAGE_SIZE);

	hyp_spin_lock_init(&its->lock);
	its->base = region->hyp_va;
	its->typer = readq_relaxed(its->base + GITS_TYPER);
	its->cbaser = readq_relaxed(its->base + GITS_CBASER);
	its->id_bits = FIELD_GET(GITS_TYPER_IDBITS, its->typer) + 1;
	its->itt_entry_size = FIELD_GET(GITS_TYPER_ITT_ENTRY_SIZE, its->typer) + 1;
	its->dev_bits = FIELD_GET(GITS_TYPER_DEVBITS, its->typer) + 1;
	its->icid_bits = its->typer & GITS_TYPER_CIL ?
			 FIELD_GET(GITS_TYPER_CIDBITS, its->typer) + 1 : 16;
	its->devices = (void *)(its + 1);
	its->max_devices = (priv_pages * PAGE_SIZE - sizeof(*its)) / sizeof(*its->devices);

	if (readl_relaxed(its->base + GITS_IIDR) == GITS_IIDR_QDF2400_R1)
		its->itt_entry_size = 16;

	ret = its_take_cmdq(its, desc->cmdq_copy_pa);
	if (ret)
		return ret;

	ret = its_take_tables(its, desc);
	if (ret)
		return ret;
	its->max_collections = its_collection_count(its);

	ret = its_take_devices(its, desc);
	if (ret)
		return ret;

	WARN_ON(__pkvm_hyp_donate_host(PHYS_PFN(desc_pa), desc_pages));
	/* Published by stop_machine()'s exit: no host CPU traps until then. */
	region->priv = its;
	return its->max_devices;
}
