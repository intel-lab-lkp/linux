// SPDX-License-Identifier: GPL-2.0-only

/*
 * Copyright (C) 2026, Google LLC
 * Author: Samiullah Khawaja <skhawaja@google.com>
 */

#define pr_fmt(fmt)    "DMAR: liveupdate: " fmt

#include <linux/kexec_handover.h>
#include <linux/liveupdate.h>
#include <linux/iommu-liveupdate.h>
#include <linux/module.h>
#include <linux/pci.h>

#include "iommu.h"
#include "pasid.h"
#include "../iommu-pages.h"

/* 2 tables per bus in scalable mode with upper table at odd bit */
#define CONTEXT_TABLE_PRESERVED_BIT(bus, devfn) (((bus) << 1) + ((devfn) >> 7))
static bool is_context_table_preserved(struct intel_iommu *iommu,
				       struct iommu_hw_ser *ser,
				       u8 bus, u8 devfn)
{
	return test_bit(CONTEXT_TABLE_PRESERVED_BIT(bus, devfn),
			(unsigned long *)&ser->intel.context_tables_bitmap[0]);
}

static void unpreserve_context_table(struct intel_iommu *iommu,
				     struct iommu_hw_ser *ser,
				     u8 bus, u8 devfn)
{
	struct context_entry *context;

	if (!is_context_table_preserved(iommu, ser, bus, devfn))
		return;

	/*
	 * In the Intel IOMMU driver, context tables are never freed once they
	 * are allocated during runtime, as they can be shared across multiple
	 * devices. So taking the iommu lock here to protect against concurrent
	 * allocations inside iommu_context_addr() should be enough. Once the
	 * address is read, it is safe to use it without holding the lock.
	 */
	spin_lock(&iommu->lock);
	context = iommu_context_addr(iommu, bus, devfn, 0);
	spin_unlock(&iommu->lock);
	if (context) {
		iommu_unpreserve_pages(context);
		clear_bit(CONTEXT_TABLE_PRESERVED_BIT(bus, devfn),
			  (unsigned long *)&ser->intel.context_tables_bitmap[0]);
	}
}

static int preserve_context_table(struct intel_iommu *iommu,
				  struct iommu_hw_ser *ser,
				  u8 bus, u8 devfn)
{
	struct context_entry *context;
	int ret;

	/*
	 * The check and set of the context_tables_bitmap below is not atomic.
	 * This is fine as the IOMMU core serializes the preserve_device() and
	 * unpreserve() callbacks using the lock of its liveupdate FLB object.
	 * That lock is private to the IOMMU core, so it cannot be asserted here.
	 */
	if (is_context_table_preserved(iommu, ser, bus, devfn))
		return 0;

	spin_lock(&iommu->lock);
	context = iommu_context_addr(iommu, bus, devfn, 0);
	spin_unlock(&iommu->lock);

	/*
	 * Intel IOMMU context tables are never freed by the driver once
	 * allocated. It is safe to access the context pointer outside of the
	 * iommu->lock.
	 */
	if (context) {
		ret = iommu_preserve_pages(context);
		if (ret)
			return ret;

		set_bit(CONTEXT_TABLE_PRESERVED_BIT(bus, devfn),
			(unsigned long *)&ser->intel.context_tables_bitmap[0]);
	}

	return 0;
}

static void clear_unpreserved_context_root_entries(struct intel_iommu *iommu,
						   struct iommu_hw_ser *ser)
{
	struct root_entry *root;
	int i;

	/*
	 * Individual invalidations for each context table removal are not
	 * needed as we issue global invalidations later.
	 */
	for (i = 0; i < ROOT_ENTRY_NR; i++) {
		root = &iommu->root_entry[i];

		if (!is_context_table_preserved(iommu, ser, i, 0) && (root->lo & 1)) {
			root->lo = 0;
			__iommu_flush_cache(iommu,
					    &root->lo,
					    sizeof(root->lo));
		}

		if (!sm_supported(iommu))
			continue;

		if (!is_context_table_preserved(iommu, ser, i, 0x80) && (root->hi & 1)) {
			root->hi = 0;
			__iommu_flush_cache(iommu,
					    &root->hi,
					    sizeof(root->hi));
		}
	}
}

