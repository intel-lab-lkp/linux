// SPDX-License-Identifier: GPL-2.0
/*
 * Endpoint Function Driver to implement Non-Transparent Bridge functionality
 * Between PCI RC and EP
 *
 * Copyright (C) 2020 Texas Instruments
 * Copyright (C) 2022 NXP
 *
 * Based on pci-epf-ntb.c
 * Author: Frank Li <Frank.Li@nxp.com>
 * Author: Kishon Vijay Abraham I <kishon@ti.com>
 */

/*
 * +------------+         +---------------------------------------+
 * |            |         |                                       |
 * +------------+         |                        +--------------+
 * | NTB        |         |                        | NTB          |
 * | NetDev     |         |                        | NetDev       |
 * +------------+         |                        +--------------+
 * | NTB        |         |                        | NTB          |
 * | Transfer   |         |                        | Transfer     |
 * +------------+         |                        +--------------+
 * |            |         |                        |              |
 * |  PCI NTB   |         |                        |              |
 * |    EPF     |         |                        |              |
 * |   Driver   |         |                        | PCI Virtual  |
 * |            |         +---------------+        | NTB Driver   |
 * |            |         | PCI EP NTB    |<------>|              |
 * |            |         |  FN Driver    |        |              |
 * +------------+         +---------------+        +--------------+
 * |            |         |               |        |              |
 * |  PCI Bus   | <-----> |  PCI EP Bus   |        |  Virtual PCI |
 * |            |  PCI    |               |        |     Bus      |
 * +------------+         +---------------+--------+--------------+
 * PCIe Root Port                        PCI EP
 */

#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/dma/edma.h>
#include <linux/dma-mapping.h>
#include <linux/dmaengine.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/overflow.h>
#include <linux/slab.h>

#include <linux/pci-ep-msi.h>
#include <linux/pci-epc.h>
#include <linux/pci-epf.h>
#include <linux/pci-epf-ntb.h>
#include <linux/ntb.h>

static struct workqueue_struct *kpcintb_workqueue;

#define SPAD_COUNT			64
#define DB_COUNT			4
#define NTB_MW_OFFSET			2
#define MAX_MW				4

/* Limit per-work execution to avoid monopolizing kworker on doorbell storms. */
#define VNTB_PEER_DB_WORK_BUDGET	5

enum epf_ntb_bar {
	BAR_CONFIG,
	BAR_DB,
	BAR_MW1,
	BAR_MW2,
	BAR_MW3,
	BAR_MW4,
	BAR_DMA,
	VNTB_BAR_NUM,
};

enum epf_irq_slot {
	EPF_IRQ_LINK = 0,
	EPF_IRQ_RESERVED_DB, /* Historically skipped slot */
	EPF_IRQ_DB_START,
};

#define MIN_DB_COUNT			(EPF_IRQ_DB_START + 1)

struct epf_ntb_dma {
	struct mutex lock; /* Serialize DMA submap and MW updates */
	struct epf_ntb_dma_ctrl ctrl;
	struct dma_chan *dchan[EDMA_MAX_RD_CH];
	void *bar_scratch;
	dma_addr_t bar_scratch_phys;
	size_t bar_scratch_size;
	struct pci_epf_bar_submap submap[EDMA_MAX_RD_CH + 3];
	struct pci_epf_bar_submap *reg_submap;
	unsigned int num_submap;
	u16 rd_ch_cnt;
	bool mw_fallback; /* The MW spans the whole shared BAR */
};

struct epf_ntb {
	struct ntb_dev *ntb;
	struct pci_epf *epf;
	struct config_group group;

	u32 num_mws;
	u32 db_count;
	u32 spad_count;
	u64 mws_size[MAX_MW];
	atomic64_t db;
	atomic64_t peer_db_pending;
	struct work_struct peer_db_work;
	u32 vbus_number;
	u16 vntb_pid;
	u16 vntb_vid;

	/* Serialize HOST and VHOST link state changes. */
	struct mutex link_lock;
	bool host_link_enabled;
	bool vhost_link_enabled;
	bool peer_msix;

	/*
	 * True when doorbells are interrupt-driven (MSI or embedded), false
	 * when polled.
	 */
	bool msi_doorbell;
	u32 spad_size;
	u32 msix_table_offset;

	enum pci_barno epf_ntb_bar[VNTB_BAR_NUM];

	struct epf_ntb_ctrl *reg;
	struct epf_ntb_dma *dma;

	u32 *epf_db;

	phys_addr_t vpci_mw_phy[MAX_MW];
	void __iomem *vpci_mw_addr[MAX_MW];

	struct delayed_work cmd_handler;
	struct pci_bus *vpci_bus;
};

#define to_epf_ntb(epf_group) container_of((epf_group), struct epf_ntb, group)

static struct epf_ntb *ntb_ndev(struct ntb_dev *ntb)
{
	return ntb->pdev->sysdata;
}

static struct pci_epf_header epf_ntb_header = {
	.vendorid	= PCI_ANY_ID,
	.deviceid	= PCI_ANY_ID,
	.baseclass_code	= PCI_BASE_CLASS_MEMORY,
	.interrupt_pin	= PCI_INTERRUPT_INTA,
};

static void epf_ntb_update_link(struct epf_ntb *ntb)
{
	u16 link_status = READ_ONCE(ntb->reg->link_status);

	/* The link is usable only after both sides have enabled it. */
	if (ntb->host_link_enabled && ntb->vhost_link_enabled)
		link_status |= EPF_NTB_LINK_STATUS_UP;
	else
		link_status &= ~EPF_NTB_LINK_STATUS_UP;

	WRITE_ONCE(ntb->reg->link_status, link_status);
}

static int epf_ntb_notify_link(struct ntb_dev *ndev)
{
	struct epf_ntb *ntb = ntb_ndev(ndev);
	struct pci_epf *epf = ntb->epf;
	unsigned int irq_type;
	int ret;

	ntb_link_event(ndev);

	irq_type = ntb->peer_msix ? PCI_IRQ_MSIX : PCI_IRQ_MSI;
	ret = pci_epc_raise_irq(epf->epc, epf->func_no, epf->vfunc_no,
				irq_type, EPF_IRQ_LINK + 1);
	if (ret)
		dev_err(&epf->dev, "Failed to raise link event IRQ: %d\n", ret);

	return ret;
}

/**
 * epf_ntb_set_link_enabled() - Set HOST link enablement
 * @ntb: NTB device that facilitates communication between HOST and VHOST
 * @enabled: true when the HOST has enabled the link
 *
 * Returns: Zero for success, or an error code in case of failure
 */
static int epf_ntb_set_link_enabled(struct epf_ntb *ntb, bool enabled)
{
	bool notify;

	scoped_guard(mutex, &ntb->link_lock) {
		notify = ntb->host_link_enabled != enabled &&
			 ntb->vhost_link_enabled;
		ntb->host_link_enabled = enabled;
		epf_ntb_update_link(ntb);
	}

	if (notify)
		return epf_ntb_notify_link(ntb->ntb);

	return 0;
}

/**
 * epf_ntb_is_bar_used() - Check if a bar is used in the ntb configuration
 * @ntb: NTB device that facilitates communication between HOST and VHOST
 * @barno: Checked bar number
 *
 * Returns: true if used, false if free.
 */
static bool epf_ntb_is_bar_used(struct epf_ntb *ntb,
				enum pci_barno barno)
{
	int i;

	/* BAR_DMA is checked separately because it may share an MW BAR. */
	for (i = 0; i < BAR_DMA; i++) {
		if (ntb->epf_ntb_bar[i] == barno)
			return true;
	}

	return false;
}

static u64 epf_ntb_dma_bar_offset(struct epf_ntb *ntb, enum pci_barno barno)
{
	unsigned int i;

	for (i = 0; i < ntb->num_mws; i++)
		if (ntb->epf_ntb_bar[BAR_MW1 + i] == barno)
			return ntb->mws_size[i];

	return 0;
}

static bool epf_ntb_dma_shares_bar(struct epf_ntb *ntb, enum pci_barno barno)
{
	return ntb->dma && ntb->epf_ntb_bar[BAR_DMA] == barno;
}

struct epf_ntb_dma_filter {
	struct device *dev;
	int chan_id;
};

static bool epf_ntb_dma_filter(struct dma_chan *chan, void *data)
{
	struct epf_ntb_dma_filter *filter = data;

	return chan->device->dev == filter->dev &&
	       chan->chan_id == filter->chan_id;
}

static int epf_ntb_dma_add_region(struct epf_ntb_dma *dma,
				  const struct pci_epc_aux_resource *resource,
				  dma_addr_t target_addr,
				  enum pci_barno barno, size_t align, u32 *next,
				  struct epf_ntb_dma_region_ctrl *region)
{
	resource_size_t delta, map_size, size;
	struct pci_epf_bar_submap *submap;
	dma_addr_t base;

	if (!resource->size || resource->size > U32_MAX)
		return -EINVAL;

	region->size = resource->size;
	if (resource->bar != NO_BAR) {
		if (resource->bar < BAR_0 || resource->bar > BAR_5 ||
		    resource->bar_offset > U32_MAX)
			return -EINVAL;

		region->bar = resource->bar;
		region->offset = resource->bar_offset;
		return 0;
	}
	submap = &dma->submap[dma->num_submap];

	/*
	 * The RC is trusted with endpoint-local DMA. Map the aligned span
	 * required by the EPC, but advertise only the resource itself.
	 */
	base = ALIGN_DOWN(target_addr, align);
	delta = target_addr - base;
	if (check_add_overflow(delta, resource->size, &size))
		return -EOVERFLOW;
	map_size = ALIGN(size, align);
	if (map_size < size || map_size > U32_MAX - *next)
		return -EOVERFLOW;

	submap->phys_addr = base;
	submap->size = map_size;
	region->bar = barno;
	region->offset = *next + delta;
	*next += map_size;
	dma->num_submap++;

	return 0;
}

/* DW eDMA */

static int epf_ntb_dw_edma_claim(struct device *dev, int chan_id,
				 struct dma_chan **dchan)
{
	struct epf_ntb_dma_filter filter = {
		.dev = dev,
		.chan_id = chan_id,
	};
	dma_cap_mask_t mask;

	dma_cap_zero(mask);
	dma_cap_set(DMA_SLAVE, mask);
	*dchan = dma_request_channel(mask, epf_ntb_dma_filter, &filter);

	return *dchan ? 0 : -EBUSY;
}

static void epf_ntb_dw_edma_release_channels(struct epf_ntb_dma *dma)
{
	unsigned int i;

	for (i = 0; i < dma->rd_ch_cnt; i++) {
		if (!dma->dchan[i])
			continue;

		dma_release_channel(dma->dchan[i]);
	}
}

static const struct pci_epc_aux_resource *
epf_ntb_dw_edma_find_desc(const struct pci_epc_aux_resource *resources,
			  unsigned int count, u16 chan_id)
{
	unsigned int i;

	for (i = 0; i < count; i++)
		if (resources[i].type == PCI_EPC_AUX_DMA_DESC_MEM &&
		    resources[i].u.dma_desc.chan_id == chan_id)
			return &resources[i];

	return NULL;
}

