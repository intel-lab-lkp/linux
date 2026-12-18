// SPDX-License-Identifier: GPL-2.0

/*
 * Hyper-V IOMMU driver.
 *
 * Copyright (C) 2026 Microsoft Corp.
 */
#define pr_fmt(fmt) "Hyper-V iommu: " fmt
#define dev_fmt(fmt) pr_fmt(fmt)

#include <linux/iommu.h>
#include <linux/pci.h>
#include <linux/mmu_notifier.h>
#include <linux/pci-ats.h>
#include <linux/generic_pt/iommu.h>

#include <asm/iommu.h>
#include <asm/hypervisor.h>
#include <asm/mshyperv.h>

#include "iommu.h"
#include "sva.h"

static int hv_flush_pasid_address_space(ioasid_t pasid)
{
	u64 status;
	unsigned long irq_flags;
	struct hv_input_flush_pasid_address_space *input;

	local_irq_save(irq_flags);
	input = *this_cpu_ptr(hyperv_pcpu_input_arg);
	memset(input, 0, sizeof(*input));

	input->full_pasid.pasid = pasid;
	input->full_pasid.pasid_space_id = HV_PASID_SPACE_ID_DEFAULT;

	status = hv_do_hypercall(HVCALL_FLUSH_PASID_ADDRESS_SPACE, input, NULL);
	local_irq_restore(irq_flags);

	BUG_ON(!hv_result_success(status));

	return hv_result_to_errno(status);
}

static int hv_flush_pasid_address_list(unsigned long start, unsigned long end, ioasid_t pasid)
{
	int va_n;
	u64 status;
	unsigned long irq_flags;
	struct hv_input_flush_pasid_address_list *input;

	local_irq_save(irq_flags);
	input = *this_cpu_ptr(hyperv_pcpu_input_arg);
	memset(input, 0, sizeof(*input));

	input->full_pasid.pasid = pasid;
	input->full_pasid.pasid_space_id = HV_PASID_SPACE_ID_DEFAULT;
	/*
	 * Like hyperv_flush_tlb_multi(), we might want to optimize to flush
	 * the entire address space if va_n exceeds the number of maximum pages
	 * we can flush in 1 rep hypercall, if needed for performance
	 */
	va_n = hv_fill_gva_list(input->va_list, 0, start, end);

	status = hv_do_rep_hypercall(HVCALL_FLUSH_PASID_ADDRESS_LIST, va_n, 0, input, NULL);
	local_irq_restore(irq_flags);

	BUG_ON(!hv_result_success(status));

	return hv_result_to_errno(status);
}

static int hv_set_pasid_address_space(ioasid_t pasid, pgd_t *pgd)
{
	u64 status;
	unsigned long irq_flags;
	struct hv_input_set_pasid_address_space *input;

	local_irq_save(irq_flags);
	input = *this_cpu_ptr(hyperv_pcpu_input_arg);
	memset(input, 0, sizeof(*input));

	input->partition_id = HV_PARTITION_ID_SELF;
	input->full_pasid.pasid = pasid;
	input->full_pasid.pasid_space_id = HV_PASID_SPACE_ID_DEFAULT;
#ifdef CONFIG_MITIGATION_PAGE_TABLE_ISOLATION
	if (boot_cpu_has(X86_FEATURE_PTI) && pgd)
		pgd = kernel_to_user_pgdp(pgd);
#endif
	if (pgd != NULL)
		input->address_space.as_uint64 = virt_to_phys(pgd);
	else
		input->address_space.as_uint64 = 0;
	input->address_space.x64.present = (pgd != NULL);

	status = hv_do_hypercall(HVCALL_SET_PASID_ADDRESS_SPACE, input, NULL);
	local_irq_restore(irq_flags);

	if (!hv_result_success(status))
		pr_err("%s: hypercall failed, status 0x%llx\n", __func__, status);

	return hv_result_to_errno(status);
}

