// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2026 Advanced Micro Devices, Inc.
 *
 * Minimal PCI dynamic OF nodes probe module with DT overlay apply.
 */

#include <linux/atomic.h>
#include <linux/clk-provider.h>
#include <linux/dma-map-ops.h>
#include <linux/dma-mapping.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/kernel.h>
#include <linux/libfdt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/pci.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/version.h>
#include <linux/xz.h>

/*
 * dma_map_ops compatibility matrix used by this module:
 *   - >= 6.19: use .map_phys/.unmap_phys callbacks
 *   - <  6.19: use .map_page/.unmap_page and .map_resource/.unmap_resource
 */
#if KERNEL_VERSION(6, 19, 0) <= LINUX_VERSION_CODE
#define AMD_PCIE_FPGA_OVERLAY_HAS_DMA_MAP_PHYS
#endif

/* Embedded dtbo symbols created by cmd_wrap_S_dtb in scripts/Makefile.lib */
extern char __dtbo_amd_pcie_fpga_overlay_begin[];
extern char __dtbo_amd_pcie_fpga_overlay_end[];

/*
 * DEMONSTRATION OVERLAY: This driver embeds a single reference device tree
 * overlay (amd_pcie_fpga_overlay.dtso) for the first supported PCI device ID.
 * This overlay describes one specific PL bitstream variant and will not work
 * correctly for other firmware images or board designs.
 *
 * Production deployments with multiple board variants must instead supply a
 * board-specific overlay (for example from board firmware) that matches the
 * PL bitstream, rather than relying on this single embedded overlay.
 */

#define AMD_PCIE_FPGA_OVERLAY_MAX_IRQS 32
#define AMD_PCIE_FPGA_OVERLAY_MAX_CLKS 8
#define AMD_PCIE_FPGA_OVERLAY_DTB_BAR 1
#define AMD_PCIE_FPGA_OVERLAY_DTB_BAR_OFFSET 0
#define AMD_PCIE_FPGA_OVERLAY_DTB_MAX_SIZE 0x8000
#define AMD_PCIE_FPGA_OVERLAY_DTB_OUT_MAX  0x20000

/* AMD FPGA PCIe endpoint device IDs */
#define PCI_DEVICE_ID_AMD_SCU200		0x5720

/*
 * Resolve the DMA owner for a device populated under the PL PCIe endpoint.
 *
 * The AMD IOMMU translates by the endpoint's PCIe Requester ID, so child DMA
 * (descriptor rings, buffers) must be issued against the endpoint, not the
 * intermediate simple-bus platform device. Walk up to the nearest PCI ancestor;
 * the forwarding dma_map_ops below use this to redirect every DMA-API call.
 */
static struct device *amd_pcie_fpga_overlay_dma_owner(struct device *child)
{
	struct device *d;

	for (d = child; d; d = d->parent)
		if (dev_is_pci(d))
			return d;

	return NULL;
}

/*
 * Transparent DMA forwarding for unmodified child drivers.
 *
 * Children populated under the PCIe endpoint BAR have no Requester ID and no
 * IOMMU identity of their own, so with the IOMMU on their DMA falls back to
 * dma-direct and faults (the hardware translates via the endpoint's RID). A
 * platform-bus notifier gives each such descendant a dma_map_ops shim that
 * forwards every DMA-API call to the nearest PCI ancestor, so it runs in the
 * endpoint's (correct) IOMMU domain. This is the loadable-module equivalent of
 * the drivers/base/platform.c platform_dma_configure() change; the hardware RID
 * is unchanged and no IOMMU attach or group change is performed.
 *
 * This relies on set_dma_ops()/get_dma_ops(), which are only functional when
 * the architecture selects CONFIG_ARCH_HAS_DMA_OPS; the driver therefore
 * depends on ARCH_HAS_DMA_OPS in Kconfig. On arm64 that is only selected with
 * Xen, so a non-Xen build must instead rely on the in-tree
 * drivers/base/platform.c platform_dma_configure() path.
 */
static void *amd_pcie_fpga_overlay_fwd_alloc(struct device *dev, size_t size,
					     dma_addr_t *dma, gfp_t gfp,
					     unsigned long attrs)
{
	struct device *m = amd_pcie_fpga_overlay_dma_owner(dev);

	return m ? dma_alloc_attrs(m, size, dma, gfp, attrs) : NULL;
}

static void amd_pcie_fpga_overlay_fwd_free(struct device *dev, size_t size, void *vaddr,
					   dma_addr_t dma, unsigned long attrs)
{
	struct device *m = amd_pcie_fpga_overlay_dma_owner(dev);

	if (m)
		dma_free_attrs(m, size, vaddr, dma, attrs);
}

static struct page *amd_pcie_fpga_overlay_fwd_alloc_pages(struct device *dev, size_t size,
							  dma_addr_t *dma,
							  enum dma_data_direction dir,
							  gfp_t gfp)
{
	struct device *m = amd_pcie_fpga_overlay_dma_owner(dev);

	return m ? dma_alloc_pages(m, size, dma, dir, gfp) : NULL;
}

static void amd_pcie_fpga_overlay_fwd_free_pages(struct device *dev, size_t size,
						 struct page *page, dma_addr_t dma,
						 enum dma_data_direction dir)
{
	struct device *m = amd_pcie_fpga_overlay_dma_owner(dev);

	if (m)
		dma_free_pages(m, size, page, dma, dir);
}