static int epf_ntb_dw_edma_collect(struct epf_ntb *ntb,
				   struct epf_ntb_dma *dma,
				   const struct pci_epc_aux_resource *ctrl,
				   const struct pci_epc_aux_resource *resources,
				   unsigned int count)
{
	struct dw_edma_chan_config chan_config = {
		.flags = DW_EDMA_CH_CONFIG_IRQ_MODE,
		.irq_mode = DW_EDMA_CH_IRQ_REMOTE,
	};
	struct dma_slave_config config = {
		.peripheral_config = &chan_config,
		.peripheral_size = sizeof(chan_config),
	};
	enum pci_barno barno = ntb->epf_ntb_bar[BAR_DMA];
	const struct pci_epc_features *features;
	struct device *dma_dev;
	unsigned int i;
	size_t align;
	u32 next = 0;
	u64 offset;
	int ret;

	if (ctrl->u.dma_ctrl.reg_layout_data != EDMA_MF_EDMA_UNROLL)
		return -EOPNOTSUPP;

	dma->rd_ch_cnt = ctrl->u.dma_ctrl.rc_to_ep_ch_cnt;

	features = pci_epc_get_features(ntb->epf->epc, ntb->epf->func_no,
					ntb->epf->vfunc_no);
	/* DWC descriptor memory always needs subrange mappings. */
	if (!features || !features->subrange_mapping ||
	    !features->dynamic_inbound_mapping)
		return -EOPNOTSUPP;

	align = features->align ?: 1;
	if (!is_power_of_2(align))
		return -EINVAL;

	if (barno == ntb->epf_ntb_bar[BAR_CONFIG] ||
	    barno == ntb->epf_ntb_bar[BAR_DB])
		return -EINVAL;

	offset = epf_ntb_dma_bar_offset(ntb, barno);
	if (pci_epc_get_next_free_bar(features, barno) != barno ||
	    (!offset && epf_ntb_is_bar_used(ntb, barno)))
		return -EINVAL;
	if (offset > U32_MAX)
		return -EOVERFLOW;
	if (offset && (!is_power_of_2(offset) || !IS_ALIGNED(offset, align)))
		return -EINVAL;
	dma->ctrl.submap.offset = offset;
	next = offset;
	if (next) {
		/*
		 * submap[0] covers the MW prefix. Keep its temporary
		 * target at address 0 until the MW translation is
		 * installed.
		 */
		dma->submap[0].size = next;
		dma->num_submap = 1;
	}

	dma->ctrl.magic = EPF_NTB_DMA_MAGIC;
	dma->ctrl.revision = EPF_NTB_DMA_REVISION;
	dma->ctrl.type = EPF_NTB_DMA_TYPE_DW_EDMA;
	dma->ctrl.submap.bar = barno;
	dma->ctrl.length = offsetof(struct epf_ntb_dma_ctrl,
				    chan[dma->rd_ch_cnt]);

	if (ctrl->bar == NO_BAR)
		dma->reg_submap = &dma->submap[dma->num_submap];
	ret = epf_ntb_dma_add_region(dma, ctrl, ctrl->phys_addr,
				     barno, align, &next, &dma->ctrl.reg);
	if (ret)
		return ret;

	/* DW eDMA static IDs place read channels after all write channels. */
	for (i = 0; i < dma->rd_ch_cnt; i++) {
		u16 chan_id = ctrl->u.dma_ctrl.ep_to_rc_ch_cnt + i;
		struct epf_ntb_dma_chan_ctrl *chan = &dma->ctrl.chan[i];
		const struct pci_epc_aux_resource *desc;
		dma_addr_t dma_addr;

		desc = epf_ntb_dw_edma_find_desc(resources, count, chan_id);
		if (!desc)
			return -EINVAL;
		dma_addr = desc->u.dma_desc.dma_addr;

		ret = epf_ntb_dma_add_region(dma, desc, dma_addr, barno,
					     align, &next, &chan->desc);
		if (ret)
			return ret;
		chan->desc_addr_lo = lower_32_bits(dma_addr);
		chan->desc_addr_hi = upper_32_bits(dma_addr);
	}
	dma->ctrl.submap.size = next - dma->ctrl.submap.offset;

	dma_dev = ntb->epf->epc->dev.parent;
	for (i = 0; i < dma->rd_ch_cnt; i++) {
		u16 chan_id = ctrl->u.dma_ctrl.ep_to_rc_ch_cnt + i;

		ret = epf_ntb_dw_edma_claim(dma_dev, chan_id, &dma->dchan[i]);
		if (ret)
			return ret;
	}

	for (i = 0; i < dma->rd_ch_cnt; i++) {
		ret = dmaengine_slave_config(dma->dchan[i], &config);
		if (ret)
			return ret;
	}

	return 0;
}

/* Common endpoint DMA */

static void epf_ntb_dma_release_channels(struct epf_ntb_dma *dma)
{
	switch (dma->ctrl.type) {
	case EPF_NTB_DMA_TYPE_DW_EDMA:
		epf_ntb_dw_edma_release_channels(dma);
		break;
	}
}

static int epf_ntb_dma_collect(struct epf_ntb *ntb)
{
	const struct pci_epc_aux_resource *ctrl = NULL;
	struct device *dma_dev;
	dma_addr_t dma_addr;
	unsigned int i;
	int count, ret;

	if (ntb->epf_ntb_bar[BAR_DMA] == NO_BAR)
		return 0;

	count = pci_epc_get_aux_resources_count(ntb->epf->epc,
						ntb->epf->func_no,
						ntb->epf->vfunc_no);
	if (count <= 0)
		return count ?: -ENODEV;

	struct pci_epc_aux_resource *resources __free(kfree) =
		kcalloc(count, sizeof(*resources), GFP_KERNEL);
	if (!resources)
		return -ENOMEM;

	ret = pci_epc_get_aux_resources(ntb->epf->epc, ntb->epf->func_no,
					ntb->epf->vfunc_no, resources, count);
	if (ret)
		return ret;

	for (i = 0; i < count; i++) {
		if (resources[i].type != PCI_EPC_AUX_DMA_CTRL_MMIO)
			continue;
		if (ctrl)
			return -EINVAL;
		ctrl = &resources[i];
	}
	if (!ctrl)
		return -ENODEV;

	struct epf_ntb_dma *dma __free(kfree) =
		kzalloc(sizeof(*dma), GFP_KERNEL);
	if (!dma)
		return -ENOMEM;

	mutex_init(&dma->lock);

	switch (ctrl->u.dma_ctrl.reg_layout) {
	case PCI_EPC_AUX_DMA_REG_LAYOUT_DW_EDMA:
		ret = epf_ntb_dw_edma_collect(ntb, dma, ctrl, resources, count);
		break;
	default:
		return -EOPNOTSUPP;
	}
	if (ret) {
		epf_ntb_dma_release_channels(dma);
		return ret;
	}

	/*
	 * CTRL_MMIO carries a CPU physical address, while DMA_DESC_MEM already
	 * carries an endpoint DMA address. Convert only the former.
	 */
	if (dma->reg_submap) {
		dma_dev = ntb->epf->epc->dev.parent;
		dma_addr = dma_map_resource(dma_dev, dma->reg_submap->phys_addr,
					    dma->reg_submap->size,
					    DMA_BIDIRECTIONAL, 0);
		if (dma_mapping_error(dma_dev, dma_addr)) {
			epf_ntb_dma_release_channels(dma);
			return -EIO;
		}
		dma->reg_submap->phys_addr = dma_addr;
	}

	ntb->dma = no_free_ptr(dma);

	return 0;
}

static void epf_ntb_dma_release(struct epf_ntb *ntb)
{
	struct epf_ntb_dma *dma = ntb->dma;
	struct device *dev;

	if (!dma)
		return;

	epf_ntb_dma_release_channels(dma);
	dev = ntb->epf->epc->dev.parent;
	if (dma->reg_submap)
		dma_unmap_resource(dev, dma->reg_submap->phys_addr,
				   dma->reg_submap->size, DMA_BIDIRECTIONAL, 0);
	if (dma->bar_scratch)
		dma_free_coherent(dev, dma->bar_scratch_size,
				  dma->bar_scratch, dma->bar_scratch_phys);
	kfree(dma);
	ntb->dma = NULL;
}

static int epf_ntb_dma_bar_init(struct epf_ntb *ntb)
{
	struct device *dev = ntb->epf->epc->dev.parent;
	const struct pci_epc_features *features;
	struct epf_ntb_dma *dma = ntb->dma;
	struct pci_epf_bar *bar;
	enum pci_barno barno;
	size_t backing_size;
	u32 mapped_size;
	int ret;

	features = pci_epc_get_features(ntb->epf->epc, ntb->epf->func_no,
					ntb->epf->vfunc_no);
	if (!features)
		return -EOPNOTSUPP;

	barno = ntb->epf_ntb_bar[BAR_DMA];
	mapped_size = dma->ctrl.submap.offset + dma->ctrl.submap.size;
	/*
	 * Submaps cannot be installed until the host assigns the BAR address.
	 * Use address 0 for the temporary BAR Match Mode mapping, as is done
	 * for regular vNTB MW BARs.
	 */
	ret = pci_epf_assign_bar_space(ntb->epf, mapped_size, barno, features,
				       PRIMARY_INTERFACE, 0);
	if (ret)
		return ret;

	bar = &ntb->epf->bar[barno];
	if (bar->size > U32_MAX)
		return -EOVERFLOW;

	backing_size = bar->size - mapped_size;
	if (backing_size) {
		/* Back the BAR tail added by the power-of-two size rounding. */
		dma->bar_scratch = dma_alloc_coherent(dev, backing_size,
						      &dma->bar_scratch_phys,
						      GFP_KERNEL);
		if (!dma->bar_scratch)
			return -ENOMEM;
		dma->bar_scratch_size = backing_size;
		if (!IS_ALIGNED(dma->bar_scratch_phys, features->align ?: 1))
			return -EINVAL;

		dma->submap[dma->num_submap++] = (struct pci_epf_bar_submap) {
			.phys_addr = dma->bar_scratch_phys,
			.size = backing_size,
		};
	}

	return pci_epc_set_bar(ntb->epf->epc, ntb->epf->func_no,
			       ntb->epf->vfunc_no, bar);
}

static void epf_ntb_dma_bar_clear(struct epf_ntb *ntb)
{
	struct epf_ntb_dma *dma = ntb->dma;
	struct pci_epf_bar *bar;
	enum pci_barno barno;

	if (!dma)
		return;

	barno = ntb->epf_ntb_bar[BAR_DMA];
	bar = &ntb->epf->bar[barno];
	if (!bar->size)
		return;

	pci_epc_clear_bar(ntb->epf->epc, ntb->epf->func_no,
			  ntb->epf->vfunc_no, bar);
	memset(bar, 0, sizeof(*bar));
}