static int hv_enable_this_pasid(struct pci_dev *pdev, ioasid_t pasid)
{
	int ret;
	u64 status;
	u32 prefix;
	unsigned long irq_flags;
	struct hv_input_enable_pasid *input;

	ret = hv_pci_lookup_dev_id(pci_domain_nr(pdev->bus), &prefix);
	if (ret)
		return ret;

	local_irq_save(irq_flags);
	input = *this_cpu_ptr(hyperv_pcpu_input_arg);
	memset(input, 0, sizeof(*input));

	input->partition_id = HV_PARTITION_ID_SELF;
	input->pasid = pasid;
	input->logical_device_id = (u64)prefix | PCI_FUNC(pdev->devfn);

	status = hv_do_hypercall(HVCALL_ENABLE_PASID, input, NULL);
	local_irq_restore(irq_flags);

	if (!hv_result_success(status))
		pr_err("%s: hypercall failed, status 0x%llx\n", __func__, status);

	return hv_result_to_errno(status);
}

static int hv_disable_this_pasid(struct pci_dev *pdev, ioasid_t pasid)
{
	int ret;
	u64 status;
	u32 prefix;
	unsigned long irq_flags;
	struct hv_input_disable_pasid *input;

	ret = hv_pci_lookup_dev_id(pci_domain_nr(pdev->bus), &prefix);
	if (ret)
		return ret;

	local_irq_save(irq_flags);
	input = *this_cpu_ptr(hyperv_pcpu_input_arg);
	memset(input, 0, sizeof(*input));

	input->partition_id = HV_PARTITION_ID_SELF;
	input->pasid = pasid;
	input->logical_device_id = (u64)prefix | PCI_FUNC(pdev->devfn);

	status = hv_do_hypercall(HVCALL_DISABLE_PASID, input, NULL);
	local_irq_restore(irq_flags);

	if (!hv_result_success(status))
		pr_err("%s: hypercall failed, status 0x%llx\n", __func__, status);

	return hv_result_to_errno(status);
}

int hv_remove_dev_pasid(struct pci_dev *pdev, ioasid_t pasid)
{
	hv_flush_pasid_address_space(pasid);

	return hv_disable_this_pasid(pdev, pasid);
}

static int hv_iommu_set_dev_pasid(struct iommu_domain *domain, struct device *dev,
			ioasid_t pasid, struct iommu_domain *old)
{
	if (!dev_is_pci(dev))
		return -EINVAL;

	int ret;
	struct pasid_dev_data *pasid_dev_data;
	struct pci_dev *pdev = to_pci_dev(dev);
	struct hv_iommu_domain *hv_domain = to_hv_iommu_domain(domain);

	if (old) {
		ret = hv_remove_dev_pasid(pdev, pasid);
		if (ret)
			return ret;
	}

	ret = hv_set_pasid_address_space(pasid, domain->mm->pgd);
	if (ret)
		return ret;

	ret = hv_enable_this_pasid(pdev, pasid);
	if (ret)
		goto remove_pasid;

	pasid_dev_data = kzalloc_obj(*pasid_dev_data);
	if (!pasid_dev_data) {
		ret = -ENOMEM;
		goto remove_pasid;
	}

	pasid_dev_data->pasid = pasid;
	pasid_dev_data->dev = dev;
	list_add(&pasid_dev_data->list, &hv_domain->pasid_dev_list);

	return 0;

remove_pasid:
	hv_remove_dev_pasid(pdev, pasid);
	return ret;
}