static void clear_unpreserved_context(struct intel_iommu *iommu, u8 bus, u8 devfn)
{
	struct context_entry *context;

	/*
	 * This cleanup is done during shutdown, so it should be fine to only
	 * clear the entries here and issue one global invalidation later to
	 * invalidate all cleared entries.
	 *
	 * Note that the device IOTLB invalidation for unpreserved devices is
	 * skipped this way. This matches the normal kexec reboot, where the
	 * IOMMU translation is disabled without invalidating the device IOTLBs,
	 * and the unpreserved devices go through the same flow in the next
	 * kernel as they do after a normal kexec reboot. Issuing device IOTLB
	 * invalidations this late during shutdown could also cause invalidation
	 * timeouts, as drivers might have moved devices to a low power state,
	 * and would add to the shutdown time.
	 *
	 * The iommu lock is not needed as the context tables are never removed
	 * and the new ones are not added during shutdown.
	 */
	context = iommu_context_addr(iommu, bus, devfn, 0);
	if (context) {
		/*
		 * Individual invalidations are not needed as we issue global
		 * invalidations later once all the cleanups are done.
		 */
		context_clear_present(context);
		__iommu_flush_cache(iommu, context, sizeof(*context));
		context_clear_entry(context);
		__iommu_flush_cache(iommu, context, sizeof(*context));
	}
}

static int clear_unpreserved_alias_cb(struct pci_dev *pdev, u16 alias, void *data)
{
	struct intel_iommu *iommu = data;

	clear_unpreserved_context(iommu, PCI_BUS_NUM(alias), alias & 0xff);
	return 0;
}

static void intel_iommu_mask_interrupts(struct intel_iommu *iommu)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&iommu->register_lock, flags);
	writel(DMA_FECTL_IM, iommu->reg + DMAR_FECTL_REG);
	readl(iommu->reg + DMAR_FECTL_REG);
	if (ecap_prs(iommu->ecap)) {
		writel(DMA_FECTL_IM, iommu->reg + DMAR_PECTL_REG);
		readl(iommu->reg + DMAR_PECTL_REG);
	}
	if (iommu->perf_irq) {
		writel(DMA_FECTL_IM, iommu->reg + DMAR_PERFINTRCTL_REG);
		readl(iommu->reg + DMAR_PERFINTRCTL_REG);
	}
	raw_spin_unlock_irqrestore(&iommu->register_lock, flags);
}

/**
 * intel_iommu_shutdown_preserved() - Shut down a preserved IOMMU before kexec
 * @drhd: Target DMAR unit
 *
 * Clear the context entries of unpreserved devices, and stop the hardware from
 * using the invalidation queue and interrupts of this kernel. Translation is
 * left enabled for the preserved devices.
 */
void intel_iommu_shutdown_preserved(struct dmar_drhd_unit *drhd)
{
	struct intel_iommu *iommu = drhd->iommu;
	struct pci_dev *pdev = NULL;
	struct device *tmp;
	int i;

	/*
	 * Clear context entries for unpreserved devices because during kexec
	 * reboot and shutdown the devices do not go through the release flow,
	 * so there might be stale entries in the root table and context tables.
	 */
	for_each_pci_dev(pdev) {
		struct device *dev = &pdev->dev;

		if (!dev->iommu || dev->iommu->iommu_dev != &iommu->iommu)
			continue;

		if (dev_iommu_preserved_state(dev))
			continue;

		pci_for_each_dma_alias(pdev, clear_unpreserved_alias_cb, iommu);
	}

	/*
	 * device_lookup_iommu() only accepts non-PCI devices through ACPI
	 * namespace device scope entries, using the scope bus/devfn. Only PCI
	 * devices can be preserved, so clear all of these.
	 */
	rcu_read_lock();
	for_each_active_dev_scope(drhd->devices, drhd->devices_cnt, i, tmp) {
		if (!dev_is_pci(tmp))
			clear_unpreserved_context(iommu, drhd->devices[i].bus,
						  drhd->devices[i].devfn);
	}
	rcu_read_unlock();

	/*
	 * New unpreserved context tables for unpreserved devices might have
	 * been added after preservation, so the root table entries for
	 * unpreserved context tables need to be removed.
	 */
	clear_unpreserved_context_root_entries(iommu,
					       iommu_preserved_state(&iommu->iommu));

	/*
	 * Some devices might not have teardown/detached properly depending on
	 * whether a proper device remove is done before kexec is triggered.
	 * Also unpreserved context tables and entries are removed during
	 * shutdown. So issue global invalidations to remove references to
	 * unpreserved tables and entries.
	 */
	iommu->flush.flush_context(iommu, 0, 0, 0, DMA_CCMD_GLOBAL_INVL);
	if (sm_supported(iommu))
		qi_flush_pasid_cache(iommu, 0, QI_PC_GLOBAL, 0);
	iommu->flush.flush_iotlb(iommu, 0, 0, 0, DMA_TLB_GLOBAL_FLUSH);

	/*
	 * Only the translation state is preserved. The next kernel sets up its
	 * own invalidation queue, page request queue and fault interrupts, so
	 * stop the hardware from using the ones of this kernel. This must be
	 * done after the above invalidations, as they use the invalidation
	 * queue. Page requests can't be disabled at the IOMMU level while
	 * translation is enabled, but PRI is not enabled for the preserved
	 * devices.
	 */
	dmar_disable_qi(iommu);
	intel_iommu_mask_interrupts(iommu);
}