static int epf_ntb_dma_set_bar_locked(struct epf_ntb *ntb, bool use_submap,
				      const dma_addr_t *mw_addr)
{
	struct epf_ntb_dma *dma = ntb->dma;
	struct pci_epf_bar *bar, old_bar;
	dma_addr_t old_mw_addr;
	int restore, ret;

	lockdep_assert_held(&dma->lock);

	bar = &ntb->epf->bar[ntb->epf_ntb_bar[BAR_DMA]];
	old_bar = *bar;
	old_mw_addr = dma->submap[0].phys_addr;
	if (use_submap) {
		if (mw_addr)
			dma->submap[0].phys_addr = *mw_addr;
		bar->submap = dma->submap;
		bar->num_submap = dma->num_submap;
	} else {
		bar->submap = NULL;
		bar->num_submap = 0;
		bar->phys_addr = mw_addr ? *mw_addr : 0;
	}

	ret = pci_epc_set_bar(ntb->epf->epc, ntb->epf->func_no,
			      ntb->epf->vfunc_no, bar);
	if (!ret)
		return 0;

	/* A failed dynamic update may have already removed the old mapping. */
	dma->submap[0].phys_addr = old_mw_addr;
	*bar = old_bar;
	restore = pci_epc_set_bar(ntb->epf->epc, ntb->epf->func_no,
				  ntb->epf->vfunc_no, bar);
	if (restore)
		dev_warn(&ntb->epf->dev,
			 "failed to restore DMA BAR mapping: %d\n", restore);

	return ret;
}

static int epf_ntb_dma_set_bar(struct epf_ntb *ntb)
{
	struct epf_ntb_dma *dma = ntb->dma;

	if (!dma)
		return -EOPNOTSUPP;

	guard(mutex)(&dma->lock);

	return epf_ntb_dma_set_bar_locked(ntb, true, NULL);
}

static int epf_ntb_dma_link_up(struct epf_ntb *ntb, u32 argument)
{
	struct epf_ntb_dma *dma = ntb->dma;
	struct pci_epf_bar *bar;
	bool fallback;
	int ret;

	if (!dma || !dma->ctrl.submap.offset)
		return 0;

	fallback = !(argument & EPF_NTB_LINK_UP_DMA_MW_SUPPORTED);

	guard(mutex)(&dma->lock);

	if (fallback == dma->mw_fallback)
		return 0;

	if (fallback) {
		dev_warn(&ntb->epf->dev,
			 "Host does not support MW/DMA BAR sharing, exposing the whole BAR as an MW\n");
		/* Replace installed DMA submaps until the MW is set up. */
		bar = &ntb->epf->bar[ntb->epf_ntb_bar[BAR_DMA]];
		if (bar->num_submap) {
			ret = epf_ntb_dma_set_bar_locked(ntb, false, NULL);
			if (ret)
				return ret;
		}
	}
	dma->mw_fallback = fallback;

	return 0;
}

/**
 * epf_ntb_configure_mw() - Configure the Outbound Address Space for VHOST
 *   to access the memory window of HOST
 * @ntb: NTB device that facilitates communication between HOST and VHOST
 * @mw: Index of the memory window (either 0, 1, 2 or 3)
 *
 *                          EP Outbound Window
 * +--------+              +-----------+
 * |        |              |           |
 * |        |              |           |
 * |        |              |           |
 * |        |              |           |
 * |        |              +-----------+
 * | Virtual|              | Memory Win|
 * | NTB    | -----------> |           |
 * | Driver |              |           |
 * |        |              +-----------+
 * |        |              |           |
 * |        |              |           |
 * +--------+              +-----------+
 *  VHOST                   PCI EP
 *
 * Returns: Zero for success, or an error code in case of failure
 */
static int epf_ntb_configure_mw(struct epf_ntb *ntb, u32 mw)
{
	phys_addr_t phys_addr;
	u8 func_no, vfunc_no;
	u64 addr, size;
	int ret = 0;

	phys_addr = ntb->vpci_mw_phy[mw];
	addr = ntb->reg->addr;
	size = ntb->reg->size;

	func_no = ntb->epf->func_no;
	vfunc_no = ntb->epf->vfunc_no;

	ret = pci_epc_map_addr(ntb->epf->epc, func_no, vfunc_no, phys_addr, addr, size);
	if (ret)
		dev_err(&ntb->epf->epc->dev,
			"Failed to map memory window %d address\n", mw);
	return ret;
}

/**
 * epf_ntb_teardown_mw() - Teardown the configured OB ATU
 * @ntb: NTB device that facilitates communication between HOST and VHOST
 * @mw: Index of the memory window (either 0, 1, 2 or 3)
 *
 * Teardown the configured OB ATU configured in epf_ntb_configure_mw() using
 * pci_epc_unmap_addr()
 */
static void epf_ntb_teardown_mw(struct epf_ntb *ntb, u32 mw)
{
	pci_epc_unmap_addr(ntb->epf->epc,
			   ntb->epf->func_no,
			   ntb->epf->vfunc_no,
			   ntb->vpci_mw_phy[mw]);
}

/**
 * epf_ntb_cmd_handler() - Handle commands provided by the NTB HOST
 * @work: work_struct for the epf_ntb_epc
 *
 * Workqueue function that gets invoked for the two epf_ntb_epc
 * periodically (once every 5ms) to see if it has received any commands
 * from NTB HOST. The HOST can send commands to configure doorbell or
 * configure memory window or to update link status.
 */
static void epf_ntb_cmd_handler(struct work_struct *work)
{
	const struct pci_epc_features *epc_features;
	struct epf_ntb_ctrl *ctrl;
	u32 command, argument;
	struct epf_ntb *ntb;
	struct device *dev;
	int ret;
	int i;

	ntb = container_of(work, struct epf_ntb, cmd_handler.work);

	for (i = EPF_IRQ_DB_START; i < ntb->db_count && !ntb->msi_doorbell;
	     i++) {
		if (ntb->epf_db[i]) {
			atomic64_or(1 << (i - EPF_IRQ_DB_START), &ntb->db);
			ntb_db_event(ntb->ntb, i - EPF_IRQ_DB_START);
			ntb->epf_db[i] = 0;
		}
	}

	ctrl = ntb->reg;
	command = ctrl->command;
	if (!command)
		goto reset_handler;
	argument = ctrl->argument;

	ctrl->command = 0;
	ctrl->argument = 0;

	ctrl = ntb->reg;
	dev = &ntb->epf->dev;

	switch (command) {
	case EPF_NTB_COMMAND_CONFIGURE_DOORBELL:
		epc_features = pci_epc_get_features(ntb->epf->epc,
						    ntb->epf->func_no,
						    ntb->epf->vfunc_no);
		if (((argument & EPF_NTB_MSIX_ENABLE) &&
		     !epc_features->msix_capable) ||
		    (!(argument & EPF_NTB_MSIX_ENABLE) &&
		     !epc_features->msi_capable)) {
			ctrl->command_status = EPF_NTB_COMMAND_STATUS_ERROR;
			break;
		}
		ntb->peer_msix = argument & EPF_NTB_MSIX_ENABLE;
		ctrl->command_status = EPF_NTB_COMMAND_STATUS_OK;
		break;
	case EPF_NTB_COMMAND_TEARDOWN_DOORBELL:
		ctrl->command_status = EPF_NTB_COMMAND_STATUS_OK;
		break;
	case EPF_NTB_COMMAND_CONFIGURE_MW:
		ret = epf_ntb_configure_mw(ntb, argument);
		if (ret < 0)
			ctrl->command_status = EPF_NTB_COMMAND_STATUS_ERROR;
		else
			ctrl->command_status = EPF_NTB_COMMAND_STATUS_OK;
		break;
	case EPF_NTB_COMMAND_TEARDOWN_MW:
		epf_ntb_teardown_mw(ntb, argument);
		ctrl->command_status = EPF_NTB_COMMAND_STATUS_OK;
		break;
	case EPF_NTB_COMMAND_SETUP_DMA_BAR:
		ret = epf_ntb_dma_set_bar(ntb);
		ctrl->command_status = ret ? EPF_NTB_COMMAND_STATUS_ERROR :
					     EPF_NTB_COMMAND_STATUS_OK;
		break;
	case EPF_NTB_COMMAND_LINK_UP:
		ret = epf_ntb_dma_link_up(ntb, argument);
		if (!ret)
			ret = epf_ntb_set_link_enabled(ntb, true);
		if (ret < 0)
			ctrl->command_status = EPF_NTB_COMMAND_STATUS_ERROR;
		else
			ctrl->command_status = EPF_NTB_COMMAND_STATUS_OK;
		goto reset_handler;
	case EPF_NTB_COMMAND_LINK_DOWN:
		ret = epf_ntb_set_link_enabled(ntb, false);
		if (ret < 0)
			ctrl->command_status = EPF_NTB_COMMAND_STATUS_ERROR;
		else
			ctrl->command_status = EPF_NTB_COMMAND_STATUS_OK;
		break;
	default:
		dev_err(dev, "UNKNOWN command: %d\n", command);
		break;
	}

reset_handler:
	queue_delayed_work(kpcintb_workqueue, &ntb->cmd_handler,
			   ntb->msi_doorbell ? msecs_to_jiffies(500) : msecs_to_jiffies(5));
}

static irqreturn_t epf_ntb_doorbell_handler(int irq, void *data)
{
	struct epf_ntb *ntb = data;
	struct ntb_dev *ndev;
	int i;

	/* Pair with smp_store_release() in pci_vntb_probe() */
	ndev = smp_load_acquire(&ntb->ntb);
	if (!ndev)
		return IRQ_HANDLED;

	for (i = EPF_IRQ_DB_START; i < ntb->db_count; i++)
		if (irq == ntb->epf->db_msg[i].virq) {
			atomic64_or(1 << (i - EPF_IRQ_DB_START), &ntb->db);
			ntb_db_event(ndev, i - EPF_IRQ_DB_START);
		}

	return IRQ_HANDLED;
}

/**
 * epf_ntb_config_sspad_bar_clear() - Clear Config + Self scratchpad BAR
 * @ntb: EPC associated with one of the HOST which holds peer's outbound
 *	 address.
 *
 * Clear BAR0 of EP CONTROLLER 1 which contains the HOST1's config and
 * self scratchpad region (removes inbound ATU configuration). While BAR0 is
 * the default self scratchpad BAR, an NTB could have other BARs for self
 * scratchpad (because of reserved BARs). This function can get the exact BAR
 * used for self scratchpad from epf_ntb_bar[BAR_CONFIG].
 *
 * Please note the self scratchpad region and config region is combined to
 * a single region and mapped using the same BAR. Also note VHOST's peer
 * scratchpad is HOST's self scratchpad.
 *
 * Returns: void
 */
static void epf_ntb_config_sspad_bar_clear(struct epf_ntb *ntb)
{
	struct pci_epf_bar *epf_bar;
	enum pci_barno barno;

	barno = ntb->epf_ntb_bar[BAR_CONFIG];
	epf_bar = &ntb->epf->bar[barno];

	pci_epc_clear_bar(ntb->epf->epc, ntb->epf->func_no, ntb->epf->vfunc_no, epf_bar);
}

/**
 * epf_ntb_config_sspad_bar_set() - Set Config + Self scratchpad BAR
 * @ntb: NTB device that facilitates communication between HOST and VHOST
 *
 * Map BAR0 of EP CONTROLLER which contains the VHOST's config and
 * self scratchpad region.
 *
 * Please note the self scratchpad region and config region is combined to
 * a single region and mapped using the same BAR.
 *
 * Returns: Zero for success, or an error code in case of failure
 */
