/* SPDX-License-Identifier: GPL-2.0 */

/*
 * Hyper-V IOMMU driver.
 *
 * Copyright (C) 2026, Microsoft Corp.
 *
 */

#ifndef _HYPERV_SVA_H
#define _HYPERV_SVA_H

extern struct hv_iommu_dev *hv_iommu_device;

/* Track dev<->pasid association for SVA domains */
struct pasid_dev_data {
	ioasid_t pasid;
	struct device *dev;
	struct list_head list; /* For domain->pasid_dev_list */
};

int __init hv_init_sva(struct hv_iommu_dev *hv_iommu);
int __init hv_deinit_sva(struct hv_iommu_dev *hv_iommu);
int hv_disable_pasid(struct pci_dev *pdev);
int hv_enable_pasid(struct pci_dev *pdev);
struct iommu_domain *hv_iommu_domain_alloc_sva(struct device *dev,
						 struct mm_struct *mm);
int hv_remove_dev_pasid(struct pci_dev *pdev, ioasid_t pasid);
#endif /* _HYPERV_SVA_H */