static void unpreserve_iommu_context_tables(struct intel_iommu *iommu,
					    struct iommu_hw_ser *ser)
{
	int i;

	for (i = 0; i < ROOT_ENTRY_NR; i++) {
		unpreserve_context_table(iommu, ser, i, 0);

		if (!sm_supported(iommu))
			continue;

		unpreserve_context_table(iommu, ser, i, 0x80);
	}
}

static int preserve_iommu_context_tables(struct device_domain_info *info)
{
	struct iommu_hw_ser *iommu_ser;
	struct intel_iommu *iommu;
	int ret;
	int i;

	/* IOMMU for this device should already be preserved. */
	iommu = info->iommu;
	iommu_ser = iommu_preserved_state(&iommu->iommu);
	if (!iommu_ser)
		return -EINVAL;

	/*
	 * We could do preservation of context tables only for the bus of this
	 * device, but these devices can have PCI aliases, so context tables for
	 * those will also require preservation. Also unpreserve would require
	 * some kind of refcounting where the context table will only be
	 * unpreserved when the last device associated with it is unpreserved.
	 *
	 * This introduces unnecessary complication with minimum benefits as the
	 * unpreserved context tables will probably be recreated by the next
	 * kernel as these are all active devices. We follow simpler approach by
	 * just preserving the currently active context tables.
	 */
	for (i = 0; i < ROOT_ENTRY_NR; i++) {
		ret = preserve_context_table(iommu, iommu_ser, i, 0);
		if (ret)
			return ret;

		if (!sm_supported(iommu))
			continue;

		ret = preserve_context_table(iommu, iommu_ser, i, 0x80);
		if (ret)
			return ret;
	}

	return 0;
}

static int restore_context_table(struct intel_iommu *iommu,
				 struct iommu_hw_ser *ser,
				 u8 bus, u8 devfn, u64 root_val)
{
	bool present = root_val & 1;

	/*
	 * The root entries of unpreserved context tables are cleared during
	 * shutdown, so the preserved bitmap must match the present bits.
	 */
	if (is_context_table_preserved(iommu, ser, bus, devfn) != present)
		return -EINVAL;

	if (present)
		iommu_restore_pages(root_val & VTD_PAGE_MASK);

	return 0;
}

static int restore_iommu_context(struct intel_iommu *iommu,
				 struct iommu_hw_ser *ser)
{
	struct root_entry *root;
	int ret;
	int i;

	for (i = 0; i < ROOT_ENTRY_NR; i++) {
		root = &iommu->root_entry[i];

		ret = restore_context_table(iommu, ser, i, 0, root->lo);
		if (ret)
			return ret;

		if (!sm_supported(iommu))
			continue;

		ret = restore_context_table(iommu, ser, i, 0x80, root->hi);
		if (ret)
			return ret;
	}

	return 0;
}

static int restore_used_domain_ids(struct iommu_device_ser *ser, void *arg)
{
	u64 id = ser->attachment.attachment_id;
	struct iommu_hw_ser *iommu_hw_ser;
	struct intel_iommu *iommu = arg;

	if (WARN_ON(!ser->iommu_phys))
		return -EINVAL;

	iommu_hw_ser = phys_to_virt(ser->iommu_phys);
	if (iommu_hw_ser->type != IOMMU_SER_TYPE_INTEL)
		return 0;

	/* Only allocate domain ID from associated IOMMU HW unit */
	if (iommu_hw_ser->intel.phys_addr != iommu->reg_phys)
		return 0;

	/* An out of range domain ID means the preserved state is corrupt. */
	if (id >= iommu->max_domain_id)
		return -EINVAL;

	return reserve_domain_id(iommu, id);
}