static int epf_ntb_config_sspad_bar_set(struct epf_ntb *ntb)
{
	struct pci_epf_bar *epf_bar;
	enum pci_barno barno;
	u8 func_no, vfunc_no;
	struct device *dev;
	int ret;

	dev = &ntb->epf->dev;
	func_no = ntb->epf->func_no;
	vfunc_no = ntb->epf->vfunc_no;
	barno = ntb->epf_ntb_bar[BAR_CONFIG];
	epf_bar = &ntb->epf->bar[barno];

	ret = pci_epc_set_bar(ntb->epf->epc, func_no, vfunc_no, epf_bar);
	if (ret) {
		dev_err(dev, "inft: Config/Status/SPAD BAR set failed\n");
		return ret;
	}
	return 0;
}

/**
 * epf_ntb_config_spad_bar_free() - Free the physical memory associated with
 *   config + scratchpad region
 * @ntb: NTB device that facilitates communication between HOST and VHOST
 */
static void epf_ntb_config_spad_bar_free(struct epf_ntb *ntb)
{
	enum pci_barno barno;

	barno = ntb->epf_ntb_bar[BAR_CONFIG];
	pci_epf_free_space(ntb->epf, ntb->reg, barno, 0);
}

/**
 * epf_ntb_config_spad_bar_alloc() - Allocate memory for config + scratchpad
 *   region
 * @ntb: NTB device that facilitates communication between HOST and VHOST
 *
 * +--------------------------------------------------+ Base
 * |                                                  |
 * |                                                  |
 * |                                                  |
 * |          Common Control Register                 |
 * |                                                  |
 * |                                                  |
 * |                                                  |
 * +-----------------------+--------------------------+ Base+spad_offset
 * |                       |                          |
 * |    Peer Spad Space    |    Spad Space            |
 * |                       |                          |
 * |                       |                          |
 * +-----------------------+--------------------------+ Base+spad_offset
 * |                       |                          |     +spad_count * 4
 * |                       |                          |
 * |     Spad Space        |   Peer Spad Space        |
 * |                       |                          |
 * +-----------------------+--------------------------+
 *       Virtual PCI             PCIe Endpoint
 *       NTB Driver               NTB Driver
 *
 * Allocate the Local Memory mentioned in the above diagram. CONFIG REGION
 * contains struct epf_ntb_ctrl, the DMA extension if enabled, and the MSI-X
 * Table and PBA if supported, in that order. The size of SCRATCHPAD REGION
 * is obtained from "spad-count" configfs entry.
 *
 * Returns: Zero for success, or an error code in case of failure
 */
static int epf_ntb_config_spad_bar_alloc(struct epf_ntb *ntb)
{
	enum pci_barno barno;
	struct epf_ntb_dma_ctrl *dma_ctrl;
	struct epf_ntb_ctrl *ctrl;
	u32 spad_size, ctrl_size;
	struct pci_epf *epf = ntb->epf;
	struct device *dev = &epf->dev;
	u32 spad_count;
	void *base;
	int i;
	const struct pci_epc_features *epc_features = pci_epc_get_features(epf->epc,
								epf->func_no,
								epf->vfunc_no);
	barno = ntb->epf_ntb_bar[BAR_CONFIG];
	spad_count = ntb->spad_count;

	ctrl_size = sizeof(struct epf_ntb_ctrl);
	if (ntb->dma)
		ctrl_size += sizeof(struct epf_ntb_dma_ctrl);
	ctrl_size = ALIGN(ctrl_size, sizeof(u32));
	if (epc_features->msix_capable) {
		ntb->msix_table_offset = ALIGN(ctrl_size, 8);
		ctrl_size = ntb->msix_table_offset +
			    ntb->db_count * PCI_MSIX_ENTRY_SIZE +
			    BITS_TO_U64(ntb->db_count) * sizeof(u64);
	}
	spad_size = 2 * spad_count * sizeof(u32);

	base = pci_epf_alloc_space(epf, ctrl_size + spad_size,
				   barno, epc_features, 0);
	if (!base) {
		dev_err(dev, "Config/Status/SPAD alloc region fail\n");
		return -ENOMEM;
	}

	ntb->reg = base;

	ctrl = ntb->reg;
	ctrl->spad_offset = ctrl_size;

	ctrl->spad_count = spad_count;
	ctrl->num_mws = ntb->num_mws;
	ntb->spad_size = spad_size;

	ctrl->db_entry_size = sizeof(u32);

	for (i = 0; i < ntb->db_count; i++) {
		ntb->reg->db_data[i] = 1 + i;
		ntb->reg->db_offset[i] = 0;
	}

	if (ntb->dma) {
		dma_ctrl = base + EPF_NTB_DMA_CTRL_OFFSET;
		*dma_ctrl = ntb->dma->ctrl;
	}

	return 0;
}

/**
 * epf_ntb_configure_interrupt() - Configure MSI/MSI-X capability
 * @ntb: NTB device that facilitates communication between HOST and VHOST
 *
 * Configure MSI/MSI-X capability for each interface with number of
 * interrupts equal to "db_count" configfs entry.
 *
 * Returns: Zero for success, or an error code in case of failure
 */
static int epf_ntb_configure_interrupt(struct epf_ntb *ntb)
{
	const struct pci_epc_features *epc_features;
	struct pci_epf *epf = ntb->epf;
	struct device *dev;
	int ret;

	dev = &epf->dev;

	epc_features = pci_epc_get_features(epf->epc, epf->func_no,
					    epf->vfunc_no);

	if (!(epc_features->msix_capable || epc_features->msi_capable)) {
		dev_err(dev, "MSI or MSI-X is required for doorbell\n");
		return -EINVAL;
	}

	if (ntb->db_count < MIN_DB_COUNT ||
	    ntb->db_count > EPF_NTB_MAX_DB_COUNT) {
		dev_err(dev, "DB count %d out of range (%d - %d)\n",
			ntb->db_count, MIN_DB_COUNT, EPF_NTB_MAX_DB_COUNT);
		return -EINVAL;
	}

	if (epc_features->msi_capable) {
		ret = pci_epc_set_msi(epf->epc, epf->func_no, epf->vfunc_no, 16);
		if (ret) {
			dev_err(dev, "MSI configuration failed\n");
			return ret;
		}
	}

	if (epc_features->msix_capable) {
		ret = pci_epc_set_msix(epf->epc, epf->func_no, epf->vfunc_no,
				       ntb->db_count,
				       ntb->epf_ntb_bar[BAR_CONFIG],
				       ntb->msix_table_offset);
		if (ret) {
			dev_err(dev, "MSI-X configuration failed\n");
			return ret;
		}
	}

	return 0;
}

static bool epf_ntb_db_irq_is_duplicated(const struct pci_epf *epf, unsigned int idx)
{
	unsigned int i;

	for (i = 0; i < idx; i++)
		if (epf->db_msg[i].virq == epf->db_msg[idx].virq)
			return true;

	return false;
}

static int epf_ntb_db_bar_init_msi_doorbell(struct epf_ntb *ntb,
					    struct pci_epf_bar *db_bar,
					    const struct pci_epc_features *epc_features,
					    enum pci_barno barno)
{
	struct pci_epf *epf = ntb->epf;
	dma_addr_t low, high;
	struct msi_msg *msg;
	size_t sz;
	int ret;
	int i, req;

	ret = pci_epf_alloc_doorbell(epf,  ntb->db_count);
	if (ret)
		return ret;

	/*
	 * The doorbell target may already be exposed by a platform-owned fixed
	 * BAR. In that case, we must reuse it and the requested db_bar must
	 * match.
	 */
	if (epf->db_msg[0].bar != NO_BAR && epf->db_msg[0].bar != barno) {
		ret = -EINVAL;
		goto err_free_doorbell;
	}

	for (req = 0; req < ntb->db_count; req++) {
		/* Avoid requesting duplicate handlers */
		if (epf_ntb_db_irq_is_duplicated(epf, req))
			continue;

		ret = request_irq(epf->db_msg[req].virq, epf_ntb_doorbell_handler,
				  epf->db_msg[req].irq_flags, "pci_epf_vntb_db",
				  ntb);

		if (ret) {
			dev_err(&epf->dev,
				"Failed to request doorbell IRQ: %d\n",
				epf->db_msg[req].virq);
			goto err_free_irq;
		}
	}

	if (epf->db_msg[0].bar != NO_BAR) {
		for (i = 0; i < ntb->db_count; i++) {
			msg = &epf->db_msg[i].msg;

			if (epf->db_msg[i].bar != barno) {
				ret = -EINVAL;
				goto err_free_irq;
			}

			ntb->reg->db_data[i] = msg->data;
			ntb->reg->db_offset[i] = epf->db_msg[i].offset;
		}
		goto out;
	}

	/* Program inbound mapping for the doorbell */
	msg = &epf->db_msg[0].msg;

	high = 0;
	low = (u64)msg->address_hi << 32 | msg->address_lo;

	for (i = 0; i < ntb->db_count; i++) {
		struct msi_msg *msg = &epf->db_msg[i].msg;
		dma_addr_t addr = (u64)msg->address_hi << 32 | msg->address_lo;

		low = min(low, addr);
		high = max(high, addr);
	}

	sz = high - low + sizeof(u32);

	ret = pci_epf_assign_bar_space(epf, sz, barno, epc_features, 0, low);
	if (ret) {
		dev_err(&epf->dev, "Failed to assign Doorbell BAR space\n");
		goto err_free_irq;
	}

	ret = pci_epc_set_bar(ntb->epf->epc, ntb->epf->func_no,
			      ntb->epf->vfunc_no, db_bar);
	if (ret) {
		dev_err(&epf->dev, "Failed to set Doorbell BAR\n");
		goto err_free_irq;
	}

	for (i = 0; i < ntb->db_count; i++) {
		struct msi_msg *msg = &epf->db_msg[i].msg;
		dma_addr_t addr;
		size_t offset;

		ret = pci_epf_align_inbound_addr(epf, db_bar->barno,
				((u64)msg->address_hi << 32) | msg->address_lo,
				&addr, &offset);

		if (ret) {
			ntb->msi_doorbell = false;
			goto err_free_irq;
		}

		ntb->reg->db_data[i] = msg->data;
		ntb->reg->db_offset[i] = offset;
	}

out:
	ntb->reg->db_entry_size = 0;

	ntb->msi_doorbell = true;

	return 0;

err_free_irq:
	for (req--; req >= 0; req--) {
		if (epf_ntb_db_irq_is_duplicated(epf, req))
			continue;
		free_irq(epf->db_msg[req].virq, ntb);
	}

err_free_doorbell:
	pci_epf_free_doorbell(ntb->epf);
	return ret;
}

/**
 * epf_ntb_db_bar_init() - Configure Doorbell window BARs
 * @ntb: NTB device that facilitates communication between HOST and VHOST
 *
 * Returns: Zero for success, or an error code in case of failure
 */
