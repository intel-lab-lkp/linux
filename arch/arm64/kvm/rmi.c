// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2023-2026 ARM Ltd.
 */

#include <linux/arm-rmi-cmds.h>
#include <linux/kvm_host.h>

#include <asm/kvm_emulate.h>
#include <asm/kvm_mmu.h>
#include <asm/kvm_pgtable.h>
#include <asm/virt.h>

u32 kvm_rmm_ipa_limit(void)
{
	return u64_get_bits(rmi_feat_reg(0), RMI_FEATURE_REGISTER_0_S2SZ);
}

static void free_rtt(phys_addr_t phys)
{
	kvm_account_pgtable_pages(phys_to_virt(phys), -1);
	if (rmi_free_delegated_page(phys))
		kvm_account_pgtable_pages(phys_to_virt(phys), 1);
}

/*
 * realm_rtt_destroy - Destroy an RTT at @level for @addr.
 *
 * Returns - Result of the RMI_RTT_DESTROY call, and:
 * @rtt_granule:	RTT granule, if the RTT was destroyed.
 * @next_addr:		IPA corresponding to the next possible valid entry we
 *			can target
 */
static long realm_rtt_destroy(struct realm *realm, unsigned long addr,
			      int level, phys_addr_t *rtt_granule,
			      unsigned long *next_addr)
{
	unsigned long out_rtt;
	long ret;

	ret = rmi_rtt_destroy(realm->rd_phys, addr, level,
			      &out_rtt, next_addr);

	if (ret == RMI_SUCCESS)
		*rtt_granule = out_rtt;

	return ret;
}

static int realm_destroy_rtt_level(struct realm *realm, int level,
				   unsigned long start, unsigned long end)
{
	ssize_t map_size;
	unsigned long addr, next_addr;

	if (WARN_ON(level > KVM_PGTABLE_LAST_LEVEL))
		return -EINVAL;

	map_size = kvm_granule_size(level - 1);
	if (WARN_ON(!IS_ALIGNED(start, map_size)))
		return -EINVAL;

	for (addr = start; addr < end; addr = next_addr) {
		phys_addr_t rtt_granule;
		long ret;
		unsigned long align_addr = ALIGN(addr, map_size);

		next_addr = ALIGN(addr + 1, map_size);

		if (next_addr > end || align_addr != addr) {
			/*
			 * The target range is smaller than what this level
			 * covers, recurse deeper.
			 */
			ret = realm_destroy_rtt_level(realm,
						      level + 1,
						      addr,
						      min(next_addr, end));
			if (ret)
				return ret;
			continue;
		}

		ret = realm_rtt_destroy(realm, addr, level,
					&rtt_granule, &next_addr);
		if (ret < 0)
			return ret;

		switch (RMI_RESULT_STATUS(ret)) {
		case RMI_SUCCESS:
			free_rtt(rtt_granule);
			break;
		case RMI_ERROR_RTT:
			if (next_addr > addr) {
				/* Missing RTT, skip */
				break;
			}
			/*
			 * We destroy the RTT range for the full IPA
			 * space, after everything is unmapped. Also we
			 * descend down only if we cannot destroy a
			 * top level RTT. Thus RMM must be able to walk
			 * to the requested level. e.g., a block mapping
			 * exists at L1 or L2.
			 */
			if (WARN_ON(RMI_RESULT_DATA_LEVEL(ret) != level))
				return -EBUSY;
			if (WARN_ON(level == KVM_PGTABLE_LAST_LEVEL))
				return -EBUSY;

			/*
			 * The table has active entries in it, recurse deeper
			 * and destroy the RTTs.
			 */
			next_addr = ALIGN(addr + 1, map_size);
			ret = realm_destroy_rtt_level(realm,
						      level + 1,
						      addr,
						      next_addr);
			if (ret)
				return ret;
			/*
			 * Now that the child RTTs are destroyed,
			 * retry at this level.
			 */
			next_addr = addr;
			break;
		default:
			WARN_ON(1);
			return -ENXIO;
		}
	}

	return 0;
}

static int realm_destroy_rtt_range(struct realm *realm,
				   unsigned long start, unsigned long end)
{
	/*
	 * Root level RTTs can only be destroyed after the RD is destroyed. So
	 * destroy everything below the root level
	 */
	return realm_destroy_rtt_level(realm, realm->start_level + 1,
				       start, end);
}

static int realm_destroy_rtts(struct kvm *kvm)
{
	struct realm *realm = &kvm->arch.realm;
	unsigned int ia_bits = realm->ia_bits;

	lockdep_assert_held(&kvm->arch.config_lock);

	return realm_destroy_rtt_range(realm, 0, (1UL << ia_bits));
}

void kvm_realm_unmap_stage2_all(struct kvm *kvm)
{
	struct realm *realm = &kvm->arch.realm;

	lockdep_assert_held(&kvm->arch.config_lock);

	if (realm->stage2_unmapped)
		return;

	write_lock(&kvm->mmu_lock);
	kvm_stage2_unmap_range(&kvm->arch.mmu, 0,
			       BIT(realm->ia_bits - 1), true);
	write_unlock(&kvm->mmu_lock);

	realm->stage2_unmapped = true;
}

void kvm_destroy_realm(struct kvm *kvm)
{
	struct realm *realm = &kvm->arch.realm;
	size_t pgd_size = kvm_pgtable_stage2_pgd_size(kvm->arch.mmu.vtcr);

	/*
	 * Serialize final Realm destruction with Realm creation and stage-2 unmapping,
	 * which also access Realm state under config_lock.
	 */
	mutex_lock(&kvm->arch.config_lock);

	if (!kvm_realm_is_created(kvm))
		goto out_free_sro;

	kvm_set_realm_state(kvm, REALM_STATE_DYING);

	/*
	 * REALM_DESTROY requires the realm to be non-live: all RECs must have
	 * been destroyed and the root RTTs must be empty. Unmap the IPA space
	 * and destroy any non-root RTTs before tearing down the RD. The root
	 * RTT pages are still owned by the RMM at this point, so keep the KVM
	 * pgtable alive until after REALM_DESTROY and undelegation.
	 */
	kvm_realm_unmap_stage2_all(kvm);

	if (realm->rd_phys) {
		phys_addr_t rd_phys = realm->rd_phys;

		if (WARN_ON(rmi_realm_terminate(rd_phys, realm->sro)))
			goto out_free_sro;

		if (WARN_ON(realm_destroy_rtts(kvm)))
			goto out_free_sro;

		if (WARN_ON(rmi_realm_destroy(rd_phys, realm->sro)))
			goto out_free_sro;
		rmi_free_delegated_page(rd_phys);
		realm->rd_phys = 0;
	}

	if (WARN_ON(rmi_undelegate_range(kvm->arch.mmu.pgd_phys,
					 pgd_size)))
		goto out_free_sro;

	kvm_set_realm_state(kvm, REALM_STATE_DEAD);

	/* Now that the realm is destroyed, free the entry-level RTTs. */
	kvm_free_stage2_pgd(&kvm->arch.mmu);

out_free_sro:
	kfree(realm->sro);
	realm->sro = NULL;
	mutex_unlock(&kvm->arch.config_lock);
}

int kvm_init_realm(struct kvm *kvm)
{
	struct realm *realm = &kvm->arch.realm;

	realm->ia_bits = VTCR_EL2_IPA(kvm->arch.mmu.vtcr);
	realm->start_level = 4 - VTCR_EL2_LVLS(kvm->arch.mmu.vtcr);
	realm->sro = kmalloc_obj(*realm->sro);
	if (!realm->sro)
		return -ENOMEM;

	return 0;
}