/**
 * intel_iommu_liveupdate_restore() - Look up and check the restored IOMMU state
 * @iommu: Target IOMMU
 *
 * Looks up the state preserved by the previous kernel for @iommu, checks that
 * it matches the hardware, and reclaims all domain IDs previously allocated to
 * preserved devices so they are not reused. The restored state is kept in
 * @iommu until intel_iommu_init() is done.
 *
 * The preserved devices keep doing DMA through the preserved translation
 * tables, so a failure to restore them is fatal.
 *
 * Return: Restored state of @iommu, or NULL if it was not preserved.
 */
struct iommu_hw_ser *intel_iommu_liveupdate_restore(struct intel_iommu *iommu)
{
	struct iommu_hw_ser *iommu_ser;
	u64 rtaddr;
	u32 gsts;
	int ret;

	iommu_ser = iommu_get_restored_state(iommu->reg_phys,
					     IOMMU_SER_TYPE_INTEL);
	if (!iommu_ser)
		return NULL;

	if (iommu_ser->hdr.size <
	    offsetofend(struct iommu_hw_ser, intel.context_tables_bitmap))
		panic("%s: preserved state is too small (size %u)\n",
		      iommu->name, iommu_ser->hdr.size);

	/* No Intel specific features are defined yet */
	if (iommu_ser->intel.features)
		panic("%s: unsupported preserved state features 0x%x\n",
		      iommu->name, iommu_ser->intel.features);

	/*
	 * The kernel command line might have changed across kexec, e.g.
	 * intel_iommu=sm_off, so make sure the preserved tables are in the
	 * format this kernel is going to use.
	 */
	if (iommu_ser->intel.sm_enabled != sm_supported(iommu))
		panic("%s: preserved scalable mode %u does not match current %u\n",
		      iommu->name, iommu_ser->intel.sm_enabled,
		      sm_supported(iommu));

	/*
	 * The preserved devices are still translated by the hardware, so it
	 * must be using the preserved root table.
	 */
	gsts = readl(iommu->reg + DMAR_GSTS_REG);
	rtaddr = readq(iommu->reg + DMAR_RTADDR_REG);
	if (!(gsts & DMA_GSTS_TES) ||
	    (rtaddr & VTD_PAGE_MASK) != iommu_ser->intel.root_table ||
	    !!(rtaddr & DMA_RTADDR_SMT) != !!iommu_ser->intel.sm_enabled)
		panic("%s: hardware state does not match preserved state (GSTS 0x%x, RTADDR 0x%llx)\n",
		      iommu->name, gsts, rtaddr);

	ret = iommu_for_each_restored_device(restore_used_domain_ids, iommu);
	if (ret)
		panic("%s: failed to reclaim preserved domain IDs: %d\n",
		      iommu->name, ret);

	iommu->restored_state = iommu_ser;
	return iommu_ser;
}

/**
 * intel_iommu_liveupdate_restore_root_table() - Restore root and context tables
 * @iommu: Target IOMMU
 *
 * Restores the preserved root table and context tables for the IOMMU hardware
 * instance across Live Update.
 *
 * The preserved devices keep doing DMA through the preserved translation
 * tables, so a failure to restore them is fatal.
 */
void intel_iommu_liveupdate_restore_root_table(struct intel_iommu *iommu)
{
	struct iommu_hw_ser *iommu_ser = iommu->restored_state;
	int ret;

	iommu_restore_pages(iommu_ser->intel.root_table);
	iommu->root_entry = phys_to_virt(iommu_ser->intel.root_table);

	ret = restore_iommu_context(iommu, iommu_ser);
	if (ret)
		panic("%s: failed to restore preserved context tables\n",
		      iommu->name);
}

/**
 * intel_iommu_assert_not_restored() - Panic if an IOMMU has unrestored state
 * @iommu: Target IOMMU
 *
 * The devices preserved by the previous kernel keep doing DMA through the
 * restored translation tables, so an IOMMU with restored state can't be
 * disabled, released, left unregistered or hot-added.
 */
void intel_iommu_assert_not_restored(struct intel_iommu *iommu)
{
	if (iommu_get_restored_state(iommu->reg_phys, IOMMU_SER_TYPE_INTEL))
		panic("%s: IOMMU has preserved state for live update\n",
		      iommu->name);
}