static int epf_ntb_db_bar_init(struct epf_ntb *ntb)
{
	const struct pci_epc_features *epc_features;
	struct device *dev = &ntb->epf->dev;
	int ret;
	struct pci_epf_bar *epf_bar;
	void *mw_addr;
	enum pci_barno barno;
	size_t size = sizeof(u32) * ntb->db_count;

	epc_features = pci_epc_get_features(ntb->epf->epc,
					    ntb->epf->func_no,
					    ntb->epf->vfunc_no);
	barno = ntb->epf_ntb_bar[BAR_DB];
	epf_bar = &ntb->epf->bar[barno];

	ret = epf_ntb_db_bar_init_msi_doorbell(ntb, epf_bar, epc_features, barno);
	if (ret) {
		/* fall back to polling mode */
		mw_addr = pci_epf_alloc_space(ntb->epf, size, barno, epc_features, 0);
		if (!mw_addr) {
			dev_err(dev, "Failed to allocate OB address\n");
			return -ENOMEM;
		}

		ntb->epf_db = mw_addr;

		ret = pci_epc_set_bar(ntb->epf->epc, ntb->epf->func_no,
				      ntb->epf->vfunc_no, epf_bar);
		if (ret) {
			dev_err(dev, "Doorbell BAR set failed\n");
			goto err_alloc_peer_mem;
		}
	}
	return ret;

err_alloc_peer_mem:
	pci_epf_free_space(ntb->epf, mw_addr, barno, 0);
	return -1;
}

static void epf_ntb_mw_bar_clear(struct epf_ntb *ntb, int num_mws);

/**
 * epf_ntb_db_bar_clear() - Clear doorbell BAR and free memory
 *   allocated in peer's outbound address space
 * @ntb: NTB device that facilitates communication between HOST and VHOST
 */
static void epf_ntb_db_bar_clear(struct epf_ntb *ntb)
{
	enum pci_barno barno;

	if (ntb->msi_doorbell) {
		int i;

		for (i = 0; i < ntb->db_count; i++) {
			if (epf_ntb_db_irq_is_duplicated(ntb->epf, i))
				continue;
			free_irq(ntb->epf->db_msg[i].virq, ntb);
		}
	}

	if (ntb->epf->db_msg)
		pci_epf_free_doorbell(ntb->epf);

	barno = ntb->epf_ntb_bar[BAR_DB];
	pci_epf_free_space(ntb->epf, ntb->epf_db, barno, 0);
	pci_epc_clear_bar(ntb->epf->epc,
			  ntb->epf->func_no,
			  ntb->epf->vfunc_no,
			  &ntb->epf->bar[barno]);
}

/**
 * epf_ntb_mw_bar_init() - Configure Memory window BARs
 * @ntb: NTB device that facilitates communication between HOST and VHOST
 *
 * Returns: Zero for success, or an error code in case of failure
 */
static int epf_ntb_mw_bar_init(struct epf_ntb *ntb)
{
	bool shared;
	int ret = 0;
	int i;
	u64 size;
	enum pci_barno barno;
	struct device *dev = &ntb->epf->dev;

	for (i = 0; i < ntb->num_mws; i++) {
		size = ntb->mws_size[i];
		barno = ntb->epf_ntb_bar[BAR_MW1 + i];
		shared = epf_ntb_dma_shares_bar(ntb, barno);

		if (!shared) {
			ntb->epf->bar[barno].barno = barno;
			ntb->epf->bar[barno].size = size;
			ntb->epf->bar[barno].addr = NULL;
			ntb->epf->bar[barno].phys_addr = 0;
			ntb->epf->bar[barno].flags |= upper_32_bits(size) ?
					PCI_BASE_ADDRESS_MEM_TYPE_64 :
					PCI_BASE_ADDRESS_MEM_TYPE_32;

			ret = pci_epc_set_bar(ntb->epf->epc,
					      ntb->epf->func_no,
					      ntb->epf->vfunc_no,
					      &ntb->epf->bar[barno]);
			if (ret) {
				dev_err(dev, "MW set failed\n");
				goto err_alloc_mem;
			}
		}

		/* Allocate EPC outbound memory windows to vpci vntb device */
		ntb->vpci_mw_addr[i] = pci_epc_mem_alloc_addr(ntb->epf->epc,
							      &ntb->vpci_mw_phy[i],
							      size);
		if (!ntb->vpci_mw_addr[i]) {
			ret = -ENOMEM;
			dev_err(dev, "Failed to allocate source address\n");
			goto err_set_bar;
		}
	}

	return ret;

err_set_bar:
	if (!shared)
		pci_epc_clear_bar(ntb->epf->epc,
				  ntb->epf->func_no,
				  ntb->epf->vfunc_no,
				  &ntb->epf->bar[barno]);
err_alloc_mem:
	epf_ntb_mw_bar_clear(ntb, i);
	return ret;
}

/**
 * epf_ntb_mw_bar_clear() - Clear Memory window BARs
 * @ntb: NTB device that facilitates communication between HOST and VHOST
 * @num_mws: the number of Memory window BARs that to be cleared
 */
static void epf_ntb_mw_bar_clear(struct epf_ntb *ntb, int num_mws)
{
	enum pci_barno barno;
	int i;

	for (i = 0; i < num_mws; i++) {
		barno = ntb->epf_ntb_bar[BAR_MW1 + i];
		if (!epf_ntb_dma_shares_bar(ntb, barno))
			pci_epc_clear_bar(ntb->epf->epc,
					  ntb->epf->func_no,
					  ntb->epf->vfunc_no,
					  &ntb->epf->bar[barno]);

		pci_epc_mem_free_addr(ntb->epf->epc,
				      ntb->vpci_mw_phy[i],
				      ntb->vpci_mw_addr[i],
				      ntb->mws_size[i]);
	}
}

/**
 * epf_ntb_find_bar() - Assign BAR number when no configuration is provided
 * @ntb: NTB device that facilitates communication between HOST and VHOST
 * @epc_features: The features provided by the EPC specific to this EPF
 * @bar: NTB BAR index
 * @barno: Bar start index
 *
 * When the BAR configuration was not provided through the userspace
 * configuration, automatically assign BAR as it has been historically
 * done by this endpoint function.
 *
 * Returns: the BAR number found, if any. -1 otherwise
 */
static int epf_ntb_find_bar(struct epf_ntb *ntb,
			    const struct pci_epc_features *epc_features,
			    enum epf_ntb_bar bar,
			    enum pci_barno barno)
{
	while (ntb->epf_ntb_bar[bar] < 0) {
		barno = pci_epc_get_next_free_bar(epc_features, barno);
		if (barno < 0)
			break; /* No more BAR available */

		/*
		 * Verify if the BAR found is not already assigned
		 * through the provided configuration
		 */
		if (ntb->epf_ntb_bar[BAR_DMA] != barno &&
		    !epf_ntb_is_bar_used(ntb, barno))
			ntb->epf_ntb_bar[bar] = barno;

		barno += 1;
	}

	return barno;
}

/**
 * epf_ntb_init_epc_bar() - Identify BARs to be used for each of the NTB
 * constructs (scratchpad region, doorbell, memorywindow)
 * @ntb: NTB device that facilitates communication between HOST and VHOST
 *
 * Returns: Zero for success, or an error code in case of failure
 */
static int epf_ntb_init_epc_bar(struct epf_ntb *ntb)
{
	const struct pci_epc_features *epc_features;
	enum pci_barno barno;
	enum epf_ntb_bar bar;
	struct device *dev;
	u32 num_mws;
	int i;

	barno = BAR_0;
	num_mws = ntb->num_mws;
	dev = &ntb->epf->dev;
	epc_features = pci_epc_get_features(ntb->epf->epc, ntb->epf->func_no, ntb->epf->vfunc_no);

	/* These are required BARs which are mandatory for NTB functionality */
	for (bar = BAR_CONFIG; bar <= BAR_MW1; bar++) {
		barno = epf_ntb_find_bar(ntb, epc_features, bar, barno);
		if (barno < 0) {
			dev_err(dev, "Fail to get NTB function BAR\n");
			return -ENOENT;
		}
	}

	/* These are optional BARs which don't impact NTB functionality */
	for (bar = BAR_MW1, i = 1; i < num_mws; bar++, i++) {
		barno = epf_ntb_find_bar(ntb, epc_features, bar, barno);
		if (barno < 0) {
			ntb->num_mws = i;
			dev_dbg(dev, "BAR not available for > MW%d\n", i + 1);
		}
	}

	return 0;
}

/**
 * epf_ntb_epc_init() - Initialize NTB interface
 * @ntb: NTB device that facilitates communication between HOST and VHOST
 *
 * Wrapper to initialize a particular EPC interface and start the workqueue
 * to check for commands from HOST. This function will write to the
 * EP controller HW for configuring it.
 *
 * Returns: Zero for success, or an error code in case of failure
 */
static int epf_ntb_epc_init(struct epf_ntb *ntb)
{
	u8 func_no, vfunc_no;
	struct pci_epc *epc;
	struct pci_epf *epf;
	struct device *dev;
	int ret;

	epf = ntb->epf;
	dev = &epf->dev;
	epc = epf->epc;
	func_no = ntb->epf->func_no;
	vfunc_no = ntb->epf->vfunc_no;

	ret = epf_ntb_config_sspad_bar_set(ntb);
	if (ret) {
		dev_err(dev, "Config/self SPAD BAR init failed");
		return ret;
	}

	ret = epf_ntb_configure_interrupt(ntb);
	if (ret) {
		dev_err(dev, "Interrupt configuration failed\n");
		goto err_config_interrupt;
	}

	ret = epf_ntb_db_bar_init(ntb);
	if (ret) {
		dev_err(dev, "DB BAR init failed\n");
		goto err_db_bar_init;
	}

	ret = epf_ntb_mw_bar_init(ntb);
	if (ret) {
		dev_err(dev, "MW BAR init failed\n");
		goto err_mw_bar_init;
	}

	if (ntb->dma) {
		ret = epf_ntb_dma_bar_init(ntb);
		if (ret) {
			dev_err(dev, "DMA BAR init failed\n");
			goto err_dma_bar_init;
		}
	}

	if (vfunc_no <= 1) {
		ret = pci_epc_write_header(epc, func_no, vfunc_no, epf->header);
		if (ret) {
			dev_err(dev, "Configuration header write failed\n");
			goto err_dma_bar_init;
		}
	}

	INIT_DELAYED_WORK(&ntb->cmd_handler, epf_ntb_cmd_handler);

	atomic64_set(&ntb->peer_db_pending, 0);
	enable_work(&ntb->peer_db_work);

	return 0;

err_dma_bar_init:
	epf_ntb_dma_bar_clear(ntb);
	epf_ntb_mw_bar_clear(ntb, ntb->num_mws);
err_mw_bar_init:
	epf_ntb_db_bar_clear(ntb);
err_db_bar_init:
err_config_interrupt:
	epf_ntb_config_sspad_bar_clear(ntb);

	return ret;
}


/**
 * epf_ntb_epc_cleanup() - Cleanup all NTB interfaces
 * @ntb: NTB device that facilitates communication between HOST and VHOST
 *
 * Wrapper to cleanup all NTB interfaces.
 */
static void epf_ntb_epc_cleanup(struct epf_ntb *ntb)
{
	disable_delayed_work_sync(&ntb->cmd_handler);
	disable_work_sync(&ntb->peer_db_work);
	atomic64_set(&ntb->peer_db_pending, 0);
	epf_ntb_dma_bar_clear(ntb);
	epf_ntb_mw_bar_clear(ntb, ntb->num_mws);
	epf_ntb_db_bar_clear(ntb);
	epf_ntb_config_sspad_bar_clear(ntb);
}

static bool epf_ntb_epc_attached(struct epf_ntb *ntb)
{
	return ntb->epf->epc || ntb->epf->sec_epc;
}