static int hv_create_pasid_space(struct hv_iommu_dev *hv_iommu)
{
	u64 status;
	unsigned long irq_flags;
	struct hv_input_create_pasid_space *input;

	raw_spin_lock_irqsave(&hv_iommu->pasid_space_lock, irq_flags);
	if (hv_iommu->pasid_space_allocated) {
		raw_spin_unlock_irqrestore(&hv_iommu->pasid_space_lock, irq_flags);
		return 0;
	}

	input = *this_cpu_ptr(hyperv_pcpu_input_arg);
	memset(input, 0, sizeof(*input));

	input->partition_id = HV_PARTITION_ID_SELF;
	input->pasid_space_id = HV_PASID_SPACE_ID_DEFAULT;
	input->pasid_count = 1UL << hv_iommu->max_pasid_width;

	if (hv_iommu_5lvl_supported(hv_iommu->cap))
		input->flags |= HV_PASID_SPACE_LA57;

	status = hv_do_hypercall(HVCALL_CREATE_PASID_SPACE, input, NULL);
	if (hv_result_success(status))
		hv_iommu->pasid_space_allocated = true;
	else
		pr_err("Failed to create pasid space: 0x%llx\n", status);

	raw_spin_unlock_irqrestore(&hv_iommu->pasid_space_lock, irq_flags);

	return hv_result_to_errno(status);
}

static int hv_delete_pasid_space(struct hv_iommu_dev *hv_iommu)
{
	u64 status;
	unsigned long irq_flags;
	struct hv_input_delete_pasid_space *input;

	raw_spin_lock_irqsave(&hv_iommu->pasid_space_lock, irq_flags);

	input = *this_cpu_ptr(hyperv_pcpu_input_arg);
	memset(input, 0, sizeof(*input));

	input->partition_id = HV_PARTITION_ID_SELF;
	input->pasid_space_id = HV_PASID_SPACE_ID_DEFAULT;

	status = hv_do_hypercall(HVCALL_DELETE_PASID_SPACE, input, NULL);
	if (hv_result_success(status))
		hv_iommu->pasid_space_allocated = false;
	else
		pr_err("Failed to delete pasid space: 0x%llx\n", status);

	raw_spin_unlock_irqrestore(&hv_iommu->pasid_space_lock, irq_flags);

	return hv_result_to_errno(status);
}

static int hv_attach_to_pasid_space(struct pci_dev *pdev)
{
	int ret;
	u64 status;
	u32 prefix;
	unsigned long irq_flags;
	struct hv_input_attach_pasid_space *input;

	ret = hv_pci_lookup_dev_id(pci_domain_nr(pdev->bus), &prefix);
	if (ret)
		return ret;

	local_irq_save(irq_flags);
	input = *this_cpu_ptr(hyperv_pcpu_input_arg);
	memset(input, 0, sizeof(*input));

	input->partition_id = HV_PARTITION_ID_SELF;
	input->logical_device_id = (u64)prefix | PCI_FUNC(pdev->devfn);
	input->pasid_space_id = HV_PASID_SPACE_ID_DEFAULT;

	status = hv_do_hypercall(HVCALL_ATTACH_PASID_SPACE, input, NULL);
	local_irq_restore(irq_flags);

	if (!hv_result_success(status))
		pr_err("%s: hypercall failed, status 0x%llx\n", __func__, status);

	return hv_result_to_errno(status);
}

static int hv_detach_from_pasid_space(struct pci_dev *pdev)
{
	int ret;
	u64 status;
	u32 prefix;
	unsigned long irq_flags;
	struct hv_input_detach_pasid_space *input;

	ret = hv_pci_lookup_dev_id(pci_domain_nr(pdev->bus), &prefix);
	if (ret)
		return ret;

	local_irq_save(irq_flags);
	input = *this_cpu_ptr(hyperv_pcpu_input_arg);
	memset(input, 0, sizeof(*input));

	input->partition_id = HV_PARTITION_ID_SELF;
	input->logical_device_id = (u64)prefix | PCI_FUNC(pdev->devfn);

	status = hv_do_hypercall(HVCALL_DETACH_PASID_SPACE, input, NULL);
	local_irq_restore(irq_flags);

	if (!hv_result_success(status))
		pr_err("%s: hypercall failed, status 0x%llx\n", __func__, status);

	return hv_result_to_errno(status);
}

int hv_disable_pasid(struct pci_dev *pdev)
{
	if (!pdev->pasid_enabled)
		return 0;

	pci_disable_pasid(pdev);

	return hv_detach_from_pasid_space(pdev);
}

