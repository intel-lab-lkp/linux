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
	/*
	 * The context tables preserved during device preservation, in the
	 * preserve_device() callback, might be shared with other devices, so
	 * those are unpreserved in the iommu unpreserve() callback. So this
	 * callback is kept empty.
	 *
	 * Once device PASID tables are preserved, the unpreservation of PASID
	 * tables will be added here.
	 */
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