#define EPF_NTB_R(_name)						\
static ssize_t epf_ntb_##_name##_show(struct config_item *item,		\
				      char *page)			\
{									\
	struct config_group *group = to_config_group(item);		\
	struct epf_ntb *ntb = to_epf_ntb(group);			\
									\
	return sprintf(page, "%d\n", ntb->_name);			\
}

#define EPF_NTB_W(_name)						\
static ssize_t epf_ntb_##_name##_store(struct config_item *item,	\
				       const char *page, size_t len)	\
{									\
	struct config_group *group = to_config_group(item);		\
	struct epf_ntb *ntb = to_epf_ntb(group);			\
	u32 val;							\
	int ret;							\
									\
	if (epf_ntb_epc_attached(ntb))					\
		return -EOPNOTSUPP;					\
									\
	ret = kstrtou32(page, 0, &val);					\
	if (ret)							\
		return ret;						\
									\
	ntb->_name = val;						\
									\
	return len;							\
}

#define EPF_NTB_MW_R(_name)						\
static ssize_t epf_ntb_##_name##_show(struct config_item *item,		\
				      char *page)			\
{									\
	struct config_group *group = to_config_group(item);		\
	struct epf_ntb *ntb = to_epf_ntb(group);			\
	struct device *dev = &ntb->epf->dev;				\
	int win_no, idx;						\
									\
	if (sscanf(#_name, "mw%d", &win_no) != 1)			\
		return -EINVAL;						\
									\
	idx = win_no - 1;						\
	if (idx < 0 || idx >= ntb->num_mws) {				\
		dev_err(dev, "MW%d out of range (num_mws=%d)\n",	\
			win_no, ntb->num_mws);				\
		return -ERANGE;						\
	}								\
	idx = array_index_nospec(idx, ntb->num_mws);			\
	return sprintf(page, "%llu\n", ntb->mws_size[idx]);		\
}

#define EPF_NTB_MW_W(_name)						\
static ssize_t epf_ntb_##_name##_store(struct config_item *item,	\
				       const char *page, size_t len)	\
{									\
	struct config_group *group = to_config_group(item);		\
	struct epf_ntb *ntb = to_epf_ntb(group);			\
	struct device *dev = &ntb->epf->dev;				\
	int win_no, idx;						\
	u64 val;							\
	int ret;							\
									\
	if (epf_ntb_epc_attached(ntb))					\
		return -EOPNOTSUPP;					\
									\
	ret = kstrtou64(page, 0, &val);					\
	if (ret)							\
		return ret;						\
									\
	if (sscanf(#_name, "mw%d", &win_no) != 1)			\
		return -EINVAL;						\
									\
	idx = win_no - 1;						\
	if (idx < 0 || idx >= ntb->num_mws) {				\
		dev_err(dev, "MW%d out of range (num_mws=%d)\n",	\
			win_no, ntb->num_mws);				\
		return -ERANGE;						\
	}								\
	idx = array_index_nospec(idx, ntb->num_mws);			\
	ntb->mws_size[idx] = val;					\
									\
	return len;							\
}

#define EPF_NTB_BAR_R(_name, _id)					\
	static ssize_t epf_ntb_##_name##_show(struct config_item *item,	\
					      char *page)		\
	{								\
		struct config_group *group = to_config_group(item);	\
		struct epf_ntb *ntb = to_epf_ntb(group);		\
									\
		return sprintf(page, "%d\n", ntb->epf_ntb_bar[_id]);	\
	}

#define EPF_NTB_BAR_W(_name, _id)					\
	static ssize_t epf_ntb_##_name##_store(struct config_item *item, \
					       const char *page, size_t len) \
	{								\
		struct config_group *group = to_config_group(item);	\
		struct epf_ntb *ntb = to_epf_ntb(group);		\
		int val;						\
		int ret;						\
									\
		if (epf_ntb_epc_attached(ntb))				\
			return -EOPNOTSUPP;				\
									\
		ret = kstrtoint(page, 0, &val);				\
		if (ret)						\
			return ret;					\
									\
		if (val < NO_BAR || val > BAR_5)			\
			return -EINVAL;					\
									\
		ntb->epf_ntb_bar[_id] = val;				\
									\
		return len;						\
	}

static ssize_t epf_ntb_num_mws_store(struct config_item *item,
				     const char *page, size_t len)
{
	struct config_group *group = to_config_group(item);
	struct epf_ntb *ntb = to_epf_ntb(group);
	u32 val;
	int ret;

	if (epf_ntb_epc_attached(ntb))
		return -EOPNOTSUPP;

	ret = kstrtou32(page, 0, &val);
	if (ret)
		return ret;

	if (val > MAX_MW)
		return -EINVAL;

	ntb->num_mws = val;

	return len;
}

static ssize_t epf_ntb_db_count_store(struct config_item *item,
				      const char *page, size_t len)
{
	struct config_group *group = to_config_group(item);
	struct epf_ntb *ntb = to_epf_ntb(group);
	u32 val;
	int ret;

	if (epf_ntb_epc_attached(ntb))
		return -EOPNOTSUPP;

	ret = kstrtou32(page, 0, &val);
	if (ret)
		return ret;

	if (val < MIN_DB_COUNT || val > EPF_NTB_MAX_DB_COUNT)
		return -EINVAL;

	WRITE_ONCE(ntb->db_count, val);

	return len;
}

EPF_NTB_R(spad_count)
EPF_NTB_W(spad_count)
EPF_NTB_R(db_count)
EPF_NTB_R(num_mws)
EPF_NTB_R(vbus_number)
EPF_NTB_W(vbus_number)
EPF_NTB_R(vntb_pid)
EPF_NTB_W(vntb_pid)
EPF_NTB_R(vntb_vid)
EPF_NTB_W(vntb_vid)
EPF_NTB_MW_R(mw1)
EPF_NTB_MW_W(mw1)
EPF_NTB_MW_R(mw2)
EPF_NTB_MW_W(mw2)
EPF_NTB_MW_R(mw3)
EPF_NTB_MW_W(mw3)
EPF_NTB_MW_R(mw4)
EPF_NTB_MW_W(mw4)
EPF_NTB_BAR_R(ctrl_bar, BAR_CONFIG)
EPF_NTB_BAR_W(ctrl_bar, BAR_CONFIG)
EPF_NTB_BAR_R(db_bar, BAR_DB)
EPF_NTB_BAR_W(db_bar, BAR_DB)
EPF_NTB_BAR_R(mw1_bar, BAR_MW1)
EPF_NTB_BAR_W(mw1_bar, BAR_MW1)
EPF_NTB_BAR_R(mw2_bar, BAR_MW2)
EPF_NTB_BAR_W(mw2_bar, BAR_MW2)
EPF_NTB_BAR_R(mw3_bar, BAR_MW3)
EPF_NTB_BAR_W(mw3_bar, BAR_MW3)
EPF_NTB_BAR_R(mw4_bar, BAR_MW4)
EPF_NTB_BAR_W(mw4_bar, BAR_MW4)
EPF_NTB_BAR_R(dma_bar, BAR_DMA)
EPF_NTB_BAR_W(dma_bar, BAR_DMA)

CONFIGFS_ATTR(epf_ntb_, spad_count);
CONFIGFS_ATTR(epf_ntb_, db_count);
CONFIGFS_ATTR(epf_ntb_, num_mws);
CONFIGFS_ATTR(epf_ntb_, dma_bar);
CONFIGFS_ATTR(epf_ntb_, mw1);
CONFIGFS_ATTR(epf_ntb_, mw2);
CONFIGFS_ATTR(epf_ntb_, mw3);
CONFIGFS_ATTR(epf_ntb_, mw4);
CONFIGFS_ATTR(epf_ntb_, vbus_number);
CONFIGFS_ATTR(epf_ntb_, vntb_pid);
CONFIGFS_ATTR(epf_ntb_, vntb_vid);
CONFIGFS_ATTR(epf_ntb_, ctrl_bar);
CONFIGFS_ATTR(epf_ntb_, db_bar);
CONFIGFS_ATTR(epf_ntb_, mw1_bar);
CONFIGFS_ATTR(epf_ntb_, mw2_bar);
CONFIGFS_ATTR(epf_ntb_, mw3_bar);
CONFIGFS_ATTR(epf_ntb_, mw4_bar);

static struct configfs_attribute *epf_ntb_attrs[] = {
	&epf_ntb_attr_spad_count,
	&epf_ntb_attr_db_count,
	&epf_ntb_attr_num_mws,
	&epf_ntb_attr_dma_bar,
	&epf_ntb_attr_mw1,
	&epf_ntb_attr_mw2,
	&epf_ntb_attr_mw3,
	&epf_ntb_attr_mw4,
	&epf_ntb_attr_vbus_number,
	&epf_ntb_attr_vntb_pid,
	&epf_ntb_attr_vntb_vid,
	&epf_ntb_attr_ctrl_bar,
	&epf_ntb_attr_db_bar,
	&epf_ntb_attr_mw1_bar,
	&epf_ntb_attr_mw2_bar,
	&epf_ntb_attr_mw3_bar,
	&epf_ntb_attr_mw4_bar,
	NULL,
};

static const struct config_item_type ntb_group_type = {
	.ct_attrs	= epf_ntb_attrs,
	.ct_owner	= THIS_MODULE,
};

/**
 * epf_ntb_add_cfs() - Add configfs directory specific to NTB
 * @epf: NTB endpoint function device
 * @group: A pointer to the config_group structure referencing a group of
 *	   config_items of a specific type that belong to a specific sub-system.
 *
 * Add configfs directory specific to NTB. This directory will hold
 * NTB specific properties like db_count, spad_count, num_mws etc.,
 *
 * Returns: Pointer to config_group
 */
static struct config_group *epf_ntb_add_cfs(struct pci_epf *epf,
					    struct config_group *group)
{
	struct epf_ntb *ntb = epf_get_drvdata(epf);
	struct config_group *ntb_group = &ntb->group;
	struct device *dev = &epf->dev;

	config_group_init_type_name(ntb_group, dev_name(dev), &ntb_group_type);

	return ntb_group;
}

/*==== virtual PCI bus driver, which only load virtual NTB PCI driver ====*/

static u32 pci_space[] = {
	0xffffffff,	/* Device ID, Vendor ID */
	0,		/* Status, Command */
	0xffffffff,	/* Base Class, Subclass, Prog Intf, Revision ID */
	0x40,		/* BIST, Header Type, Latency Timer, Cache Line Size */
	0,		/* BAR 0 */
	0,		/* BAR 1 */
	0,		/* BAR 2 */
	0,		/* BAR 3 */
	0,		/* BAR 4 */
	0,		/* BAR 5 */
	0,		/* Cardbus CIS Pointer */
	0,		/* Subsystem ID, Subsystem Vendor ID */
	0,		/* ROM Base Address */
	0,		/* Reserved, Capabilities Pointer */
	0,		/* Reserved */
	0,		/* Max_Lat, Min_Gnt, Interrupt Pin, Interrupt Line */
};

static int pci_read(struct pci_bus *bus, unsigned int devfn, int where, int size, u32 *val)
{
	if (devfn == 0) {
		memcpy(val, ((u8 *)pci_space) + where, size);
		return PCIBIOS_SUCCESSFUL;
	}
	return PCIBIOS_DEVICE_NOT_FOUND;
}

static int pci_write(struct pci_bus *bus, unsigned int devfn, int where, int size, u32 val)
{
	return 0;
}

static struct pci_ops vpci_ops = {
	.read = pci_read,
	.write = pci_write,
};

static int vpci_scan_bus(void *sysdata)
{
	struct pci_bus *vpci_bus;
	struct epf_ntb *ndev = sysdata;

	pci_lock_rescan_remove();

	vpci_bus = pci_scan_bus(ndev->vbus_number, &vpci_ops, sysdata);
	if (!vpci_bus) {
		pr_err("create pci bus failed\n");
		pci_unlock_rescan_remove();
		return -EINVAL;
	}
	ndev->vpci_bus = vpci_bus;

	pci_bus_add_devices(vpci_bus);

	pci_unlock_rescan_remove();

	return 0;
}

/*==================== Virtual PCIe NTB driver ==========================*/

static int vntb_epf_mw_count(struct ntb_dev *ntb, int pidx)
{
	struct epf_ntb *ndev = ntb_ndev(ntb);

	return ndev->num_mws;
}

static int vntb_epf_spad_count(struct ntb_dev *ntb)
{
	return ntb_ndev(ntb)->spad_count;
}

static int vntb_epf_peer_mw_count(struct ntb_dev *ntb)
{
	return ntb_ndev(ntb)->num_mws;
}

static int vntb_epf_db_vector_count(struct ntb_dev *ntb)
{
	struct epf_ntb *ndev = ntb_ndev(ntb);
	u32 db_count = READ_ONCE(ndev->db_count);

	/*
	 * db_count is the total number of doorbell slots exposed to
	 * the peer, including:
	 *   - slot #0 reserved for link events
	 *   - slot #1 historically unused (kept for protocol compatibility)
	 *
	 * Report only usable per-vector doorbell interrupts.
	 */
	if (db_count < MIN_DB_COUNT || db_count > EPF_NTB_MAX_DB_COUNT)
		return 0;

	return db_count - EPF_IRQ_DB_START;
}

static u64 vntb_epf_db_valid_mask(struct ntb_dev *ntb)
{
	int nr_vec = vntb_epf_db_vector_count(ntb);

	if (!nr_vec)
		return 0;

	return GENMASK_ULL(nr_vec - 1, 0);
}

static u64 vntb_epf_db_vector_mask(struct ntb_dev *ntb, int db_vector)
{
	int nr_vec;

	/*
	 * Doorbell vectors are numbered [0 .. nr_vec - 1], where nr_vec
	 * excludes the two reserved slots described above.
	 */
	nr_vec = vntb_epf_db_vector_count(ntb);
	if (db_vector < 0 || db_vector >= nr_vec)
		return 0;

	return BIT_ULL(db_vector);
}

static int vntb_epf_db_set_mask(struct ntb_dev *ntb, u64 db_bits)
{
	return 0;
}

static int vntb_epf_mw_set_trans(struct ntb_dev *ndev, int pidx, int idx,
		dma_addr_t addr, resource_size_t size)
{
	struct epf_ntb *ntb = ntb_ndev(ndev);
	struct pci_epf_bar *epf_bar;
	enum pci_barno barno;
	int ret;
	struct device *dev;

	dev = &ndev->dev;
	barno = ntb->epf_ntb_bar[BAR_MW1 + idx];
	epf_bar = &ntb->epf->bar[barno];
	if (epf_ntb_dma_shares_bar(ntb, barno)) {
		guard(mutex)(&ntb->dma->lock);

		if (ntb->dma->mw_fallback) {
			if (size > epf_bar->size)
				return -EINVAL;
		} else if (size != ntb->mws_size[idx]) {
			/*
			 * The MW submap spans the full size configured
			 * through configfs. DMA submaps follow it at
			 * fixed BAR offsets. Supporting smaller MWs
			 * would need a scratch-backed submap to fill
			 * the gap. Let's add that complexity only when
			 * it is really needed.
			 */
			return -EINVAL;
		}

		return epf_ntb_dma_set_bar_locked(ntb, !ntb->dma->mw_fallback,
						  &addr);
	}

	epf_bar->phys_addr = addr;
	epf_bar->barno = barno;
	epf_bar->size = size;

	ret = pci_epc_set_bar(ntb->epf->epc, ntb->epf->func_no,
			      ntb->epf->vfunc_no, epf_bar);
	if (ret) {
		dev_err(dev, "failure set mw trans\n");
		return ret;
	}
	return 0;
}

static int vntb_epf_mw_clear_trans(struct ntb_dev *ntb, int pidx, int idx)
{
	return 0;
}

static int vntb_epf_peer_mw_get_addr(struct ntb_dev *ndev, int idx,
				phys_addr_t *base, resource_size_t *size)
{

	struct epf_ntb *ntb = ntb_ndev(ndev);

	if (base)
		*base = ntb->vpci_mw_phy[idx];

	if (size)
		*size = ntb->mws_size[idx];

	return 0;
}

static int vntb_epf_set_link_enabled(struct ntb_dev *ndev, bool enabled)
{
	struct epf_ntb *ntb = ntb_ndev(ndev);
	bool notify;

	scoped_guard(mutex, &ntb->link_lock) {
		notify = ntb->vhost_link_enabled != enabled &&
			 ntb->host_link_enabled;
		ntb->vhost_link_enabled = enabled;
		epf_ntb_update_link(ntb);
	}

	if (notify)
		return epf_ntb_notify_link(ndev);

	return 0;
}

static int vntb_epf_link_enable(struct ntb_dev *ntb,
			enum ntb_speed max_speed,
			enum ntb_width max_width)
{
	return vntb_epf_set_link_enabled(ntb, true);
}

static u32 vntb_epf_spad_read(struct ntb_dev *ndev, int idx)
{
	struct epf_ntb *ntb = ntb_ndev(ndev);
	int off = ntb->reg->spad_offset, ct = ntb->reg->spad_count * sizeof(u32);
	u32 val;
	void __iomem *base = (void __iomem *)ntb->reg;

	val = readl(base + off + ct + idx * sizeof(u32));
	return val;
}

static int vntb_epf_spad_write(struct ntb_dev *ndev, int idx, u32 val)
{
	struct epf_ntb *ntb = ntb_ndev(ndev);
	struct epf_ntb_ctrl *ctrl = ntb->reg;
	int off = ctrl->spad_offset, ct = ctrl->spad_count * sizeof(u32);
	void __iomem *base = (void __iomem *)ntb->reg;

	writel(val, base + off + ct + idx * sizeof(u32));
	return 0;
}

static u32 vntb_epf_peer_spad_read(struct ntb_dev *ndev, int pidx, int idx)
{
	struct epf_ntb *ntb = ntb_ndev(ndev);
	struct epf_ntb_ctrl *ctrl = ntb->reg;
	int off = ctrl->spad_offset;
	void __iomem *base = (void __iomem *)ntb->reg;
	u32 val;

	val = readl(base + off + idx * sizeof(u32));
	return val;
}

static int vntb_epf_peer_spad_write(struct ntb_dev *ndev, int pidx, int idx, u32 val)
{
	struct epf_ntb *ntb = ntb_ndev(ndev);
	struct epf_ntb_ctrl *ctrl = ntb->reg;
	int off = ctrl->spad_offset;
	void __iomem *base = (void __iomem *)ntb->reg;

	writel(val, base + off + idx * sizeof(u32));
	return 0;
}

static void vntb_epf_peer_db_work(struct work_struct *work)
{
	struct epf_ntb *ntb = container_of(work, struct epf_ntb, peer_db_work);
	struct pci_epf *epf = ntb->epf;
	unsigned int budget = VNTB_PEER_DB_WORK_BUDGET;
	unsigned int irq_type;
	u8 func_no, vfunc_no;
	unsigned int db_bit;
	u32 interrupt_num;
	u64 db_bits;
	int ret;

	if (!epf || !epf->epc)
		return;

	func_no = epf->func_no;
	vfunc_no = epf->vfunc_no;
	irq_type = ntb->peer_msix ? PCI_IRQ_MSIX : PCI_IRQ_MSI;

	/*
	 * Drain doorbells from peer_db_pending in snapshots (atomic64_xchg()).
	 * Limit the number of snapshots handled per run so we don't monopolize
	 * the workqueue under a doorbell storm.
	 */
	while (budget--) {
		db_bits = atomic64_xchg(&ntb->peer_db_pending, 0);
		if (!db_bits)
			return;

		while (db_bits) {
			/*
			 * pci_epc_raise_irq() for MSI/MSI-X expects a 1-based
			 * interrupt number. The first usable doorbell starts
			 * at EPF_IRQ_DB_START in the legacy slot layout.
			 *
			 * Legacy mapping (kept for compatibility):
			 *
			 *   MSI #1 : link event (reserved)
			 *   MSI #2 : unused, or DMA IRQ if enabled on the host
			 *   MSI #3 : doorbell bit 0 (DB#0)
			 *   MSI #4 : doorbell bit 1 (DB#1)
			 *   ...
			 *
			 * Do not change this mapping to avoid breaking
			 * interoperability with older peers.
			 */
			db_bit = __ffs64(db_bits);
			interrupt_num = db_bit + EPF_IRQ_DB_START + 1;
			db_bits &= ~BIT_ULL(db_bit);

			ret = pci_epc_raise_irq(epf->epc, func_no, vfunc_no,
						irq_type, interrupt_num);
			if (ret)
				dev_err(&epf->dev,
					"Failed to raise IRQ for interrupt_num %u: %d\n",
					interrupt_num, ret);
		}
	}

	if (atomic64_read(&ntb->peer_db_pending))
		queue_work(kpcintb_workqueue, &ntb->peer_db_work);
}

static int vntb_epf_peer_db_set(struct ntb_dev *ndev, u64 db_bits)
{
	struct epf_ntb *ntb = ntb_ndev(ndev);

	db_bits &= vntb_epf_db_valid_mask(ndev);
	if (!db_bits)
		return 0;

	/*
	 * .peer_db_set() may be called from atomic context. pci_epc_raise_irq()
	 * can sleep (it takes epc->lock), so defer MSI raising to process
	 * context. Doorbell requests are coalesced in peer_db_pending.
	 */
	atomic64_or(db_bits, &ntb->peer_db_pending);
	queue_work(kpcintb_workqueue, &ntb->peer_db_work);

	return 0;
}

static u64 vntb_epf_db_read(struct ntb_dev *ndev)
{
	struct epf_ntb *ntb = ntb_ndev(ndev);

	return atomic64_read(&ntb->db);
}

static int vntb_epf_mw_get_align(struct ntb_dev *ndev, int pidx, int idx,
			resource_size_t *addr_align,
			resource_size_t *size_align,
			resource_size_t *size_max)
{
	struct epf_ntb *ntb = ntb_ndev(ndev);
	enum pci_barno barno = ntb->epf_ntb_bar[BAR_MW1 + idx];
	resource_size_t aalign = SZ_4K;
	u64 size = ntb->mws_size[idx];

	if (epf_ntb_dma_shares_bar(ntb, barno) && ntb->dma->mw_fallback) {
		size = ntb->epf->bar[barno].size;
		aalign = size;
	}

	if (addr_align)
		*addr_align = max_t(resource_size_t, SZ_4K, aalign);

	if (size_align)
		*size_align = 1;

	if (size_max)
		*size_max = size;

	return 0;
}

static u64 vntb_epf_link_is_up(struct ntb_dev *ndev,
			enum ntb_speed *speed,
			enum ntb_width *width)
{
	struct epf_ntb *ntb = ntb_ndev(ndev);

	return READ_ONCE(ntb->reg->link_status);
}

static int vntb_epf_db_clear_mask(struct ntb_dev *ndev, u64 db_bits)
{
	return 0;
}

static int vntb_epf_db_clear(struct ntb_dev *ndev, u64 db_bits)
{
	struct epf_ntb *ntb = ntb_ndev(ndev);

	atomic64_and(~db_bits, &ntb->db);
	return 0;
}

static int vntb_epf_link_disable(struct ntb_dev *ntb)
{
	return vntb_epf_set_link_enabled(ntb, false);
}

static struct device *vntb_epf_get_dma_dev(struct ntb_dev *ndev)
{
	struct epf_ntb *ntb = ntb_ndev(ndev);
	struct pci_epc *epc = ntb->epf->epc;

	return epc->dev.parent;
}

static const struct ntb_dev_ops vntb_epf_ops = {
	.mw_count		= vntb_epf_mw_count,
	.spad_count		= vntb_epf_spad_count,
	.peer_mw_count		= vntb_epf_peer_mw_count,
	.db_valid_mask		= vntb_epf_db_valid_mask,
	.db_vector_count	= vntb_epf_db_vector_count,
	.db_vector_mask		= vntb_epf_db_vector_mask,
	.db_set_mask		= vntb_epf_db_set_mask,
	.mw_set_trans		= vntb_epf_mw_set_trans,
	.mw_clear_trans		= vntb_epf_mw_clear_trans,
	.peer_mw_get_addr	= vntb_epf_peer_mw_get_addr,
	.link_enable		= vntb_epf_link_enable,
	.spad_read		= vntb_epf_spad_read,
	.spad_write		= vntb_epf_spad_write,
	.peer_spad_read		= vntb_epf_peer_spad_read,
	.peer_spad_write	= vntb_epf_peer_spad_write,
	.peer_db_set		= vntb_epf_peer_db_set,
	.db_read		= vntb_epf_db_read,
	.mw_get_align		= vntb_epf_mw_get_align,
	.link_is_up		= vntb_epf_link_is_up,
	.db_clear_mask		= vntb_epf_db_clear_mask,
	.db_clear		= vntb_epf_db_clear,
	.link_disable		= vntb_epf_link_disable,
	.get_dma_dev		= vntb_epf_get_dma_dev,
};

static int pci_vntb_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct epf_ntb *ndev = (struct epf_ntb *)pdev->sysdata;
	struct device *dev = &pdev->dev;
	struct ntb_dev *ntb;
	int ret;

	ntb = devm_kzalloc(dev, sizeof(*ntb), GFP_KERNEL);
	if (!ntb)
		return -ENOMEM;

	ntb->pdev = pdev;
	ntb->topo = NTB_TOPO_NONE;
	ntb->ops = &vntb_epf_ops;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret) {
		dev_err(dev, "Cannot set DMA mask\n");
		return ret;
	}

	ret = ntb_register_device(ntb);
	if (ret) {
		dev_err(dev, "Failed to register NTB device\n");
		return ret;
	}

	/* Publish after ntb_register_device() succeeds */
	smp_store_release(&ndev->ntb, ntb);
	queue_delayed_work(kpcintb_workqueue, &ndev->cmd_handler, 0);

	dev_dbg(dev, "PCI Virtual NTB driver loaded\n");
	return 0;
}