static int amd_pcie_fpga_overlay_fwd_mmap(struct device *dev,
					  struct vm_area_struct *vma,
					  void *cpu_addr, dma_addr_t dma,
					  size_t size,
					  unsigned long attrs)
{
	struct device *m = amd_pcie_fpga_overlay_dma_owner(dev);

	if (!m)
		return -ENXIO;

	return dma_mmap_attrs(m, vma, cpu_addr, dma, size, attrs);
}

static int amd_pcie_fpga_overlay_fwd_get_sgtable(struct device *dev, struct sg_table *sgt,
						 void *cpu_addr,
						 dma_addr_t dma, size_t size,
						 unsigned long attrs)
{
	struct device *m = amd_pcie_fpga_overlay_dma_owner(dev);

	if (!m)
		return -ENXIO;

	return dma_get_sgtable_attrs(m, sgt, cpu_addr, dma, size, attrs);
}

#ifdef AMD_PCIE_FPGA_OVERLAY_HAS_DMA_MAP_PHYS
static dma_addr_t amd_pcie_fpga_overlay_fwd_map_phys(struct device *dev,
						     phys_addr_t phys,
						     size_t size,
						     enum dma_data_direction dir,
						     unsigned long attrs)
{
	struct device *m = amd_pcie_fpga_overlay_dma_owner(dev);

	if (!m)
		return DMA_MAPPING_ERROR;

	return dma_map_resource(m, phys, size, dir, attrs);
}

static void amd_pcie_fpga_overlay_fwd_unmap_phys(struct device *dev,
						 dma_addr_t dma,
						 size_t size,
						 enum dma_data_direction dir,
						 unsigned long attrs)
{
	struct device *m = amd_pcie_fpga_overlay_dma_owner(dev);

	if (m)
		dma_unmap_resource(m, dma, size, dir, attrs);
}
#else
static dma_addr_t amd_pcie_fpga_overlay_fwd_map_page(struct device *dev, struct page *page,
						     unsigned long off, size_t size,
						     enum dma_data_direction dir,
						     unsigned long attrs)
{
	struct device *m = amd_pcie_fpga_overlay_dma_owner(dev);

	if (!m)
		return DMA_MAPPING_ERROR;

	return dma_map_page_attrs(m, page, off, size, dir, attrs);
}

static void amd_pcie_fpga_overlay_fwd_unmap_page(struct device *dev,
						 dma_addr_t dma,
						 size_t size,
						 enum dma_data_direction dir,
						 unsigned long attrs)
{
	struct device *m = amd_pcie_fpga_overlay_dma_owner(dev);

	if (m)
		dma_unmap_page_attrs(m, dma, size, dir, attrs);
}
#endif

static int amd_pcie_fpga_overlay_fwd_map_sg(struct device *dev,
					    struct scatterlist *sg,
					    int nents,
					    enum dma_data_direction dir,
					    unsigned long attrs)
{
	struct device *m = amd_pcie_fpga_overlay_dma_owner(dev);
	int ret;

	if (!m)
		return -EIO;

	ret = dma_map_sg_attrs(m, sg, nents, dir, attrs);

	return ret ? ret : -EIO;
}

static void amd_pcie_fpga_overlay_fwd_unmap_sg(struct device *dev,
					       struct scatterlist *sg,
					       int nents,
					       enum dma_data_direction dir,
					       unsigned long attrs)
{
	struct device *m = amd_pcie_fpga_overlay_dma_owner(dev);

	if (m)
		dma_unmap_sg_attrs(m, sg, nents, dir, attrs);
}

#ifndef AMD_PCIE_FPGA_OVERLAY_HAS_DMA_MAP_PHYS
static dma_addr_t amd_pcie_fpga_overlay_fwd_map_resource(struct device *dev,
							 phys_addr_t phys,
							 size_t size,
							 enum dma_data_direction dir,
							 unsigned long attrs)
{
	struct device *m = amd_pcie_fpga_overlay_dma_owner(dev);

	if (!m)
		return DMA_MAPPING_ERROR;

	return dma_map_resource(m, phys, size, dir, attrs);
}

static void amd_pcie_fpga_overlay_fwd_unmap_resource(struct device *dev,
						     dma_addr_t dma,
						     size_t size,
						     enum dma_data_direction dir,
						     unsigned long attrs)
{
	struct device *m = amd_pcie_fpga_overlay_dma_owner(dev);

	if (m)
		dma_unmap_resource(m, dma, size, dir, attrs);
}
#endif

static void amd_pcie_fpga_overlay_fwd_sync_single_for_cpu(struct device *dev,
							  dma_addr_t dma,
							  size_t size,
							  enum dma_data_direction dir)
{
	struct device *m = amd_pcie_fpga_overlay_dma_owner(dev);

	if (m)
		dma_sync_single_for_cpu(m, dma, size, dir);
}

static void amd_pcie_fpga_overlay_fwd_sync_single_for_device(struct device *dev,
							     dma_addr_t dma,
							     size_t size,
							     enum dma_data_direction dir)
{
	struct device *m = amd_pcie_fpga_overlay_dma_owner(dev);

	if (m)
		dma_sync_single_for_device(m, dma, size, dir);
}

static void amd_pcie_fpga_overlay_fwd_sync_sg_for_cpu(struct device *dev,
						      struct scatterlist *sg,
						      int nents,
						      enum dma_data_direction dir)
{
	struct device *m = amd_pcie_fpga_overlay_dma_owner(dev);

	if (m)
		dma_sync_sg_for_cpu(m, sg, nents, dir);
}