static void domain_detach_restored_iommu(struct dmar_domain *domain,
					 struct intel_iommu *iommu)
{
	struct iommu_domain_info *info;

	/*
	 * Unlike domain_detach_iommu(), the restored domain ID is not freed
	 * here. A restored device can be removed and probed again while its
	 * preserved context and PASID entries still use this domain ID, so it
	 * stays reserved. Once iommufd reclaims the restored domain, the
	 * normal detach path frees it.
	 */
	guard(mutex)(&iommu->did_lock);
	info = xa_load(&domain->iommu_array, iommu->seq_id);
	if (--info->refcnt == 0) {
		xa_erase(&domain->iommu_array, iommu->seq_id);
		kfree(info);
	}
}

static int domain_attach_restored_iommu(struct dmar_domain *domain,
					struct intel_iommu *iommu,
					struct iommu_device_ser *device_ser)
{
	struct iommu_domain_info *info, *curr;
	struct iommu_domain_ser *domain_ser;
	struct iommu_hw_ser *iommu_hw_ser;
	int restored_did;

	if (!iommu_domain_restored_state(&domain->domain))
		return -EINVAL;

	if (!device_ser->attachment.domain_phys ||
	    !device_ser->iommu_phys)
		return -EINVAL;

	domain_ser = phys_to_virt(device_ser->attachment.domain_phys);
	if (domain_ser->restored_domain != &domain->domain)
		return -EINVAL;

	iommu_hw_ser = phys_to_virt(device_ser->iommu_phys);
	if (iommu_hw_ser->type != IOMMU_SER_TYPE_INTEL ||
	    iommu_hw_ser->intel.phys_addr != iommu->reg_phys)
		return -EINVAL;

	restored_did = device_ser->attachment.attachment_id;
	if (!ida_exists(&iommu->domain_ida, restored_did))
		return -EINVAL;

	info = kzalloc_obj(*info);
	if (!info)
		return -ENOMEM;

	guard(mutex)(&iommu->did_lock);
	curr = xa_load(&domain->iommu_array, iommu->seq_id);
	if (curr) {
		kfree(info);
		if (WARN_ON(curr->did != restored_did))
			return -EINVAL;

		curr->refcnt++;
		return 0;
	}

	info->refcnt	= 1;
	info->did	= restored_did;
	info->iommu	= iommu;
	curr = xa_cmpxchg(&domain->iommu_array, iommu->seq_id,
			  NULL, info, GFP_KERNEL);
	if (curr) {
		kfree(info);
		return xa_err(curr) ? : -EBUSY;
	}

	return 0;
}

/**
 * intel_iommu_attach_restored_device() - Restore device domain attachment after live update
 * @domain: Restored domain
 * @dev: Restored device
 *
 * Return: 0 on success, or negative error code.
 */
int intel_iommu_attach_restored_device(struct iommu_domain *domain,
				       struct device *dev)
{
	struct iommu_device_ser *device_ser = dev_iommu_restored_state(dev);
	struct device_domain_info *info = dev_iommu_priv_get(dev);
	struct dmar_domain *dmar_domain = to_dmar_domain(domain);
	struct intel_iommu *iommu = info->iommu;
	unsigned long flags;
	int ret;

	if (!device_ser)
		return -EINVAL;

	ret = domain_attach_restored_iommu(dmar_domain, iommu, device_ser);
	if (ret)
		return ret;

	info->domain = dmar_domain;
	info->domain_attached = true;
	spin_lock_irqsave(&dmar_domain->lock, flags);
	list_add(&info->link, &dmar_domain->devices);
	spin_unlock_irqrestore(&dmar_domain->lock, flags);

	return 0;
}

int intel_iommu_detach_restored_device(struct device *dev)
{
	struct device_domain_info *info = dev_iommu_priv_get(dev);
	struct intel_iommu *iommu = info->iommu;
	struct iommu_domain *domain;
	unsigned long flags;

	if (!info->domain_attached || !info->domain)
		return -EINVAL;

	domain = &info->domain->domain;
	if (!iommu_domain_restored_state(domain))
		return -EINVAL;

	info->domain_attached = false;

	spin_lock_irqsave(&info->domain->lock, flags);
	list_del(&info->link);
	spin_unlock_irqrestore(&info->domain->lock, flags);

	domain_detach_restored_iommu(info->domain, iommu);
	info->domain = NULL;

	return 0;
}

