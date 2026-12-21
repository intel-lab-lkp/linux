// SPDX-License-Identifier: GPL-2.0-only
/*
 * Allwinner XuanTie E906 RISC-V Remote Processor Driver
 *
 * Copyright (C) 2024-2026 Allwinner Technology Co., Ltd.
 * Copyright (C) 2026 Tim Michals <tcmichals@gmail.com>
 * Based on vendor sunxi-rproc driver by Allwinner Technology Co., Ltd.
 *
 * Loads and runs firmware on the XuanTie E906 RISC-V core of the Allwinner
 * A523, A527 and T527, from its two SRAMs and from DRAM carveouts.
 */

#include <kunit/static_stub.h>
#include <kunit/visibility.h>
#include <linux/clk.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/elf.h>
#include <linux/err.h>
#include <linux/firmware.h>
#include <linux/io.h>
#include <linux/limits.h>
#include <linux/mailbox_client.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/property.h>
#include <linux/remoteproc.h>
#include <linux/reset.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "remoteproc_elf_helpers.h"
#include "remoteproc_internal.h"
#include "sunxi_rproc.h"

#define DRIVER_NAME "sunxi-rproc"

static const struct sunxi_rproc_att sun55i_rproc_att[] = {
	/* Device address, host physical address, size, flags */
	/* E906 view of SRAM space 0 and space 1 */
	{ SUN55I_E906_SRAM_SPACE0_DA, SUN55I_SRAM_SPACE0_SYS, SUN55I_SRAM_SPACE0_SIZE,
	  SUNXI_RPROC_ATT_IOMEM },
	{ SUN55I_E906_SRAM_SPACE1_DA, SUN55I_SRAM_SPACE1_SYS, SUN55I_SRAM_SPACE1_SIZE,
	  SUNXI_RPROC_ATT_IOMEM },

	/* Host addresses: vrings and buffers that Linux allocates in SRAM */
	{ SUN55I_SRAM_SPACE0_SYS, SUN55I_SRAM_SPACE0_SYS, SUN55I_SRAM_SPACE0_SIZE,
	  SUNXI_RPROC_ATT_IOMEM },
	{ SUN55I_SRAM_SPACE1_SYS, SUN55I_SRAM_SPACE1_SYS, SUN55I_SRAM_SPACE1_SIZE,
	  SUNXI_RPROC_ATT_IOMEM },
};

VISIBLE_IF_KUNIT
const struct sunxi_rproc_cfg sun55i_riscv_cfg = {
	.name = "XuanTie E906 RISC-V",
	.att = sun55i_rproc_att,
	.att_size = ARRAY_SIZE(sun55i_rproc_att),
	.boot_reg_offset = SUN55I_E906_STA_ADD_REG,
};
EXPORT_SYMBOL_IF_KUNIT(sun55i_riscv_cfg);

/* All register and SRAM access goes through these, so KUnit can model it */
VISIBLE_IF_KUNIT
u32 sunxi_rproc_readl(void __iomem *addr)
{
	KUNIT_STATIC_STUB_REDIRECT(sunxi_rproc_readl, addr);
	return readl(addr);
}
EXPORT_SYMBOL_IF_KUNIT(sunxi_rproc_readl);

VISIBLE_IF_KUNIT
void sunxi_rproc_writel(u32 val, void __iomem *addr)
{
	KUNIT_STATIC_STUB_REDIRECT(sunxi_rproc_writel, val, addr);
	writel(val, addr);
}
EXPORT_SYMBOL_IF_KUNIT(sunxi_rproc_writel);

VISIBLE_IF_KUNIT
void sunxi_rproc_memset_io(void __iomem *addr, int val, size_t len)
{
	KUNIT_STATIC_STUB_REDIRECT(sunxi_rproc_memset_io, addr, val, len);
	memset_io(addr, val, len);
}
EXPORT_SYMBOL_IF_KUNIT(sunxi_rproc_memset_io);

/* The core's address for host address @sys: the first ATT entry covering it */
static int sunxi_rproc_sys_to_da(const struct sunxi_rproc_cfg *cfg,
				 phys_addr_t sys, size_t len, u64 *da)
{
	size_t i;

	for (i = 0; i < cfg->att_size; i++) {
		const struct sunxi_rproc_att *att = &cfg->att[i];

		if (sys >= att->sa && len <= att->size &&
		    sys - att->sa <= att->size - len) {
			*da = att->da + (sys - att->sa);
			return 0;
		}
	}

	return -ENOENT;
}