static void amd_pcie_fpga_overlay_fwd_sync_sg_for_device(struct device *dev,
							 struct scatterlist *sg,
							 int nents,
							 enum dma_data_direction dir)
{
	struct device *m = amd_pcie_fpga_overlay_dma_owner(dev);

	if (m)
		dma_sync_sg_for_device(m, sg, nents, dir);
}

static u64 amd_pcie_fpga_overlay_fwd_get_required_mask(struct device *dev)
{
	struct device *m = amd_pcie_fpga_overlay_dma_owner(dev);

	return m ? dma_get_required_mask(m) : DMA_BIT_MASK(32);
}

static size_t amd_pcie_fpga_overlay_fwd_max_mapping_size(struct device *dev)
{
	struct device *m = amd_pcie_fpga_overlay_dma_owner(dev);

	return m ? dma_max_mapping_size(m) : SIZE_MAX;
}

/*
 * Complete forwarding op set so that any unmodified child driver class works:
 *   - alloc/free + alloc_pages/free_pages : coherent rings and NIC page_pool
 *   - map_page/unmap_page + map_sg/unmap_sg : streaming DMA (engines, NIC)
 *   - map_resource/unmap_resource : peer/MMIO targets (video peer-BAR)
 *   - mmap/get_sgtable : userspace mmap + DMABUF/V4L2 (video, else -ENXIO)
 *   - sync_single/sg_for_{cpu,device} : bounce/non-coherent safety (NIC)
 *   - get_required_mask/max_mapping_size : honour the endpoint's limits
 * .dma_supported is left NULL (core defaults to supported) and
 * .opt_mapping_size takes no device, so neither can be forwarded per-owner.
 */
static const struct dma_map_ops amd_pcie_fpga_overlay_fwd_dma_ops = {
	.alloc			= amd_pcie_fpga_overlay_fwd_alloc,
	.free			= amd_pcie_fpga_overlay_fwd_free,
	.alloc_pages_op		= amd_pcie_fpga_overlay_fwd_alloc_pages,
	.free_pages		= amd_pcie_fpga_overlay_fwd_free_pages,
	.mmap			= amd_pcie_fpga_overlay_fwd_mmap,
	.get_sgtable		= amd_pcie_fpga_overlay_fwd_get_sgtable,
#ifdef AMD_PCIE_FPGA_OVERLAY_HAS_DMA_MAP_PHYS
	.map_phys		= amd_pcie_fpga_overlay_fwd_map_phys,
	.unmap_phys		= amd_pcie_fpga_overlay_fwd_unmap_phys,
#else
	.map_page		= amd_pcie_fpga_overlay_fwd_map_page,
	.unmap_page		= amd_pcie_fpga_overlay_fwd_unmap_page,
	.map_resource		= amd_pcie_fpga_overlay_fwd_map_resource,
	.unmap_resource		= amd_pcie_fpga_overlay_fwd_unmap_resource,
#endif
	.map_sg			= amd_pcie_fpga_overlay_fwd_map_sg,
	.unmap_sg		= amd_pcie_fpga_overlay_fwd_unmap_sg,
	.sync_single_for_cpu	= amd_pcie_fpga_overlay_fwd_sync_single_for_cpu,
	.sync_single_for_device	= amd_pcie_fpga_overlay_fwd_sync_single_for_device,
	.sync_sg_for_cpu	= amd_pcie_fpga_overlay_fwd_sync_sg_for_cpu,
	.sync_sg_for_device	= amd_pcie_fpga_overlay_fwd_sync_sg_for_device,
	.get_required_mask	= amd_pcie_fpga_overlay_fwd_get_required_mask,
	.max_mapping_size	= amd_pcie_fpga_overlay_fwd_max_mapping_size,
};

/* PCI IDs of the endpoints this driver owns; defined at the bottom of file. */
static const struct pci_device_id amd_pcie_fpga_overlay_pci_ids[];

/*
 * Fires once per device just before its driver binds (after the core has run
 * dma_configure, so we override the resulting direct ops). We only touch
 * descendants of one of OUR PCIe endpoints that have no IOMMU identity of their
 * own; the endpoint match (via the driver's id_table) keeps us from shimming
 * unrelated platform-under-PCI devices elsewhere in the system.
 */
static int amd_pcie_fpga_overlay_dma_notify(struct notifier_block *nb, unsigned long action,
					    void *data)
{
	struct device *dev = data;
	struct device *owner;

	/*
	 * On unbind, drop the forwarding ops we installed. The overlay children
	 * are normally destroyed wholesale by of_platform_depopulate(), but this
	 * keeps things correct if a child is unbound and rebound in place (the
	 * core re-runs dma_configure and our BIND_DRIVER branch re-installs).
	 */
	if (action == BUS_NOTIFY_UNBOUND_DRIVER) {
		if (get_dma_ops(dev) == &amd_pcie_fpga_overlay_fwd_dma_ops)
			set_dma_ops(dev, NULL);
		return NOTIFY_OK;
	}

	if (action != BUS_NOTIFY_BIND_DRIVER)
		return NOTIFY_DONE;

	if (device_iommu_mapped(dev))
		return NOTIFY_DONE;

	owner = amd_pcie_fpga_overlay_dma_owner(dev);
	if (!owner || owner == dev)
		return NOTIFY_DONE;

	/* Only forward for descendants of an endpoint this driver binds. */
	if (!pci_match_id(amd_pcie_fpga_overlay_pci_ids, to_pci_dev(owner)))
		return NOTIFY_DONE;

	set_dma_ops(dev, &amd_pcie_fpga_overlay_fwd_dma_ops);
	if (!dev->dma_mask)
		dev->dma_mask = &dev->coherent_dma_mask;
	*dev->dma_mask = dma_get_mask(owner);
	dev->coherent_dma_mask = owner->coherent_dma_mask;
	dev->bus_dma_limit = owner->bus_dma_limit;
	dev_dbg(dev, "DMA forwarded to %s\n", dev_name(owner));
	return NOTIFY_OK;
}