static void pci_vntb_remove(struct pci_dev *pdev)
{
	struct epf_ntb *ndev = pdev->sysdata;
	struct ntb_dev *ntb;
	unsigned int i;

	/* Stop the work reader, then close and drain the IRQ gate */
	cancel_delayed_work_sync(&ndev->cmd_handler);

	ntb = xchg(&ndev->ntb, NULL);

	if (ndev->msi_doorbell)
		for (i = 0; i < ndev->db_count; i++) {
			if (epf_ntb_db_irq_is_duplicated(ndev->epf, i))
				continue;
			synchronize_irq(ndev->epf->db_msg[i].virq);
		}

	ntb_unregister_device(ntb);
}

static struct pci_device_id pci_vntb_table[] = {
	{
		PCI_DEVICE(0xffff, 0xffff),
	},
	{},
};

static struct pci_driver vntb_pci_driver = {
	.name           = "pci-vntb",
	.id_table       = pci_vntb_table,
	.probe          = pci_vntb_probe,
	.remove         = pci_vntb_remove,
};

/* ============ PCIe EPF Driver Bind ====================*/

/**
 * epf_ntb_bind() - Initialize endpoint controller to provide NTB functionality
 * @epf: NTB endpoint function device
 *
 * Initialize both the endpoint controllers associated with NTB function device.
 * Invoked when a primary interface or secondary interface is bound to EPC
 * device. This function will succeed only when EPC is bound to both the
 * interfaces.
 *
 * Returns: Zero for success, or an error code in case of failure
 */