/**
 * intel_iommu_restored_pgtt() - Get the translation type of a restored device
 * @dev: Restored device
 *
 * Return: PGTT of the preserved RID_PASID entry of @dev, or 0 if the entry is
 * not present. The IOMMU in legacy mode only supports second stage, so
 * PASID_ENTRY_PGTT_SL_ONLY is returned.
 */
u16 intel_iommu_restored_pgtt(struct device *dev)
{
	struct device_domain_info *info = dev_iommu_priv_get(dev);
	struct pasid_entry *table, *pte;
	struct pasid_dir_entry *dir;

	if (!sm_supported(info->iommu))
		return PASID_ENTRY_PGTT_SL_ONLY;

	dir = info->pasid_table->table;
	table = get_pasid_table_from_pde(&dir[IOMMU_NO_PASID >> PASID_PDE_SHIFT]);
	if (!table)
		return 0;

	pte = &table[IOMMU_NO_PASID & PASID_PTE_MASK];
	if (!pasid_pte_is_present(pte))
		return 0;

	return pasid_pte_get_pgtt(pte);
}

enum pasid_lu_op {
	PASID_LU_OP_PRESERVE = 1,
	PASID_LU_OP_UNPRESERVE,
	PASID_LU_OP_RESTORE,
};

static int pasid_lu_do_op(void *table, enum pasid_lu_op op)
{
	int ret = 0;

	switch (op) {
	case PASID_LU_OP_PRESERVE:
		ret = iommu_preserve_pages(table);
		break;
	case PASID_LU_OP_UNPRESERVE:
		iommu_unpreserve_pages(table);
		break;
	case PASID_LU_OP_RESTORE:
		iommu_restore_pages(virt_to_phys(table));
		break;
	}

	return ret;
}

static int pasid_lu_handle_pd(struct pasid_dir_entry *dir,
			      u32 max_pasid, enum pasid_lu_op op)
{
	int max_pde = max_pasid >> PASID_PDE_SHIFT;
	struct pasid_entry *table;
	int i, ret;

	for (i = 0; i < max_pde; i++) {
		table = get_pasid_table_from_pde(&dir[i]);
		if (!table)
			continue;

		ret = pasid_lu_do_op(table, op);
		if (ret)
			goto err;
	}

	ret = pasid_lu_do_op(dir, op);
	if (ret)
		goto err;

	return 0;

err:
	if (op != PASID_LU_OP_PRESERVE)
		return ret;

	while (i > 0) {
		table = get_pasid_table_from_pde(&dir[--i]);
		if (!table)
			continue;

		pasid_lu_do_op(table, PASID_LU_OP_UNPRESERVE);
	}

	return ret;
}

/**
 * intel_iommu_preserve_device() - Intel IOMMU callback to preserve device state
 * @dev: Target device
 * @device_ser: Struct to populate with serialized device state
 *
 * Return: 0 on success, or negative error code.
 */
int intel_iommu_preserve_device(struct device *dev,
				struct iommu_device_ser *device_ser)
{
	struct device_domain_info *info = dev_iommu_priv_get(dev);
	struct pasid_table *pasid_table;
	int ret;

	if (!dev_is_pci(dev)) {
		dev_err(dev, "Cannot preserve non-PCI device\n");
		return -EOPNOTSUPP;
	}

	if (dev_is_real_dma_subdevice(dev))
		return -EOPNOTSUPP;

	if (!info || !info->domain)
		return -EINVAL;

	if (info->ats_supported)
		return -EOPNOTSUPP;

	/*
	 * intel_iommu_preserve() is only called once per IOMMU, when the first
	 * device behind it is preserved. The context tables are allocated on
	 * demand as devices are probed, so new context tables might have been
	 * allocated since then. Preserve all the currently allocated context
	 * tables every time a device is preserved, so the context tables of the
	 * device being preserved are always covered.
	 */
	ret = preserve_iommu_context_tables(info);
	if (ret)
		return ret;

	device_ser->attachment.attachment_id = domain_id_iommu(info->domain,
							       info->iommu);

	if (!sm_supported(info->iommu))
		return 0;

	pasid_table = intel_pasid_get_table(dev);
	if (!pasid_table)
		return -EINVAL;

	ret = pasid_lu_handle_pd(pasid_table->table,
				 pasid_table->max_pasid,
				 PASID_LU_OP_PRESERVE);
	if (ret)
		return ret;