int hv_enable_pasid(struct pci_dev *pdev)
{
	int ret, features, num_pasids;

	features = pci_pasid_features(pdev);
	if (features < 0) {
		/* No pasid features for this device */
		return 0;
	}

	num_pasids = pci_max_pasids(pdev);
	if (num_pasids <= 0)
		return num_pasids;

	ret = pci_enable_pasid(pdev, features);
	if (ret) {
		dev_err(&pdev->dev, "Failed to enable PASID\n");
		return ret;
	}

	return hv_attach_to_pasid_space(pdev);
}

static void hv_iommu_mm_arch_invalidate_secondary_tlbs(struct mmu_notifier *mn,
						struct mm_struct *mm,
						unsigned long start,
						unsigned long end)
{
	ioasid_t pasid = mm->iommu_mm->pasid;

	if (start == 0 && end == ULONG_MAX) {
		hv_flush_pasid_address_space(pasid);
		return;
	}

	/*
	 * The mm_types defines vm_end as the first byte after the end address,
	 * different from IOMMU subsystem using the last address of an address
	 * range. So do a simple translation here by calculating size correctly.
	 */
	hv_flush_pasid_address_list(start, end - 1, pasid);
}

#define for_each_hvdom_dev_safe(dev_data, next, hv_domain) \
	list_for_each_entry_safe((dev_data), (next), &hv_domain->pasid_dev_list, list)

static void hv_iommu_mm_release(struct mmu_notifier *mn, struct mm_struct *mm)
{
	ioasid_t pasid = mm->iommu_mm->pasid;
	struct pasid_dev_data *pasid_dev_data, *next;
	struct hv_iommu_domain *hv_domain =
		container_of(mn, struct hv_iommu_domain, mmu_notifier);

	hv_flush_pasid_address_space(pasid);

	for_each_hvdom_dev_safe(pasid_dev_data, next, hv_domain)
		hv_disable_this_pasid(to_pci_dev(pasid_dev_data->dev), pasid);
}

static const struct mmu_notifier_ops hv_iommu_mmu_notifier_ops = {
	.arch_invalidate_secondary_tlbs	= hv_iommu_mm_arch_invalidate_secondary_tlbs,
	.release			= hv_iommu_mm_release,
};

static void hv_iommu_sva_domain_free(struct iommu_domain *domain)
{
	struct hv_iommu_domain *hv_domain = to_hv_iommu_domain(domain);

	if (hv_domain->mmu_notifier.ops)
		mmu_notifier_unregister(&hv_domain->mmu_notifier, domain->mm);
}

static const struct iommu_domain_ops hv_sva_domain_ops = {
	.set_dev_pasid	= hv_iommu_set_dev_pasid,
	.free		= hv_iommu_sva_domain_free,
};

struct iommu_domain *hv_iommu_domain_alloc_sva(struct device *dev,
						 struct mm_struct *mm)
{
	int ret;
	struct hv_iommu_domain *hv_domain;

	hv_domain = kzalloc_obj(*hv_domain);
	if (!hv_domain)
		return ERR_PTR(-ENOMEM);

	hv_domain->domain.ops = &hv_sva_domain_ops;
	hv_domain->hv_iommu = hv_iommu_device;
	hv_domain->mmu_notifier.ops = &hv_iommu_mmu_notifier_ops;
	INIT_LIST_HEAD(&hv_domain->pasid_dev_list);

	ret = mmu_notifier_register(&hv_domain->mmu_notifier, mm);
	if (ret)
		goto out_free;

	return &hv_domain->domain;

out_free:
	kfree(hv_domain);
	return ERR_PTR(ret);
}

int __init hv_init_sva(struct hv_iommu_dev *hv_iommu)
{
	if (!hv_iommu_pasid_supported(hv_iommu->cap))
		return 0;

	return hv_create_pasid_space(hv_iommu);
}

int __init hv_deinit_sva(struct hv_iommu_dev *hv_iommu)
{
	if (!hv_iommu_pasid_supported(hv_iommu->cap))
		return 0;

	return hv_delete_pasid_space(hv_iommu);
}