static int epf_ntb_bind(struct pci_epf *epf)
{
	struct epf_ntb *ntb = epf_get_drvdata(epf);
	struct device *dev = &epf->dev;
	int ret;

	if (!epf->epc) {
		dev_dbg(dev, "PRIMARY EPC interface not yet bound\n");
		return 0;
	}

	ret = epf_ntb_init_epc_bar(ntb);
	if (ret) {
		dev_err(dev, "Failed to create NTB EPC\n");
		return ret;
	}

	ret = epf_ntb_dma_collect(ntb);
	if (ret) {
		dev_err(dev, "Failed to prepare NTB DMA export\n");
		return ret;
	}

	ret = epf_ntb_config_spad_bar_alloc(ntb);
	if (ret) {
		dev_err(dev, "Failed to allocate BAR memory\n");
		goto err_bar_alloc;
	}

	ntb->host_link_enabled = false;
	ntb->vhost_link_enabled = false;
	ntb->reg->link_status = 0;

	ret = epf_ntb_epc_init(ntb);
	if (ret) {
		dev_err(dev, "Failed to initialize EPC\n");
		goto err_bar_alloc;
	}

	epf_set_drvdata(epf, ntb);

	pci_space[0] = (ntb->vntb_pid << 16) | ntb->vntb_vid;
	pci_vntb_table[0].vendor = ntb->vntb_vid;
	pci_vntb_table[0].device = ntb->vntb_pid;

	ret = pci_register_driver(&vntb_pci_driver);
	if (ret) {
		dev_err(dev, "failure register vntb pci driver\n");
		goto err_epc_cleanup;
	}

	ret = vpci_scan_bus(ntb);
	if (ret)
		goto err_unregister;

	return 0;

err_unregister:
	pci_unregister_driver(&vntb_pci_driver);
err_epc_cleanup:
	epf_ntb_epc_cleanup(ntb);
err_bar_alloc:
	epf_ntb_config_spad_bar_free(ntb);
	epf_ntb_dma_release(ntb);

	return ret;
}

/**
 * epf_ntb_unbind() - Cleanup the initialization from epf_ntb_bind()
 * @epf: NTB endpoint function device
 *
 * Cleanup the initialization from epf_ntb_bind()
 */
static void epf_ntb_unbind(struct pci_epf *epf)
{
	struct pci_host_bridge *bridge;
	struct epf_ntb *ntb = epf_get_drvdata(epf);

	pci_unregister_driver(&vntb_pci_driver);

	if (ntb->vpci_bus) {
		bridge = to_pci_host_bridge(ntb->vpci_bus->bridge);

		pci_lock_rescan_remove();
		pci_stop_root_bus(ntb->vpci_bus);
		pci_remove_root_bus(ntb->vpci_bus);
		ntb->vpci_bus = NULL;
		pci_unlock_rescan_remove();

		pci_free_host_bridge(bridge);
	}

	epf_ntb_epc_cleanup(ntb);
	epf_ntb_config_spad_bar_free(ntb);
	epf_ntb_dma_release(ntb);
}

// EPF driver probe
static const struct pci_epf_ops epf_ntb_ops = {
	.bind   = epf_ntb_bind,
	.unbind = epf_ntb_unbind,
	.add_cfs = epf_ntb_add_cfs,
};

/**
 * epf_ntb_probe() - Probe NTB function driver
 * @epf: NTB endpoint function device
 * @id: NTB endpoint function device ID
 *
 * Probe NTB function driver when endpoint function bus detects a NTB
 * endpoint function.
 *
 * Returns: Zero for success, or an error code in case of failure
 */
static int epf_ntb_probe(struct pci_epf *epf,
			 const struct pci_epf_device_id *id)
{
	struct epf_ntb *ntb;
	struct device *dev;
	int ret, i;

	dev = &epf->dev;

	ntb = devm_kzalloc(dev, sizeof(*ntb), GFP_KERNEL);
	if (!ntb)
		return -ENOMEM;

	epf->header = &epf_ntb_header;
	ntb->epf = epf;
	ntb->vbus_number = 0xff;
	ret = devm_mutex_init(dev, &ntb->link_lock);
	if (ret)
		return ret;

	INIT_WORK(&ntb->peer_db_work, vntb_epf_peer_db_work);
	disable_work(&ntb->peer_db_work);
	atomic64_set(&ntb->peer_db_pending, 0);

	/* Initially, no bar is assigned */
	for (i = 0; i < VNTB_BAR_NUM; i++)
		ntb->epf_ntb_bar[i] = NO_BAR;

	epf_set_drvdata(epf, ntb);

	dev_info(dev, "pci-ep epf driver loaded\n");
	return 0;
}

static const struct pci_epf_device_id epf_ntb_ids[] = {
	{
		.name = "pci_epf_vntb",
	},
	{},
};

static struct pci_epf_driver epf_ntb_driver = {
	.driver.name    = "pci_epf_vntb",
	.probe          = epf_ntb_probe,
	.id_table       = epf_ntb_ids,
	.ops            = &epf_ntb_ops,
	.owner          = THIS_MODULE,
};

static int __init epf_ntb_init(void)
{
	int ret;

	kpcintb_workqueue = alloc_workqueue("kpcintb",
				    WQ_MEM_RECLAIM | WQ_HIGHPRI | WQ_PERCPU, 0);
	if (!kpcintb_workqueue) {
		pr_err("Failed to allocate kpcintb workqueue\n");
		return -ENOMEM;
	}

	ret = pci_epf_register_driver(&epf_ntb_driver);
	if (ret) {
		destroy_workqueue(kpcintb_workqueue);
		pr_err("Failed to register pci epf ntb driver --> %d\n", ret);
		return ret;
	}

	return 0;
}
module_init(epf_ntb_init);

static void __exit epf_ntb_exit(void)
{
	pci_epf_unregister_driver(&epf_ntb_driver);
	destroy_workqueue(kpcintb_workqueue);
}
module_exit(epf_ntb_exit);

MODULE_DESCRIPTION("PCI EPF NTB DRIVER");
MODULE_AUTHOR("Frank Li <Frank.li@nxp.com>");
MODULE_LICENSE("GPL v2");