static struct notifier_block amd_pcie_fpga_overlay_dma_nb = {
	.notifier_call = amd_pcie_fpga_overlay_dma_notify,
};

/* Refcount for notifier registration (supports multiple endpoints) */
static atomic_t amd_pcie_fpga_overlay_dma_nb_refcount = ATOMIC_INIT(0);

static void amd_pcie_fpga_overlay_dma_forward_register(void)
{
	/* Register notifier on first endpoint; subsequent endpoints increment refcount */
	if (atomic_inc_return(&amd_pcie_fpga_overlay_dma_nb_refcount) == 1)
		bus_register_notifier(&platform_bus_type, &amd_pcie_fpga_overlay_dma_nb);
}

static void amd_pcie_fpga_overlay_dma_forward_unregister(void)
{
	/* Unregister notifier only when last endpoint is removed */
	if (atomic_dec_and_test(&amd_pcie_fpga_overlay_dma_nb_refcount))
		bus_unregister_notifier(&platform_bus_type, &amd_pcie_fpga_overlay_dma_nb);
}

struct amd_pcie_fpga_overlay_irq {
	struct amd_pcie_fpga_overlay_state *state;
	unsigned int hwirq;
	int linux_irq;
	bool requested;
};

struct amd_pcie_fpga_overlay_clk {
	struct clk_hw *hw;
	struct device_node *node;
};

struct amd_pcie_fpga_overlay_state {
	int ovcs_embedded;
	struct pci_dev *pdev;
	void __iomem *bar1;
	resource_size_t bar1_len;
	bool dma_fwd_registered; /* Track if THIS endpoint registered DMA forwarder */
	struct irq_domain *irq_domain;
	int num_irqs;
	bool irq_enabled;
	int num_clks;
	struct amd_pcie_fpga_overlay_clk clks[AMD_PCIE_FPGA_OVERLAY_MAX_CLKS];
	struct amd_pcie_fpga_overlay_irq irqs[AMD_PCIE_FPGA_OVERLAY_MAX_IRQS];
};

/*
 * Verbose debug logging via dev_dbg() - gated by CONFIG_DYNAMIC_DEBUG at runtime.
 * Enable with: echo "file amd_pcie_fpga_overlay.c +p" > /proc/dynamic_debug/control
 */

static int amd_pcie_fpga_overlay_irq_domain_map(struct irq_domain *d,
						unsigned int virq,
						irq_hw_number_t hw)
{
	irq_set_chip_and_handler(virq, &dummy_irq_chip, handle_simple_irq);
	return 0;
}

static const struct irq_domain_ops amd_pcie_fpga_overlay_irq_domain_ops = {
	.map = amd_pcie_fpga_overlay_irq_domain_map,
	.xlate = irq_domain_xlate_onecell,
};

static irqreturn_t amd_pcie_fpga_overlay_irq_handler(int irq, void *data)
{
	struct amd_pcie_fpga_overlay_irq *entry = data;
	struct amd_pcie_fpga_overlay_state *state = entry->state;
	int ret;

	dev_dbg(&state->pdev->dev,
		"irq handler entry: linux_irq=%d hwirq=%u\n",
		irq, entry->hwirq);
	ret = generic_handle_domain_irq(state->irq_domain, entry->hwirq);
	dev_dbg(&state->pdev->dev,
		"irq handler exit: hwirq=%u generic_handle_domain_irq ret=%d\n",
		entry->hwirq, ret);
	return ret ? IRQ_NONE : IRQ_HANDLED;
}