/* Does [@da, @da + @len) overlap a window of the core's address map? */
static bool sunxi_rproc_att_overlaps(const struct sunxi_rproc_cfg *cfg, u64 da,
				     size_t len)
{
	size_t i;

	for (i = 0; i < cfg->att_size; i++) {
		const struct sunxi_rproc_att *att = &cfg->att[i];

		if (da < att->da + att->size && att->da < da + len)
			return true;
	}

	return false;
}

/* The mapping of host range [@sys, @sys + @len) if it lies in an SRAM */
static void __iomem *sunxi_rproc_sram_va(struct sunxi_rproc *priv, u64 sys,
					 size_t len)
{
	if (priv->sram0_va && sys >= priv->sram0_phys &&
	    len <= priv->sram0_size &&
	    sys - priv->sram0_phys <= priv->sram0_size - len)
		return priv->sram0_va + (sys - priv->sram0_phys);

	if (priv->sram1_va && sys >= priv->sram1_phys &&
	    len <= priv->sram1_size &&
	    sys - priv->sram1_phys <= priv->sram1_size - len)
		return priv->sram1_va + (sys - priv->sram1_phys);

	return NULL;
}

VISIBLE_IF_KUNIT
int sunxi_rproc_vq_notify(int id, void *ptr, void *data)
{
	KUNIT_STATIC_STUB_REDIRECT(sunxi_rproc_vq_notify, id, ptr, data);
	rproc_vq_interrupt(data, id);
	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(sunxi_rproc_vq_notify);

/* One channel carries all notifications: check every vring */
VISIBLE_IF_KUNIT
void sunxi_rproc_vq_work(struct work_struct *work)
{
	struct sunxi_rproc *priv =
		container_of(work, struct sunxi_rproc, vq_work);
	struct rproc *rproc = priv->rproc;

	mutex_lock(&rproc->lock);
	if (rproc->state == RPROC_RUNNING)
		idr_for_each(&rproc->notifyids, sunxi_rproc_vq_notify, rproc);
	mutex_unlock(&rproc->lock);
}
EXPORT_SYMBOL_IF_KUNIT(sunxi_rproc_vq_work);

/*
 * Mailbox rx callbacks run in atomic context, but the virtio/rpmsg receive
 * path takes mutexes, so the vring notifications are handled from a work item.
 */
VISIBLE_IF_KUNIT
void sunxi_rproc_mb_rx_callback(struct mbox_client *cl, void *data)
{
	struct sunxi_rproc *priv = container_of(cl, struct sunxi_rproc, cl);

	queue_work(priv->workqueue, &priv->vq_work);
}
EXPORT_SYMBOL_IF_KUNIT(sunxi_rproc_mb_rx_callback);

/*
 * Crash dumps cover both SRAMs, by the core's addresses so a dump loads into a
 * debugger as is, and every carveout outside them. rproc_resource_cleanup()
 * drops the segments after every run; recovery keeps them.
 */
static void sunxi_rproc_add_dump_segments(struct rproc *rproc)
{
	struct sunxi_rproc *priv = rproc->priv;
	u64 da0, da1;
	unsigned int i;
	int ret;

	/* probe() checked that both SRAMs are in the core's address map */
	ret = sunxi_rproc_sys_to_da(priv->cfg, priv->sram0_phys,
				    priv->sram0_size, &da0);
	if (!ret)
		ret = sunxi_rproc_sys_to_da(priv->cfg, priv->sram1_phys,
					    priv->sram1_size, &da1);
	if (!ret)
		ret = rproc_coredump_add_segment(rproc, da0, priv->sram0_size);
	if (!ret)
		ret = rproc_coredump_add_segment(rproc, da1, priv->sram1_size);
	for (i = 0; !ret && i < priv->num_rmem; i++) {
		if (priv->rmem[i].is_iomem)
			continue;	/* placed on an SRAM, already dumped */
		ret = rproc_coredump_add_segment(rproc, (u32)priv->rmem[i].phys,
						 priv->rmem[i].size);
	}

	/* A dump is a debugging aid: a missing segment does not stop a boot */
	if (ret)
		dev_warn(priv->dev,
			 "crash dump segments incomplete: %d\n", ret);
}

VISIBLE_IF_KUNIT
int sunxi_rproc_prepare(struct rproc *rproc)
{
	struct sunxi_rproc *priv = rproc->priv;
	u32 remap_val;
	int ret;

	/* A boot started after sunxi_rproc_suspend() would run into sleep */
	if (priv->sleeping)
		return -EBUSY;

	/* 0. Power up the RISC-V and SRAM power domains */
	ret = pm_runtime_resume_and_get(priv->dev);
	if (ret) {
		dev_err(priv->dev, "failed to power up: %d\n", ret);
		return ret;
	}

	/*
	 * 1. Hold the core in reset (a bootloader or an earlier kernel may
	 * have left it running), then deassert the configuration, SRAM and
	 * debug resets.
	 */
	ret = reset_control_assert(priv->rst_core);
	if (ret) {
		dev_err(priv->dev, "failed to assert core reset: %d\n", ret);
		goto err_pm_put;
	}

	ret = reset_control_deassert(priv->rst_cfg);
	if (ret) {
		dev_err(priv->dev, "failed to deassert cfg reset: %d\n", ret);
		goto err_pm_put;
	}

	ret = reset_control_deassert(priv->rst_sram);
	if (ret) {
		dev_err(priv->dev, "failed to deassert sram reset: %d\n", ret);
		goto err_assert_cfg;
	}

	ret = reset_control_deassert(priv->rst_debug);
	if (ret) {
		dev_err(priv->dev, "failed to deassert debug reset: %d\n", ret);
		goto err_assert_sram;
	}

	/* 2. Enable interconnect bus and SRAM clocks */
	ret = clk_prepare_enable(priv->clk_bus);
	if (ret) {
		dev_err(priv->dev, "failed to enable bus clock: %d\n", ret);
		goto err_assert_debug;
	}

	ret = clk_prepare_enable(priv->clk_sram);
	if (ret) {
		dev_err(priv->dev, "failed to enable sram clock: %d\n", ret);
		goto err_disable_bus_clk;
	}

	/* 3. Enable core clock */
	ret = clk_prepare_enable(priv->clk_core);
	if (ret) {
		dev_err(priv->dev, "failed to enable core clock: %d\n", ret);
		goto err_disable_sram_clk;
	}

	/* 4. Share SRAM A3_2 with the MCU subsystem: REMAP bit 1 */
	remap_val = sunxi_rproc_readl(priv->remap_va) | SUNXI_REMAP_SRAMA3_2_BIT;
	sunxi_rproc_writel(remap_val, priv->remap_va);
	sunxi_rproc_readl(priv->remap_va);

	/* 5. Clear both SRAM spaces */
	sunxi_rproc_memset_io(priv->sram0_va, 0, priv->sram0_size);
	sunxi_rproc_memset_io(priv->sram1_va, 0, priv->sram1_size);

	return 0;

err_disable_sram_clk:
	clk_disable_unprepare(priv->clk_sram);
err_disable_bus_clk:
	clk_disable_unprepare(priv->clk_bus);
err_assert_debug:
	reset_control_assert(priv->rst_debug);
err_assert_sram:
	reset_control_assert(priv->rst_sram);
err_assert_cfg:
	reset_control_assert(priv->rst_cfg);
err_pm_put:
	pm_runtime_put_sync(priv->dev);
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(sunxi_rproc_prepare);

VISIBLE_IF_KUNIT
int sunxi_rproc_unprepare(struct rproc *rproc)
{
	struct sunxi_rproc *priv = rproc->priv;

	sunxi_rproc_writel(sunxi_rproc_readl(priv->remap_va) & ~SUNXI_REMAP_SRAMA3_2_BIT,
			   priv->remap_va);
	sunxi_rproc_readl(priv->remap_va);

	clk_disable_unprepare(priv->clk_core);
	clk_disable_unprepare(priv->clk_sram);
	clk_disable_unprepare(priv->clk_bus);

	reset_control_assert(priv->rst_debug);
	reset_control_assert(priv->rst_sram);
	reset_control_assert(priv->rst_cfg);

	/* Synchronous: power off before an unbind disables runtime PM */
	pm_runtime_put_sync(priv->dev);

	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(sunxi_rproc_unprepare);

VISIBLE_IF_KUNIT
int sunxi_rproc_start(struct rproc *rproc)
{
	struct sunxi_rproc *priv = rproc->priv;
	const struct sunxi_rproc_cfg *cfg = priv->cfg;
	int ret;

	dev_dbg(priv->dev, "Starting %s core at entry 0x%llx\n",
		cfg->name, (u64)rproc->bootaddr);

	if (rproc->bootaddr > U32_MAX)
		return -EINVAL;

	/* Program the reset vector and flush it before releasing the core */
	sunxi_rproc_writel((u32)rproc->bootaddr,
			   priv->cfg_va + cfg->boot_reg_offset);
	sunxi_rproc_readl(priv->cfg_va + cfg->boot_reg_offset);

	ret = reset_control_deassert(priv->rst_core);
	if (ret) {
		dev_err(priv->dev, "failed to release core reset: %d\n", ret);
		return ret;
	}

	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(sunxi_rproc_start);

static int sunxi_rproc_stop(struct rproc *rproc)
{
	struct sunxi_rproc *priv = rproc->priv;
	const struct sunxi_rproc_cfg *cfg = priv->cfg;

	dev_dbg(priv->dev, "Halting %s core...\n", cfg->name);

	/* Assert reset so the core stops executing */
	return reset_control_assert(priv->rst_core);
}

/*
 * Kick payloads must outlive sunxi_rproc_kick(): the mailbox core queues the
 * message *pointer* while a previous request is still active and passes it to
 * the controller later, from its TX-done interrupt. Use
 * immutable static storage, one entry per vring, so nothing is rewritten
 * while queued.
 */
static const u32 sunxi_rproc_kick_msg[SUNXI_RPROC_MAX_VRINGS] = {
	0, 1, 2, 3, 4, 5, 6, 7
};

VISIBLE_IF_KUNIT
void sunxi_rproc_kick(struct rproc *rproc, int vqid)
{
	struct sunxi_rproc *priv = rproc->priv;
	int ret;

	if (!priv->mbox_chan) {
		dev_warn_once(priv->dev, "vring kick without a mailbox (no mboxes in DT)\n");
		return;
	}

	if (vqid < 0 || vqid >= ARRAY_SIZE(sunxi_rproc_kick_msg)) {
		dev_err_ratelimited(priv->dev,
				    "no kick payload for vring %d\n", vqid);
		return;
	}

	ret = mbox_send_message(priv->mbox_chan,
				(void *)&sunxi_rproc_kick_msg[vqid]);
	if (ret < 0)
		dev_err_ratelimited(priv->dev,
				    "failed to send mailbox kick: %d\n", ret);
}
EXPORT_SYMBOL_IF_KUNIT(sunxi_rproc_kick);

VISIBLE_IF_KUNIT
void *sunxi_rproc_da_to_va(struct rproc *rproc, u64 da, size_t len,
			   bool *is_iomem)
{
	struct sunxi_rproc *priv = rproc->priv;
	const struct sunxi_rproc_cfg *cfg = priv->cfg;
	void __iomem *va;
	size_t i;

	/* A zero length, or a da + len that wraps, matches no window */
	if (len == 0 || da > U64_MAX - len)
		return NULL;

	/*
	 * The address translation table holds the core's views of the SRAMs
	 * and their host addresses. Only the SRAMs are handled here; DRAM
	 * firmware, trace, vrings and buffers are registered carveouts, which
	 * rproc_da_to_va() looks up when this returns NULL.
	 */
	for (i = 0; i < cfg->att_size; i++) {
		const struct sunxi_rproc_att *att = &cfg->att[i];

		if (da < att->da || da + len > att->da + att->size)
			continue;

		va = sunxi_rproc_sram_va(priv, att->sa + (da - att->da), len);
		/* is_iomem is only set for an address that is returned */
		if (va && is_iomem)
			*is_iomem = !!(att->flags & SUNXI_RPROC_ATT_IOMEM);
		return (__force void *)va;
	}

	return NULL;
}
EXPORT_SYMBOL_IF_KUNIT(sunxi_rproc_da_to_va);

/* The E906 is RV32: refuse firmware for another core before it is loaded */
static int sunxi_rproc_sanity_check(struct rproc *rproc,
				    const struct firmware *fw)
{
	int ret;

	ret = rproc_elf_sanity_check(rproc, fw);
	if (ret)
		return ret;

	if (fw_elf_get_class(fw) != ELFCLASS32 ||
	    elf_hdr_get_e_machine(ELFCLASS32, fw->data) != EM_RISCV) {
		dev_err(&rproc->dev, "firmware is not a 32-bit RISC-V ELF\n");
		return -EINVAL;
	}

	return 0;
}

/*
 * The memory regions are registered here rather than in prepare(): the core
 * cleans up carveouts and dump segments only once parse_fw() has succeeded.
 * The entries are allocated first, so a failure leaves nothing behind.
 */
VISIBLE_IF_KUNIT
int sunxi_rproc_parse_fw(struct rproc *rproc, const struct firmware *fw)
{
	struct sunxi_rproc *priv = rproc->priv;
	struct rproc_mem_entry *mem[SUNXI_RPROC_MAX_RMEM];
	unsigned int i;
	int ret;

	for (i = 0; i < priv->num_rmem; i++) {
		const struct sunxi_rproc_rmem *rmem = &priv->rmem[i];

		/*
		 * The device address is the host physical address, also for a
		 * pool on an E906 SRAM: virtio writes host addresses into the
		 * vring descriptors (no VIRTIO_F_ACCESS_PLATFORM), so the
		 * firmware maps them to its own view of the SRAM.
		 */
		mem[i] = rproc_mem_entry_init(priv->dev, rmem->va,
					      (dma_addr_t)rmem->phys,
					      rmem->size, (u32)rmem->phys, NULL,
					      NULL, "%s", rmem->name);
		if (!mem[i]) {
			ret = -ENOMEM;
			goto err_free_mem;
		}
		mem[i]->is_iomem = rmem->is_iomem;
	}

	/*
	 * -EINVAL: no resource table, or one the core rejects. The firmware
	 * then runs without virtio, as with stm32.
	 */
	ret = rproc_elf_load_rsc_table(rproc, fw);
	if (ret == -EINVAL)
		dev_dbg(&rproc->dev,
			"no usable resource table in the firmware\n");
	else if (ret)
		goto err_free_mem;

	for (i = 0; i < priv->num_rmem; i++)
		rproc_add_carveout(rproc, mem[i]);

	sunxi_rproc_add_dump_segments(rproc);

	return 0;

err_free_mem:
	while (i--)
		kfree(mem[i]);
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(sunxi_rproc_parse_fw);

VISIBLE_IF_KUNIT
const struct rproc_ops sunxi_rproc_ops = {
	.prepare        = sunxi_rproc_prepare,
	.unprepare      = sunxi_rproc_unprepare,
	.start          = sunxi_rproc_start,
	.stop           = sunxi_rproc_stop,
	.kick           = sunxi_rproc_kick,
	.da_to_va       = sunxi_rproc_da_to_va,
	.get_boot_addr  = rproc_elf_get_boot_addr,
	.load           = rproc_elf_load_segments,
	.parse_fw       = sunxi_rproc_parse_fw,
	.find_loaded_rsc_table = rproc_elf_find_loaded_rsc_table,
	.sanity_check   = sunxi_rproc_sanity_check,
};
EXPORT_SYMBOL_IF_KUNIT(sunxi_rproc_ops);

static int sunxi_rproc_map_sram(struct platform_device *pdev, const char *name,
				void __iomem **va, phys_addr_t *phys,
				size_t *size)
{
	struct device *dev = &pdev->dev;
	struct sunxi_rproc *priv = platform_get_drvdata(pdev);
	struct resource *res;
	u64 da;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);
	*va = devm_ioremap_resource_wc(dev, res);
	if (IS_ERR(*va))
		return dev_err_probe(dev, PTR_ERR(*va),
				     "failed to map '%s'\n", name);

	/* The core's address map comes from the SoC table: they must agree */
	if (sunxi_rproc_sys_to_da(priv->cfg, res->start, resource_size(res),
				  &da))
		return dev_err_probe(dev, -EINVAL,
				     "'%s' %pR is not in the %s address map\n",
				     name, res, priv->cfg->name);

	*phys = res->start;
	*size = resource_size(res);

	return 0;
}

static int sunxi_rproc_register_mem(struct platform_device *pdev,
				    struct sunxi_rproc *priv)
{
	struct device *dev = &pdev->dev;
	struct resource *res;
	int ret;

	priv->cfg_va = devm_platform_ioremap_resource_byname(pdev, "cfg");
	if (IS_ERR(priv->cfg_va))
		return dev_err_probe(dev, PTR_ERR(priv->cfg_va),
				     "failed to map 'cfg'\n");

	ret = sunxi_rproc_map_sram(pdev, "sram-a3-0", &priv->sram0_va,
				   &priv->sram0_phys, &priv->sram0_size);
	if (ret)
		return ret;

	ret = sunxi_rproc_map_sram(pdev, "sram-a3-1", &priv->sram1_va,
				   &priv->sram1_phys, &priv->sram1_size);
	if (ret)
		return ret;

	/*
	 * The remap register sits in the PRCM block and is shared with the DSP,
	 * so map it without claiming the region.
	 */
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "remap");
	if (!res)
		return dev_err_probe(dev, -EINVAL,
				     "missing 'remap' register\n");
	priv->remap_va = devm_ioremap(dev, res->start, resource_size(res));
	if (!priv->remap_va)
		return dev_err_probe(dev, -ENOMEM, "failed to map 'remap'\n");

	return 0;
}

static int sunxi_rproc_parse_memory_regions(struct sunxi_rproc *priv)
{
	struct device *dev = priv->dev;
	struct device_node *np = dev->of_node;
	int i, count, ret;

	count = of_reserved_mem_region_count(np);
	if (count <= 0)
		return 0;
	if (count > SUNXI_RPROC_MAX_RMEM)
		return dev_err_probe(dev, -EINVAL,
				     "too many memory-region entries (%d)\n",
				     count);

	/* memory-region[0] is the DMA pool for vrings and vdev buffers */
	ret = devm_of_reserved_mem_device_init(dev);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to set up the DMA pool\n");

	for (i = 0; i < count; i++) {
		struct sunxi_rproc_rmem *rmem = &priv->rmem[i];
		struct resource res;
		void __iomem *sram;

		ret = of_reserved_mem_region_to_resource(np, i, &res);
		if (ret)
			return dev_err_probe(dev, ret,
					     "invalid memory-region %d\n", i);

		/* The core uses 32-bit addresses (carveout da is a u32) */
		if (res.end > U32_MAX)
			return dev_err_probe(dev, -EINVAL,
					     "memory-region %d above 4 GiB\n", i);

		if (of_property_read_string_index(np, "memory-region-names", i,
						  &rmem->name))
			rmem->name =
				devm_kasprintf(dev, GFP_KERNEL, "rmem%d", i);
		if (!rmem->name)
			return -ENOMEM;

		rmem->phys = res.start;
		rmem->size = resource_size(&res);

		/* A pool on one of the core's SRAMs reuses its mapping */
		sram = sunxi_rproc_sram_va(priv, rmem->phys, rmem->size);
		if (sram) {
			rmem->va = (__force void *)sram;
			rmem->is_iomem = true;
			priv->num_rmem++;
			continue;
		}

		/*
		 * DRAM is seen 1:1 by the core, outside the windows of its
		 * address map: a region inside one would reach SRAM instead.
		 */
		if (sunxi_rproc_att_overlaps(priv->cfg, rmem->phys, rmem->size))
			return dev_err_probe(dev, -EINVAL,
					     "memory-region %d %pR is not visible to the core\n",
					     i, &res);

		/* Same attribute as the DMA pool, so no WB/WC alias */
		rmem->va =
			devm_memremap(dev, rmem->phys, rmem->size, MEMREMAP_WC);
		if (IS_ERR(rmem->va))
			return dev_err_probe(dev, PTR_ERR(rmem->va),
					     "failed to map %s\n", rmem->name);
		priv->num_rmem++;
	}

	return 0;
}

static void sunxi_rproc_free_mbox(struct sunxi_rproc *priv)
{
	if (priv->mbox_chan)
		mbox_free_channel(priv->mbox_chan);
	priv->mbox_chan = NULL;

	/* Once the channel is freed, no rx callback can queue the work */
	cancel_work_sync(&priv->vq_work);
}

static int sunxi_rproc_probe(struct platform_device *pdev)
{
	static const char * const pd_names[] = { "riscv", "sram" };
	static const struct dev_pm_domain_attach_data pd_data = {
		.pd_names = pd_names,
		.num_pd_names = ARRAY_SIZE(pd_names),
	};
	struct device *dev = &pdev->dev;
	const char *fw_name = "riscv-firmware.elf";
	struct dev_pm_domain_list *pd_list;
	struct sunxi_rproc *priv;
	struct rproc *rproc;
	int ret;

	/* Optional firmware-name: the default is kept only when it is absent */
	ret = rproc_of_parse_firmware(dev, 0, &fw_name);
	if (ret && ret != -EINVAL)
		return dev_err_probe(dev, ret, "invalid firmware-name\n");

	rproc = devm_rproc_alloc(dev, dev_name(dev), &sunxi_rproc_ops,
				 fw_name, sizeof(*priv));
	if (!rproc)
		return -ENOMEM;

	ret = dma_set_coherent_mask(dev, DMA_BIT_MASK(32));
	if (ret)
		return dev_err_probe(dev, ret, "failed to set 32-bit DMA coherent mask\n");

	priv = rproc->priv;
	priv->rproc = rproc;
	priv->dev = dev;
	priv->cfg = device_get_match_data(dev);
	if (!priv->cfg)
		return -ENODEV;
	platform_set_drvdata(pdev, priv);

	/* Crash dumps are 32-bit RISC-V ELF files */
	rproc_coredump_set_elf_info(rproc, ELFCLASS32, EM_RISCV);

	/*
	 * The core and its SRAM sit in two PPU power domains. With more than
	 * one domain the driver core does not attach them, so do it here;
	 * runtime PM of this device then powers both, from prepare() to
	 * unprepare().
	 */
	ret = devm_pm_domain_attach_list(dev, &pd_data, &pd_list);
	if (ret < 0)
		return dev_err_probe(dev, ret,
				     "failed to attach power domains\n");

	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	priv->clk_bus = devm_clk_get(dev, "bus");
	if (IS_ERR(priv->clk_bus))
		return dev_err_probe(dev, PTR_ERR(priv->clk_bus),
				     "failed to get 'bus' clock\n");

	priv->clk_core = devm_clk_get(dev, "core");
	if (IS_ERR(priv->clk_core))
		return dev_err_probe(dev, PTR_ERR(priv->clk_core),
				     "failed to get 'core' clock\n");

	priv->clk_sram = devm_clk_get(dev, "sram");
	if (IS_ERR(priv->clk_sram))
		return dev_err_probe(dev, PTR_ERR(priv->clk_sram),
				     "failed to get 'sram' clock\n");

	priv->rst_cfg = devm_reset_control_get_exclusive(dev, "cfg");
	if (IS_ERR(priv->rst_cfg))
		return dev_err_probe(dev, PTR_ERR(priv->rst_cfg),
				     "failed to get 'cfg' reset\n");

	priv->rst_core = devm_reset_control_get_exclusive(dev, "core");
	if (IS_ERR(priv->rst_core))
		return dev_err_probe(dev, PTR_ERR(priv->rst_core),
				     "failed to get 'core' reset\n");

	priv->rst_sram = devm_reset_control_get_exclusive(dev, "sram");
	if (IS_ERR(priv->rst_sram))
		return dev_err_probe(dev, PTR_ERR(priv->rst_sram),
				     "failed to get 'sram' reset\n");

	priv->rst_debug = devm_reset_control_get_exclusive(dev, "debug");
	if (IS_ERR(priv->rst_debug))
		return dev_err_probe(dev, PTR_ERR(priv->rst_debug),
				     "failed to get 'debug' reset\n");

	/* Configuration block, both SRAM spaces and the remap register */
	ret = sunxi_rproc_register_mem(pdev, priv);
	if (ret)
		return ret;

	/* memory-region: DMA pool and carveouts */
	ret = sunxi_rproc_parse_memory_regions(priv);
	if (ret)
		return ret;

	/* Mailbox (optional: without it the core runs standalone) */
	INIT_WORK(&priv->vq_work, sunxi_rproc_vq_work);

	if (of_property_present(dev->of_node, "mboxes")) {
		priv->workqueue = devm_alloc_ordered_workqueue(dev, "%s",
							       WQ_HIGHPRI,
							       dev_name(dev));
		if (!priv->workqueue)
			return -ENOMEM;

		priv->cl.dev = dev;
		priv->cl.rx_callback = sunxi_rproc_mb_rx_callback;
		priv->cl.tx_block = false;
		priv->cl.knows_txdone = false;

		/* One channel: kicks to the core and notifications from it */
		priv->mbox_chan = mbox_request_channel(&priv->cl, 0);
		if (IS_ERR(priv->mbox_chan)) {
			ret = PTR_ERR(priv->mbox_chan);
			priv->mbox_chan = NULL;
			return dev_err_probe(dev, ret,
					     "failed to request mailbox\n");
		}
	} else {
		dev_dbg(dev,
			"no mboxes configured; operating in standalone mode\n");
	}

	ret = rproc_add(rproc);
	if (ret) {
		sunxi_rproc_free_mbox(priv);
		return dev_err_probe(dev, ret,
				     "failed to register rproc device\n");
	}

	return 0;
}

static void sunxi_rproc_remove(struct platform_device *pdev)
{
	struct sunxi_rproc *priv = platform_get_drvdata(pdev);

	/*
	 * rproc_del() stops the core and removes the virtio devices, which may
	 * still kick, so the mailbox must outlive it.
	 */
	rproc_del(priv->rproc);

	sunxi_rproc_free_mbox(priv);
}

/*
 * System sleep powers off the core and the SRAM its firmware runs from, and
 * nothing would restart it on resume. Refuse to sleep until it is stopped,
 * and refuse a boot (an auto boot whose firmware arrives late, or a start
 * from sysfs) until resume.
 */
VISIBLE_IF_KUNIT
int sunxi_rproc_suspend(struct device *dev)
{
	struct sunxi_rproc *priv = dev_get_drvdata(dev);
	struct rproc *rproc = priv->rproc;
	int ret = 0;

	/*
	 * A boot in progress sets the state only at its end: wait for it.
	 * prepare() runs under the same lock and checks sleeping.
	 */
	mutex_lock(&rproc->lock);
	if (rproc->state != RPROC_OFFLINE) {
		dev_err(dev, "stop the remote processor before system sleep\n");
		ret = -EBUSY;
	} else {
		priv->sleeping = true;
	}
	mutex_unlock(&rproc->lock);

	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(sunxi_rproc_suspend);

VISIBLE_IF_KUNIT
int sunxi_rproc_resume(struct device *dev)
{
	struct sunxi_rproc *priv = dev_get_drvdata(dev);

	mutex_lock(&priv->rproc->lock);
	priv->sleeping = false;
	mutex_unlock(&priv->rproc->lock);

	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(sunxi_rproc_resume);

static DEFINE_SIMPLE_DEV_PM_OPS(sunxi_rproc_pm_ops, sunxi_rproc_suspend,
				sunxi_rproc_resume);

static const struct of_device_id sunxi_rproc_of_match[] = {
	/* A523, A527 and T527 are one die: one compatible covers all three */
	{ .compatible = "allwinner,sun55i-a523-rproc",
	  .data = &sun55i_riscv_cfg },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, sunxi_rproc_of_match);

static struct platform_driver sunxi_rproc_driver = {
	.probe = sunxi_rproc_probe,
	.remove = sunxi_rproc_remove,
	.driver = {
		.name = DRIVER_NAME,
		.of_match_table = sunxi_rproc_of_match,
		.pm = pm_sleep_ptr(&sunxi_rproc_pm_ops),
	},
};
module_platform_driver(sunxi_rproc_driver);

MODULE_AUTHOR("Tim Michals <tcmichals@gmail.com>");
MODULE_DESCRIPTION("Allwinner XuanTie E906 RISC-V Remoteproc Driver");
MODULE_LICENSE("GPL");
