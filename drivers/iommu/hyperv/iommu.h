/* SPDX-License-Identifier: GPL-2.0 */

/*
 * Hyper-V IOMMU driver.
 *
 * Copyright (C) 2024-2026, Microsoft, Inc.
 *
 */

#ifndef _HYPERV_IOMMU_H
#define _HYPERV_IOMMU_H

struct hv_iommu_dev {
	struct iommu_device iommu;
	struct ida domain_ids;

	/* Device configuration */
	u8  max_iova_width;
	u8  max_pasid_width;
	u64 cap;
	u64 pgsize_bitmap;

	u64 first_domain;
	u64 last_domain;

	raw_spinlock_t pasid_space_lock;
	bool pasid_space_allocated; /* protected by pasid_space_lock */
};

struct hv_iommu_domain {
	union {
		struct iommu_domain    domain;
		struct pt_iommu        pt_iommu;
		struct pt_iommu_x86_64 pt_iommu_x86_64;
	};
	struct hv_iommu_dev *hv_iommu;
	struct hv_input_device_domain device_domain;
	u64		pgsize_bitmap;

	/* SVA domains */
	struct mmu_notifier mmu_notifier;
	/* List of PASID-capable devices in this domain */
	struct list_head pasid_dev_list;
};

PT_IOMMU_CHECK_DOMAIN(struct hv_iommu_domain, pt_iommu, domain);
PT_IOMMU_CHECK_DOMAIN(struct hv_iommu_domain, pt_iommu_x86_64.iommu, domain);

#define to_hv_iommu_domain(d) \
	container_of(d, struct hv_iommu_domain, domain)

static inline bool hv_iommu_present(u64 cap)
{
	return cap & HV_IOMMU_CAP_PRESENT;
}

static inline bool hv_iommu_s1_domain_supported(u64 cap)
{
	return cap & HV_IOMMU_CAP_S1;
}

static inline bool hv_iommu_5lvl_supported(u64 cap)
{
	return cap & HV_IOMMU_CAP_S1_5LVL;
}

static inline bool hv_iommu_ats_supported(u64 cap)
{
	return cap & HV_IOMMU_CAP_ATS;
}

static inline bool hv_iommu_pasid_supported(u64 cap)
{
	return cap & HV_IOMMU_CAP_PASID;
}

#endif /* _HYPERV_IOMMU_H */