static int amd_pcie_fpga_overlay_enable_irq(struct amd_pcie_fpga_overlay_state *state)
{
	int flags = PCI_IRQ_MSIX;
	const struct irq_domain_ops *domain_ops;
	struct pci_dev *pdev = state->pdev;
	struct fwnode_handle *fwnode;
	int ret, i;

	domain_ops = &amd_pcie_fpga_overlay_irq_domain_ops;
	fwnode = dev_fwnode(&pdev->dev);
	if (!fwnode)
		return -ENODEV;

	ret = pci_alloc_irq_vectors(pdev, 1, AMD_PCIE_FPGA_OVERLAY_MAX_IRQS, flags);
	dev_dbg(&state->pdev->dev, "pci_alloc_irq_vectors(min=1 max=%d flags=0x%x) ret=%d\n",
		AMD_PCIE_FPGA_OVERLAY_MAX_IRQS, flags, ret);
	if (ret < 0)
		return ret;

	state->num_irqs = ret;
	state->irq_domain = irq_domain_create_linear(fwnode, state->num_irqs,
						     domain_ops, state);
	if (!state->irq_domain) {
		ret = -ENOMEM;
		goto err_free_vectors;
	}
	dev_dbg(&state->pdev->dev, "created irq_domain size=%d\n",
		state->num_irqs);

	dev_dbg(&state->pdev->dev,
		"irq mode after alloc: msi_enabled=%d msix_enabled=%d vectors=%d\n",
		pci_dev_msi_enabled(pdev), pdev->msix_enabled, state->num_irqs);

	for (ret = 0; ret < state->num_irqs; ret++) {
		dev_dbg(&pdev->dev, "vector[%d] linux_irq=%d\n",
			ret, pci_irq_vector(pdev, ret));
	}

	for (i = 0; i < state->num_irqs; i++) {
		struct amd_pcie_fpga_overlay_irq *entry = &state->irqs[i];

		entry->state = state;
		entry->hwirq = i;
		entry->linux_irq = pci_irq_vector(pdev, i);
		entry->requested = false;

		if (request_irq(entry->linux_irq, amd_pcie_fpga_overlay_irq_handler,
				0, pci_name(pdev), entry)) {
			dev_dbg(&state->pdev->dev,
				"request_irq(vector%d=%d) failed\n",
				i, entry->linux_irq);
			ret = -EBUSY;
			goto err_free_requested_irqs;
		}

		entry->requested = true;
		dev_dbg(&state->pdev->dev,
			"request_irq(vector%d=%d) ret=0\n",
			i, entry->linux_irq);
	}

	state->irq_enabled = true;
	dev_dbg(&pdev->dev,
		"allocated %d IRQ vector(s), using vector0=%d\n",
		state->num_irqs, state->irqs[0].linux_irq);

	return 0;

err_free_requested_irqs:
	/* Unwind: free all IRQs that were successfully requested (0..i-1) */
	while (--i >= 0) {
		if (state->irqs[i].requested)
			free_irq(state->irqs[i].linux_irq, &state->irqs[i]);
		state->irqs[i].requested = false;
	}
	dev_dbg(&state->pdev->dev, "irq setup failed: ret=%d\n", ret);
	irq_domain_remove(state->irq_domain);
	state->irq_domain = NULL;
err_free_vectors:
	pci_free_irq_vectors(pdev);
	state->num_irqs = 0;
	return ret;
}

static void amd_pcie_fpga_overlay_disable_irq(struct amd_pcie_fpga_overlay_state *state)
{
	int i;

	if (!state->irq_enabled)
		return;

	dev_dbg(&state->pdev->dev,
		"disable irq: vectors=%d\n", state->num_irqs);

	for (i = state->num_irqs - 1; i >= 0; i--) {
		if (state->irqs[i].requested)
			free_irq(state->irqs[i].linux_irq,
				 &state->irqs[i]);
		state->irqs[i].requested = false;
		irq_dispose_mapping(irq_find_mapping(state->irq_domain, i));
	}
	pci_free_irq_vectors(state->pdev);
	irq_domain_remove(state->irq_domain);
	state->irq_domain = NULL;
	state->num_irqs = 0;
	state->irq_enabled = false;
}

static int amd_pcie_fpga_overlay_apply_fdt(struct amd_pcie_fpga_overlay_state *state,
					   void *dtbo_start, size_t dtbo_size,
					   int *ovcs_id)
{
	struct device_node *target;
	int id = -1;
	int ret;

	target = dev_of_node(&state->pdev->dev);
	if (!target)
		return -ENODEV;

	ret = of_overlay_fdt_apply(dtbo_start, dtbo_size, &id, target);
	dev_dbg(&state->pdev->dev,
		"of_overlay_fdt_apply(size=%zu) ret=%d ovcs_id=%d\n",
			dtbo_size, ret, id);
	if (ret) {
		dev_err(&state->pdev->dev, "of_overlay_fdt_apply(size=%zu) failed: %d\n",
			dtbo_size, ret);
		return ret;
	}

	/* Only record the id on success; a failed apply leaves it as 0. */
	*ovcs_id = id;
	return 0;
}

static int amd_pcie_fpga_overlay_apply_embedded(struct amd_pcie_fpga_overlay_state *state)
{
	size_t dtbo_size = __dtbo_amd_pcie_fpga_overlay_end - __dtbo_amd_pcie_fpga_overlay_begin;
	void *dtbo_start = __dtbo_amd_pcie_fpga_overlay_begin;

	return amd_pcie_fpga_overlay_apply_fdt(state, dtbo_start, dtbo_size,
					 &state->ovcs_embedded);
}

/*
 * Load a raw (uncompressed) flattened DTBO directly from the BRAM window.
 *
 * The first bytes in BRAM are expected to be the FDT magic; the blob length is
 * self-described by the header's totalsize. Returns -ENOENT when the window
 * does not start with an FDT so the caller can try other sources.
 */
static int amd_pcie_fpga_overlay_apply_bram_uncompressed(struct amd_pcie_fpga_overlay_state *state)
{
	struct device *dev = &state->pdev->dev;
	struct fdt_header hdr;
	void __iomem *dtb_addr;
	void *dtbo_buf;
	size_t dtbo_size;

	if (!state->bar1)
		return -ENODEV;

	if (state->bar1_len < AMD_PCIE_FPGA_OVERLAY_DTB_BAR_OFFSET + sizeof(hdr)) {
		dev_warn(dev, "BAR1 too small (%pa) for an FDT header\n",
			 &state->bar1_len);
		return -EINVAL;
	}

	dtb_addr = state->bar1 + AMD_PCIE_FPGA_OVERLAY_DTB_BAR_OFFSET;
	memcpy_fromio(&hdr, dtb_addr, sizeof(hdr));

	if (fdt_magic(&hdr) != FDT_MAGIC)
		return -ENOENT;

	dtbo_size = fdt_totalsize(&hdr);
	if (!dtbo_size || dtbo_size > AMD_PCIE_FPGA_OVERLAY_DTB_MAX_SIZE) {
		dev_warn(dev, "BAR1 DTBO has invalid size %zu (max %u)\n",
			 dtbo_size, AMD_PCIE_FPGA_OVERLAY_DTB_MAX_SIZE);
		return -EINVAL;
	}

	if (AMD_PCIE_FPGA_OVERLAY_DTB_BAR_OFFSET + dtbo_size > state->bar1_len) {
		dev_warn(dev, "BAR1 DTBO size %zu exceeds BAR1 length %pa\n",
			 dtbo_size, &state->bar1_len);
		return -EINVAL;
	}

	dtbo_buf = devm_kmalloc(dev, dtbo_size, GFP_KERNEL);
	if (!dtbo_buf)
		return -ENOMEM;

	memcpy_fromio(dtbo_buf, dtb_addr, dtbo_size);
	if (fdt_magic(dtbo_buf) != FDT_MAGIC) {
		dev_warn(dev, "BAR1 DTBO magic changed while copying\n");
		return -EINVAL;
	}

	dev_info(dev, "loaded uncompressed DTBO from BAR1 BRAM (%zu bytes)\n",
		 dtbo_size);
	return amd_pcie_fpga_overlay_apply_fdt(state, dtbo_buf, dtbo_size,
					 &state->ovcs_embedded);
}