	device_ser->intel.pasid_table = virt_to_phys(pasid_table->table);
	device_ser->intel.max_pasid = pasid_table->max_pasid;
	return 0;
}

/**
 * intel_iommu_unpreserve_device() - Intel IOMMU callback to unpreserve device state
 * @dev: Target device
 * @device_ser: Struct containing serialized device state
 */
void intel_iommu_unpreserve_device(struct device *dev,
				   struct iommu_device_ser *device_ser)
{
	struct device_domain_info *info = dev_iommu_priv_get(dev);
	struct pasid_table *pasid_table;

	if (!dev_is_pci(dev))
		return;

	if (!info)
		return;

	if (!sm_supported(info->iommu))
		return;

	/*
	 * The context tables preserved during device preservation, in the
	 * preserve_device() callback, might be shared with other devices, so
	 * those are unpreserved in the iommu unpreserve() callback.
	 */
	if (!device_ser->intel.pasid_table)
		return;

	pasid_table = intel_pasid_get_table(dev);
	if (!pasid_table)
		return;

	pasid_lu_handle_pd(pasid_table->table,
			   pasid_table->max_pasid,
			   PASID_LU_OP_UNPRESERVE);
}

/**
 * intel_iommu_preserve() - Intel IOMMU callback to preserve hardware state
 * @iommu_dev: Generic IOMMU device handle
 * @ser: Struct to populate with serialized hardware state
 *
 * Return: 0 on success, or negative error code.
 */
int intel_iommu_preserve(struct iommu_device *iommu_dev,
			 struct iommu_hw_ser *ser)
{
	struct intel_iommu *iommu;
	int ret;

	iommu = container_of(iommu_dev, struct intel_iommu, iommu);

	ret = iommu_preserve_pages(iommu->root_entry);
	if (ret)
		return ret;

	ser->intel.sm_enabled = sm_supported(iommu);
	ser->intel.phys_addr = iommu->reg_phys;
	ser->intel.root_table = __pa(iommu->root_entry);
	ser->type = IOMMU_SER_TYPE_INTEL;
	ser->token = ser->intel.phys_addr;

	return 0;
}

/**
 * intel_iommu_unpreserve() - Intel IOMMU callback to unpreserve hardware state
 * @iommu_dev: Generic IOMMU device handle
 * @ser: Struct containing serialized hardware state
 */
void intel_iommu_unpreserve(struct iommu_device *iommu_dev,
			    struct iommu_hw_ser *ser)
{
	struct intel_iommu *iommu;

	iommu = container_of(iommu_dev, struct intel_iommu, iommu);

	unpreserve_iommu_context_tables(iommu, ser);
	iommu_unpreserve_pages(iommu->root_entry);
}

/**
 * intel_pasid_restore_table() - Restore preserved PASID table for a device
 * @dev: Restored device
 * @max_pasid: Maximum supported PASID
 *
 * Return: Pointer to restored PASID table directory, or NULL if not preserved.
 */
void *intel_pasid_restore_table(struct device *dev, u64 max_pasid)
{
	struct iommu_device_ser *ser = dev_iommu_restored_state(dev);

	if (!ser)
		return NULL;

	if (ser->hdr.size < offsetofend(struct iommu_device_ser, intel.max_pasid))
		panic("%s: preserved state is too small (size %u)\n",
		      dev_name(dev), ser->hdr.size);

	/* No Intel specific features are defined yet */
	if (ser->intel.features)
		panic("%s: unsupported preserved state features 0x%x\n",
		      dev_name(dev), ser->intel.features);

	if (!ser->intel.pasid_table)
		panic("%s: no preserved PASID table in scalable mode\n",
		      dev_name(dev));

	/*
	 * MAX PASID of a device should not change as it is read from
	 * capabilities.
	 */
	if (ser->intel.max_pasid != max_pasid)
		panic("%s: preserved max PASID %llu does not match %llu\n",
		      dev_name(dev), ser->intel.max_pasid, max_pasid);

	if (ser->intel.restored)
		goto out;

	if (pasid_lu_handle_pd(phys_to_virt(ser->intel.pasid_table),
			       ser->intel.max_pasid, PASID_LU_OP_RESTORE))
		panic("%s: failed to restore preserved PASID table\n",
		      dev_name(dev));
	ser->intel.restored = 1;

out:
	return phys_to_virt(ser->intel.pasid_table);
}
