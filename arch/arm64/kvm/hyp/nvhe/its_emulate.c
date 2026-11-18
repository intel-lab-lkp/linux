// SPDX-License-Identifier: GPL-2.0-only
/*
 * Emulation of the host's accesses to a GICv3 ITS in pKVM.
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

/* Per-ITS state, in the pages the host donated at setup. */
struct its_priv {
	hyp_spinlock_t		lock;
	void __iomem		*base;
	u64			cbaser;

	/* The hardware queue, which is hyp-owned, and the host's pinned copy of it. */
	void			*cmdq_hw;
	void			*cmdq_copy;
	u32			cmdq_size;

	/* The next slot to forward, at the offset last written to GITS_CWRITER. */
	u32			cmd_offset;

	/* The GITS_CREADR offset last read. */
	u32			hw_creadr;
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

static bool its_process_cmd(struct its_priv *its, struct its_cmd_block *cmd)
{
	switch (its_cmd_get_command(cmd->raw_cmd)) {
	case GITS_CMD_MAPD:
	case GITS_CMD_MAPC:
	case GITS_CMD_MAPTI:
	case GITS_CMD_MAPI:
	case GITS_CMD_MOVI:
	case GITS_CMD_DISCARD:
	case GITS_CMD_INV:
	case GITS_CMD_MOVALL:
	case GITS_CMD_INVALL:
	case GITS_CMD_INT:
	case GITS_CMD_CLEAR:
	case GITS_CMD_SYNC:
		return true;
	default:
		/* The vLPI commands and anything unknown. */
		return false;
	}
}

static u64 its_read_creadr(struct its_priv *its)
{
	u64 creadr = readq_relaxed(its->base + GITS_CREADR);
	u32 offset = creadr & GITS_CREADR_OFFSET;

	its->hw_creadr = offset;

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

	/* The queue is full with GITS_CWRITER 32 bytes behind GITS_CREADR, so reject an overrun. */
	if ((its->cmd_offset + its->cmdq_size - its->hw_creadr) % its->cmdq_size +
	    (new + its->cmdq_size - its->cmd_offset) % its->cmdq_size >
	    its->cmdq_size - sizeof(cmd))
		return false;

	/* A value below cmd_offset wraps around the queue, as it does for the ITS. */
	while (its->cmd_offset != new) {
		/* Read the command once, as the host can change its copy. */
		slot = its->cmdq_copy + its->cmd_offset;
		for (i = 0; i < ARRAY_SIZE(cmd.raw_cmd); i++)
			cmd.raw_cmd[i] = READ_ONCE(slot[i]);
		if (!its_process_cmd(its, &cmd)) {
			rejected = true;
			break;
		}

		memcpy(its->cmdq_hw + its->cmd_offset, &cmd, sizeof(cmd));
		/*
		 * Flush whatever GITS_CBASER says, as it can read as shareable on an ITS
		 * that the driver treats as non-coherent (ITS_FLAGS_CMDQ_NEEDS_FLUSHING).
		 */
		gic_flush_dcache_to_poc(its->cmdq_hw + its->cmd_offset, sizeof(cmd));
		its->cmd_offset = (its->cmd_offset + sizeof(cmd)) % its->cmdq_size;
	}

	dsb(ishst);
	/* Retry has no effect unless the hardware stalled on a command error. */
	writeq_relaxed(its->cmd_offset | (val & GITS_CWRITER_RETRY), its->base + GITS_CWRITER);
	return !rejected;
}

/* A reset clears GITS_CBASER.Valid, and an enable with it clear is UNPREDICTABLE. */
static bool its_bases_intact(struct its_priv *its)
{
	return readq_relaxed(its->base + GITS_CBASER) == its->cbaser;
}

static bool its_ctlr_write(struct its_priv *its, u64 val)
{
	u32 ctlr = readl_relaxed(its->base + GITS_CTLR);

	if ((val & GITS_CTLR_ENABLE) && !(ctlr & GITS_CTLR_ENABLE)) {
		/*
		 * Enabling while not Quiescent is UNPREDICTABLE. Drop the write rather than
		 * abort it, as the driver enables the ITS when a quiesce times out on suspend.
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
	if (!its_disabled_quiescent(its))
		return false;

	writeq_relaxed(its->cbaser, its->base + GITS_CBASER);

	/* The write reset GITS_CREADR to 0, and the ITS drops what was queued before it. */
	its->cmd_offset = 0;
	its->hw_creadr = 0;
	writeq_relaxed(0, its->base + GITS_CWRITER);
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
			/* The driver writes the low word, and the high word is RES0. */
			return its_cwriter_write(its, *val);
		case GITS_BASER ... GITS_BASER + (GITS_BASER_NR_REGS - 1) * sizeof(u64):
			if (size != sizeof(u64))
				return false;
			writeq_relaxed(*val, its->base + offset);
			return true;
		default:
			return false;
		}
	}

	/* The driver doesn't read any other register. */
	switch (offset) {
	case GITS_CTLR:
	case GITS_IIDR:
	case GITS_MPIDR:
	case GITS_PIDR2:
		if (size != sizeof(u32))
			return false;
		break;
	case GITS_TYPER:
	case GITS_CBASER:
	case GITS_BASER ... GITS_BASER + (GITS_BASER_NR_REGS - 1) * sizeof(u64):
		if (size != sizeof(u64))
			return false;
		break;
	case GITS_CREADR:
		break;
	default:
		return false;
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
	u32 cwriter = readq_relaxed(its->base + GITS_CWRITER) & GITS_CWRITER_OFFSET;
	u32 creadr = readq_relaxed(its->base + GITS_CREADR) & GITS_CREADR_OFFSET;
	u32 size = SZ_4K * (FIELD_GET(GITS_CBASER_SIZE, its->cbaser) + 1);
	phys_addr_t hw_pa = GITS_CBASER_ADDRESS(its->cbaser);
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
	 * the registers it programmed are trusted. A failure isn't unwound, as the
	 * host is then never deprivileged.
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
	its->cbaser = readq_relaxed(its->base + GITS_CBASER);

	ret = its_take_cmdq(its, desc->cmdq_copy_pa);
	if (ret)
		return ret;

	WARN_ON(__pkvm_hyp_donate_host(PHYS_PFN(desc_pa), desc_pages));
	/* Published by stop_machine()'s exit, and no host CPU traps until then. */
	region->priv = its;
	return 0;
}