/* xz stream header magic (.xz format): 0xFD '7' 'z' 'X' 'Z' 0x00. */
static const u8 amd_pcie_fpga_overlay_xz_magic[6] = {
	0xfd, '7', 'z', 'X', 'Z', 0x00
};

/*
 * Load an xz-compressed DTBO from the BRAM window.
 *
 * xz is decoded via the kernel's exported xz_dec API (available to modules,
 * unlike the __init-only decompress_method() helpers), so this builds as an
 * out-of-tree module. The whole BRAM window (capped at DTB_MAX_SIZE) is copied
 * to RAM and decoded single-shot into an output buffer; the decompressed size
 * is then recovered from the resulting FDT header. Returns -ENOENT when the
 * window does not start with the xz magic so the caller can try other sources.
 */
static int amd_pcie_fpga_overlay_apply_bram_compressed(struct amd_pcie_fpga_overlay_state *state)
{
	struct device *dev = &state->pdev->dev;
	struct xz_dec *xz_dec;
	struct xz_buf xzb = { };
	void __iomem *dtb_addr;
	u8 magic[sizeof(amd_pcie_fpga_overlay_xz_magic)];
	void *in_buf, *out_buf;
	size_t in_len, out_size;
	enum xz_ret xzret;
	int ret;

	if (!state->bar1)
		return -ENODEV;

	if (state->bar1_len < AMD_PCIE_FPGA_OVERLAY_DTB_BAR_OFFSET + sizeof(magic)) {
		dev_warn(dev, "BAR1 too small (%pa) for an xz header\n",
			 &state->bar1_len);
		return -EINVAL;
	}

	dtb_addr = state->bar1 + AMD_PCIE_FPGA_OVERLAY_DTB_BAR_OFFSET;

	/* Sniff the xz magic from the first bytes in BRAM. */
	memcpy_fromio(magic, dtb_addr, sizeof(magic));
	if (memcmp(magic, amd_pcie_fpga_overlay_xz_magic, sizeof(magic)))
		return -ENOENT;

	/* Copy the compressed window out of MMIO into RAM for decompression. */
	in_len = min_t(size_t,
		       state->bar1_len - AMD_PCIE_FPGA_OVERLAY_DTB_BAR_OFFSET,
		       AMD_PCIE_FPGA_OVERLAY_DTB_MAX_SIZE);
	in_buf = devm_kmalloc(dev, in_len, GFP_KERNEL);
	if (!in_buf)
		return -ENOMEM;
	memcpy_fromio(in_buf, dtb_addr, in_len);

	out_buf = devm_kmalloc(dev, AMD_PCIE_FPGA_OVERLAY_DTB_OUT_MAX, GFP_KERNEL);
	if (!out_buf) {
		ret = -ENOMEM;
		goto out_free_in;
	}

	/*
	 * XZ_SINGLE: whole input and output are buffered here, so decode in one
	 * call. dict_max bounds the LZMA2 dictionary at the output cap.
	 */
	xz_dec = xz_dec_init(XZ_SINGLE, AMD_PCIE_FPGA_OVERLAY_DTB_OUT_MAX);
	if (!xz_dec) {
		ret = -ENOMEM;
		goto out_free_out;
	}

	xzb.in = in_buf;
	xzb.in_pos = 0;
	xzb.in_size = in_len;
	xzb.out = out_buf;
	xzb.out_pos = 0;
	xzb.out_size = AMD_PCIE_FPGA_OVERLAY_DTB_OUT_MAX;

	xzret = xz_dec_run(xz_dec, &xzb);
	xz_dec_end(xz_dec);
	if (xzret != XZ_STREAM_END) {
		dev_warn(dev, "BAR1 xz DTBO decompression failed: xz ret=%d\n",
			 xzret);
		ret = -EINVAL;
		goto out_free_out;
	}

	/* Recover the real DTBO length from the decompressed FDT header. */
	if (fdt_magic(out_buf) != FDT_MAGIC) {
		dev_warn(dev, "BAR1 xz payload is not an FDT\n");
		ret = -EINVAL;
		goto out_free_out;
	}

	out_size = fdt_totalsize(out_buf);
	if (!out_size || out_size > AMD_PCIE_FPGA_OVERLAY_DTB_OUT_MAX) {
		dev_warn(dev, "BAR1 xz DTBO has invalid size %zu (max %u)\n",
			 out_size, AMD_PCIE_FPGA_OVERLAY_DTB_OUT_MAX);
		ret = -EINVAL;
		goto out_free_out;
	}

	dev_info(dev, "loaded xz-compressed DTBO from BAR1 BRAM (%zu -> %zu bytes)\n",
		 xzb.in_pos, out_size);

	ret = amd_pcie_fpga_overlay_apply_fdt(state, out_buf, out_size,
					      &state->ovcs_embedded);

out_free_out:
	devm_kfree(dev, out_buf);
out_free_in:
	devm_kfree(dev, in_buf);
	return ret;
}

