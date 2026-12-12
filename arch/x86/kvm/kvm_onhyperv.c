// SPDX-License-Identifier: GPL-2.0-only
/*
 * KVM L1 hypervisor optimizations on Hyper-V.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/kvm_host.h>
#include <asm/mshyperv.h>

#include "hyperv.h"
#include "kvm_onhyperv.h"
#include "mmu/mmu_internal.h"
#include "mmu/spte.h"

struct kvm_hv_tlb_range {
	u64 start_gfn;
	u64 pages;
};

static int kvm_fill_hv_flush_list_func(struct hv_guest_mapping_flush_list *flush,
		void *data)
{
	struct kvm_hv_tlb_range *range = data;

	return hyperv_fill_flush_guest_mapping_list(flush, range->start_gfn,
			range->pages);
}

static inline int hv_remote_flush_root_tdp(hpa_t root_tdp,
					   struct kvm_hv_tlb_range *range)
{
	if (range)
		return hyperv_flush_guest_mapping_range(root_tdp,
				kvm_fill_hv_flush_list_func, (void *)range);
	else
		return hyperv_flush_guest_mapping(root_tdp);
}

static int __hv_flush_remote_tlbs_range(struct kvm *kvm,
					struct kvm_hv_tlb_range *range)
{
	struct kvm_arch *kvm_arch = &kvm->arch;
	struct kvm_mmu_page *sp;
	struct kvm_mmu *mmu;
	int ret = 0;

	spin_lock(&kvm_arch->hv_root_tdp_lock);

	/*
	 * Flush every active or cached TDP root. Indirect roots (shadow
	 * EPT/NPT for L2) are indexed by L2 GPA rather than L1 GFN, so flush
	 * their entire address space.
	 */
	hlist_for_each_entry(sp, &kvm_arch->hv_tdp_roots, hv_root_link) {
		ret = hv_remote_flush_root_tdp(__pa(sp->spt),
					       sp->role.direct ? range : NULL);
		if (ret)
			goto out;
	}

	hlist_for_each_entry(mmu, &kvm_arch->hv_special_roots, hv_root_link) {
		ret = hv_remote_flush_root_tdp(mmu->hv_root_tdp,
					       mmu->hv_root_direct ? range : NULL);
		if (ret)
			goto out;
	}

out:
	spin_unlock(&kvm_arch->hv_root_tdp_lock);
	return ret;
}

int hv_flush_remote_tlbs_range(struct kvm *kvm, gfn_t start_gfn, gfn_t nr_pages)
{
	struct kvm_hv_tlb_range range = {
		.start_gfn = start_gfn,
		.pages = nr_pages,
	};

	/*
	 * Fall back to a full flush up front when the range cannot fit in a
	 * single HvCallFlushGuestPhysicalAddressList call, avoiding flushing
	 * indirect roots twice if a later direct root returns -ENOSPC.
	 */
	if (nr_pages > (u64)HV_MAX_FLUSH_REP_COUNT * HV_MAX_FLUSH_PAGES)
		return __hv_flush_remote_tlbs_range(kvm, NULL);

	return __hv_flush_remote_tlbs_range(kvm, &range);
}
EXPORT_SYMBOL_FOR_KVM_INTERNAL(hv_flush_remote_tlbs_range);

int hv_flush_remote_tlbs(struct kvm *kvm)
{
	return __hv_flush_remote_tlbs_range(kvm, NULL);
}
EXPORT_SYMBOL_FOR_KVM_INTERNAL(hv_flush_remote_tlbs);

void hv_track_root_tdp(struct kvm_vcpu *vcpu, hpa_t root_tdp)
{
	struct kvm_arch *kvm_arch = &vcpu->kvm->arch;
	struct kvm_mmu_page *sp;
	struct kvm_mmu *mmu;

	if (kvm_x86_ops.flush_remote_tlbs != hv_flush_remote_tlbs)
		return;

	if (!VALID_PAGE(root_tdp) || kvm_mmu_is_dummy_root(root_tdp))
		return;

	sp = root_to_sp(root_tdp);
	if (likely(sp)) {
		if (!hlist_unhashed_lockless(&sp->hv_root_link))
			return;

		spin_lock(&kvm_arch->hv_root_tdp_lock);
		if (hlist_unhashed(&sp->hv_root_link))
			hlist_add_head(&sp->hv_root_link,
				       &kvm_arch->hv_tdp_roots);
		spin_unlock(&kvm_arch->hv_root_tdp_lock);
		return;
	}

	mmu = vcpu->arch.mmu;
	if (!hlist_unhashed_lockless(&mmu->hv_root_link) &&
	    READ_ONCE(mmu->hv_root_tdp) == root_tdp &&
	    READ_ONCE(mmu->hv_root_direct) == mmu->root_role.direct)
		return;

	spin_lock(&kvm_arch->hv_root_tdp_lock);
	WRITE_ONCE(mmu->hv_root_tdp, root_tdp);
	WRITE_ONCE(mmu->hv_root_direct, mmu->root_role.direct);
	if (hlist_unhashed(&mmu->hv_root_link))
		hlist_add_head(&mmu->hv_root_link,
			       &kvm_arch->hv_special_roots);
	spin_unlock(&kvm_arch->hv_root_tdp_lock);
}
EXPORT_SYMBOL_FOR_KVM_INTERNAL(hv_track_root_tdp);

/*
 * Callers must guarantee no concurrent hv_track_root_tdp() on the same node
 * (tdp_mmu_root_count == 0, sp->root_count == 0 under write_lock(&mmu_lock),
 * or per-vCPU mmu), so hlist_del_init()'s INIT_HLIST_NODE() cannot race with
 * hlist_unhashed_lockless().
 */
static void __hv_untrack_root_tdp(struct kvm *kvm,
				  struct hlist_node *hv_root_link)
{
	if (hlist_unhashed_lockless(hv_root_link))
		return;

	spin_lock(&kvm->arch.hv_root_tdp_lock);
	hlist_del_init(hv_root_link);
	spin_unlock(&kvm->arch.hv_root_tdp_lock);
}

void hv_untrack_root_tdp(struct kvm *kvm, struct kvm_mmu_page *sp)
{
	__hv_untrack_root_tdp(kvm, &sp->hv_root_link);
}

void hv_untrack_special_root_tdp(struct kvm *kvm, struct kvm_mmu *mmu)
{
	__hv_untrack_root_tdp(kvm, &mmu->hv_root_link);
}
