// SPDX-License-Identifier: GPL-2.0-only
/*
 * Hardware-assisted stage-2 dirty tracking support.
 *
 * Copyright (C) 2026 Huawei Technologies Co., Ltd
 * Author: Tian Zheng <zhengtian10@huawei.com>
 */

#include <asm/kvm_dirty_bit.h>
#include <asm/kvm_mmu.h>
#include <asm/sysreg.h>
#include <linux/gfp.h>
#include <linux/kconfig.h>
#include <linux/log2.h>
#include <linux/mm.h>

int kvm_arm_vcpu_alloc_hdbss(struct kvm_vcpu *vcpu)
{
	struct page *hdbss_pg;
	u32 size;
	unsigned int buddy_order;
	u32 sz_encoded;

	if (vcpu->arch.hdbss.hdbss_pg || !system_supports_hdbss())
		return 0;

	size = vcpu->kvm->arch.hdbss_buffer_size;

	buddy_order = get_order(size);
	sz_encoded = ilog2(size) - 12;

	hdbss_pg = alloc_pages(GFP_KERNEL_ACCOUNT | __GFP_ZERO, buddy_order);
	if (!hdbss_pg)
		return -ENOMEM;

	vcpu->arch.hdbss.hdbssbr_el2 = HDBSSBR_EL2(page_to_phys(hdbss_pg), sz_encoded);
	vcpu->arch.hdbss.hdbssprod_el2 = vcpu->kvm->arch.hdbss_prod_offset;
	vcpu->arch.hdbss.buddy_order = buddy_order;
	/* Publish the buffer last: lockless readers gate on hdbss_pg. */
	WRITE_ONCE(vcpu->arch.hdbss.hdbss_pg, hdbss_pg);

	return 0;
}

/*
 * Free a vCPU's HDBSS buffer. The owning vCPU's reload path frees it on
 * disable or after a failed enable; vCPU teardown is the only other caller,
 * once the vCPU no longer runs. Must not be called while the vCPU may be
 * running on another CPU.
 */
void kvm_arm_vcpu_free_hdbss(struct kvm_vcpu *vcpu)
{
	struct page *pg = READ_ONCE(vcpu->arch.hdbss.hdbss_pg);
	unsigned int order = vcpu->arch.hdbss.buddy_order;

	if (!pg)
		return;

	WRITE_ONCE(vcpu->arch.hdbss.hdbss_pg, NULL);
	vcpu->arch.hdbss.hdbssbr_el2 = 0;
	vcpu->arch.hdbss.hdbssprod_el2 = 0;
	__free_pages(pg, order);
}

void kvm_flush_hdbss_buffer(struct kvm_vcpu *vcpu)
{
	int idx, curr_idx;
	u64 prod;
	u64 *hdbss_buf;
	struct page *pg;
	struct kvm *kvm = vcpu->kvm;
	int srcu_idx;

	/*
	 * Gate on the hardware state, not the shared VTCR. A concurrent
	 * mode-disable can clear the VTCR field while the hardware is
	 * still recording, and a flush gated on the mode would skip
	 * those entries.
	 */
	if (!system_supports_hdbss())
		return;

	pg = READ_ONCE(vcpu->arch.hdbss.hdbss_pg);
	if (!pg)
		return;

	prod = read_sysreg_s(SYS_HDBSSPROD_EL2);
	curr_idx = HDBSSPROD_IDX(prod);

	if (curr_idx == kvm->arch.hdbss_prod_offset)
		return;

	hdbss_buf = page_address(pg);

	/* Entries live at [offset, curr_idx). */
	/* kvm_vcpu_mark_page_dirty() resolves the memslot under SRCU. */
	srcu_idx = srcu_read_lock(&kvm->srcu);
	for (idx = kvm->arch.hdbss_prod_offset; idx < curr_idx; idx++) {
		u64 gpa;

		gpa = hdbss_buf[idx];
		if (!(gpa & HDBSS_ENTRY_VALID))
			continue;

		gpa &= HDBSS_ENTRY_IPA;
		kvm_vcpu_mark_page_dirty(vcpu, gpa >> PAGE_SHIFT);
	}
	srcu_read_unlock(&kvm->srcu, srcu_idx);

	prod = (prod & ~HDBSSPROD_EL2_INDEX_MASK) |
	       kvm->arch.hdbss_prod_offset;
	write_sysreg_s(prod, SYS_HDBSSPROD_EL2);
	vcpu->arch.hdbss.hdbssprod_el2 = prod;
	isb();
}

int kvm_handle_hdbss_fault(struct kvm_vcpu *vcpu)
{
	u64 prod;
	u64 fsc;

	if (WARN_ON_ONCE(!system_supports_hdbss()))
		return -EFAULT;

	prod = read_sysreg_s(SYS_HDBSSPROD_EL2);
	fsc = FIELD_GET(HDBSSPROD_EL2_FSC_MASK, prod);

	if (fsc == HDBSSPROD_EL2_FSC_OK)
		/* Buffer full: the exit path drained it before handle_exit. */
		return 1;

	WARN_ONCE(fsc != HDBSSPROD_EL2_FSC_ExternalAbort &&
		  fsc != HDBSSPROD_EL2_FSC_GPF,
		  "Unexpected HDBSS fault type, FSC: 0x%llx (prod=0x%llx, vcpu=%d)\n",
		  fsc, prod, vcpu->vcpu_id);

	/* Clear FSC so hardware dirty state updates can resume. */
	write_sysreg_s(prod & ~HDBSSPROD_EL2_FSC_MASK, SYS_HDBSSPROD_EL2);
	return -EFAULT;
}

void kvm_arch_update_hdbss_buffer_size(struct kvm *kvm)
{
	unsigned long usable_entries;

	if (!system_supports_hdbss())
		return;

	if (!kvm->dirty_ring_size)
		return;

	/*
	 * Half the ring's entries, rounded down to keep the size a
	 * power of two for the HDBSSBR_EL2.SZ encoding.
	 */
	usable_entries = rounddown_pow_of_two(kvm->dirty_ring_size /
					      (2 * sizeof(struct kvm_dirty_gfn)));

	kvm->arch.hdbss_buffer_size =
		clamp(usable_entries * sizeof(u64), KVM_ARM_HDBSS_MIN_SIZE,
		      KVM_ARM_HDBSS_MAX_SIZE);

	/*
	 * A small ring can reserve fewer entries than the 4KB minimum
	 * buffer (512 entries), so start the producer at an offset and
	 * keep the usable range equal to the reservation.
	 */
	kvm->arch.hdbss_prod_offset =
		kvm->arch.hdbss_buffer_size / sizeof(u64) - usable_entries;
}