/*
 * Apply a DTBO sourced from the FPGA Config BRAM.
 *
 * Preference order, matching the feature requirement:
 *   1. xz-compressed DTBO in BRAM
 *   2. uncompressed DTBO in BRAM
 * If neither is present/valid the caller falls back to the embedded DTBO.
 */
static int amd_pcie_fpga_overlay_apply_bram_dtbo(struct amd_pcie_fpga_overlay_state *state)
{
	int ret;

	ret = amd_pcie_fpga_overlay_apply_bram_compressed(state);
	if (ret != -ENOENT)
		return ret;

	return amd_pcie_fpga_overlay_apply_bram_uncompressed(state);
}

static int amd_pcie_fpga_overlay_populate(struct amd_pcie_fpga_overlay_state *state)
{
	struct device_node *node;
	int ret;

	node = dev_of_node(&state->pdev->dev);
	if (!node)
		return -ENODEV;

	ret = of_platform_default_populate(node, NULL, &state->pdev->dev);
	dev_dbg(&state->pdev->dev, "of_platform_default_populate ret=%d\n", ret);

	return ret;
}

static void amd_pcie_fpga_overlay_unregister_clocks(struct amd_pcie_fpga_overlay_state *state)
{
	int i;

	for (i = state->num_clks - 1; i >= 0; i--) {
		of_clk_del_provider(state->clks[i].node);
		clk_hw_unregister_fixed_rate(state->clks[i].hw);
		of_node_put(state->clks[i].node);
		state->clks[i].hw = NULL;
		state->clks[i].node = NULL;
	}
	state->num_clks = 0;
}

/*
 * Register the overlay's fixed-rate clock providers from the driver so their
 * lifetime is owned here. On teardown they are unregistered (in unwind) only
 * after every consumer device has been removed, which enforces the
 * provider-after-consumer ordering without relying on DTS node order.
 */
static int amd_pcie_fpga_overlay_register_clocks(struct amd_pcie_fpga_overlay_state *state)
{
	struct device *dev = &state->pdev->dev;
	struct device_node *bus, *child;
	int ret;

	bus = of_node_get(dev_of_node(dev));
	if (!bus)
		return -ENODEV;

	for_each_child_of_node(bus, child) {
		struct clk_hw *hw;
		const char *name;
		u32 rate;

		if (!of_property_present(child, "#clock-cells") ||
		    of_property_read_u32(child, "clock-frequency", &rate))
			continue;

		if (state->num_clks >= AMD_PCIE_FPGA_OVERLAY_MAX_CLKS) {
			dev_warn(dev, "too many fixed clocks, ignoring %pOFn\n",
				 child);
			continue;
		}

		name = devm_kasprintf(dev, GFP_KERNEL, "%s-%pOFn",
				      pci_name(state->pdev), child);
		if (!name) {
			ret = -ENOMEM;
			goto err;
		}

		hw = clk_hw_register_fixed_rate(dev, name, NULL, 0, rate);
		if (IS_ERR(hw)) {
			ret = PTR_ERR(hw);
			goto err;
		}

		ret = of_clk_add_hw_provider(child, of_clk_hw_simple_get, hw);
		if (ret) {
			clk_hw_unregister_fixed_rate(hw);
			goto err;
		}

		state->clks[state->num_clks].hw = hw;
		state->clks[state->num_clks].node = of_node_get(child);
		state->num_clks++;
	}

	of_node_put(bus);
	return 0;

err:
	of_node_put(child);
	of_node_put(bus);
	amd_pcie_fpga_overlay_unregister_clocks(state);
	return ret;
}

static void amd_pcie_fpga_overlay_unwind(struct amd_pcie_fpga_overlay_state *state)
{
	dev_dbg(&state->pdev->dev, "unwind start\n");
	of_platform_depopulate(&state->pdev->dev);
	amd_pcie_fpga_overlay_unregister_clocks(state);

	if (state->ovcs_embedded >= 0) {
		dev_dbg(&state->pdev->dev, "remove embedded overlay ovcs_id=%d\n",
			state->ovcs_embedded);
		of_overlay_remove(&state->ovcs_embedded);
		state->ovcs_embedded = -1;
	}
	dev_dbg(&state->pdev->dev, "unwind done\n");
}

static int amd_pcie_fpga_overlay_probe(struct pci_dev *pdev,
				       const struct pci_device_id *id)
{
	struct amd_pcie_fpga_overlay_state *state;
	int ret;

	ret = pcim_enable_device(pdev);
	if (ret)
		return ret;

	pci_set_master(pdev);

	state = devm_kzalloc(&pdev->dev, sizeof(*state), GFP_KERNEL);
	if (!state)
		return -ENOMEM;

	state->ovcs_embedded = -1;
	state->pdev = pdev;
	pci_set_drvdata(pdev, state);

	dev_dbg(&pdev->dev, "probe for %04x:%04x fn=%u\n",
		pdev->vendor, pdev->device, PCI_FUNC(pdev->devfn));

	/*
	 * Keep overlay application on function 0 for now. Other functions are
	 * intentionally bound as first-level PCI placeholders.
	 */
	if (PCI_FUNC(pdev->devfn) != 0) {
		dev_dbg(&pdev->dev, "secondary function, skipping overlay apply\n");
		return 0;
	}

	state->bar1_len = pci_resource_len(pdev, AMD_PCIE_FPGA_OVERLAY_DTB_BAR);
	if (state->bar1_len) {
		state->bar1 = pci_iomap(pdev, AMD_PCIE_FPGA_OVERLAY_DTB_BAR, 0);
		if (!state->bar1)
			dev_warn(&pdev->dev, "failed to iomap BAR1, using embedded DTBO fallback\n");
	}

	/* Set DMA mask: try 64-bit first, fall back to 32-bit */
	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	if (ret) {
		ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
		if (ret) {
			dev_err(&pdev->dev, "No suitable DMA possible.\n");
			goto err_unwind;
		}
		dev_dbg(&pdev->dev, "Using 32-bit DMA mask.\n");
	} else {
		dev_dbg(&pdev->dev, "Using 64-bit DMA mask.\n");
	}

	ret = amd_pcie_fpga_overlay_enable_irq(state);
	if (ret) {
		dev_err(&pdev->dev, "failed to allocate MSI-X vector: %d\n",
			ret);
		goto err_unwind;
	}

	/*
	 * Prefer BRAM DTBO when present and valid; otherwise use embedded DTBO.
	 */
	ret = amd_pcie_fpga_overlay_apply_bram_dtbo(state);
	if (ret) {
		switch (ret) {
		case -ENOENT:
		case -ENODEV:
			dev_info(&pdev->dev, "no DTBO in BAR1 BRAM (%d), using embedded DTBO\n",
				 ret);
			break;
		case -EINVAL:
			dev_warn(&pdev->dev, "BAR1 BRAM DTBO is malformed (%d), using embedded DTBO\n",
				 ret);
			break;
		case -ENOMEM:
			dev_err(&pdev->dev, "out of memory loading BAR1 BRAM DTBO, using embedded DTBO\n");
			break;
		default:
			dev_warn(&pdev->dev, "applying BAR1 BRAM DTBO failed (%d), using embedded DTBO\n",
				 ret);
			break;
		}
		ret = amd_pcie_fpga_overlay_apply_embedded(state);
		if (ret)
			goto err_unwind;
	}

	ret = amd_pcie_fpga_overlay_register_clocks(state);
	if (ret)
		goto err_unwind;

	/*
	 * Install the DMA-forward notifier before populating children so that
	 * each descendant gets the forwarding dma_map_ops before its driver
	 * binds and allocates DMA buffers.
	 */
	amd_pcie_fpga_overlay_dma_forward_register();
	state->dma_fwd_registered = true;

	ret = amd_pcie_fpga_overlay_populate(state);
	if (ret)
		goto err_unwind;

	dev_dbg(&pdev->dev, "overlay applied and populated\n");
	return 0;

err_unwind:
	/*
	 * Remove child devices first so their drivers can quiesce DMA while
	 * bus mastering is still enabled; only then clear bus mastering.
	 */
	amd_pcie_fpga_overlay_unwind(state);
	pci_clear_master(pdev);
	if (state->bar1) {
		pci_iounmap(pdev, state->bar1);
		state->bar1 = NULL;
	}
	/* Only unregister if THIS endpoint actually registered */
	if (state->dma_fwd_registered) {
		amd_pcie_fpga_overlay_dma_forward_unregister();
		state->dma_fwd_registered = false;
	}
	amd_pcie_fpga_overlay_disable_irq(state);
	return ret;
}

static void amd_pcie_fpga_overlay_remove(struct pci_dev *pdev)
{
	struct amd_pcie_fpga_overlay_state *state = pci_get_drvdata(pdev);

	if (PCI_FUNC(pdev->devfn) == 0) {
		/*
		 * Depopulate children before dropping the DMA-forward notifier
		 * so it still sees their UNBOUND_DRIVER events.
		 */
		amd_pcie_fpga_overlay_unwind(state);
		/* Only unregister if THIS endpoint actually registered */
		if (state->dma_fwd_registered) {
			amd_pcie_fpga_overlay_dma_forward_unregister();
			state->dma_fwd_registered = false;
		}
		if (state->bar1) {
			pci_iounmap(pdev, state->bar1);
			state->bar1 = NULL;
		}
	}

	amd_pcie_fpga_overlay_disable_irq(state);
	dev_dbg(&pdev->dev, "remove\n");
}

static const struct pci_device_id amd_pcie_fpga_overlay_pci_ids[] = {
	{ PCI_DEVICE(PCI_VENDOR_ID_XILINX, PCI_DEVICE_ID_AMD_SCU200) },
	{ }
};
MODULE_DEVICE_TABLE(pci, amd_pcie_fpga_overlay_pci_ids);

static struct pci_driver amd_pcie_fpga_overlay_driver = {
	.name = "amd-pcie-fpga-overlay",
	.id_table = amd_pcie_fpga_overlay_pci_ids,
	.probe = amd_pcie_fpga_overlay_probe,
	.remove = amd_pcie_fpga_overlay_remove,
};
module_pci_driver(amd_pcie_fpga_overlay_driver);

MODULE_AUTHOR("Thippeswamy Havalige <thippeswamy.havalige@amd.com>");
MODULE_DESCRIPTION("PCI driver to apply a PCI overlay and populate child nodes");
MODULE_LICENSE("GPL");
