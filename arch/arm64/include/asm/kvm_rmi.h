/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2023-2026 ARM Ltd.
 */

#ifndef __ASM_KVM_RMI_H
#define __ASM_KVM_RMI_H

#include <asm/kvm_pgtable.h>
#include <linux/arm-smccc-rmi.h>
#include <linux/kvm.h>

/**
 * enum realm_state - State of a Realm
 *
 * REALM_STATE_NEW and REALM_STATE_ACTIVE mirror the RMM's Realm lifecycle
 * states. REALM_STATE_NONE, REALM_STATE_DYING and REALM_STATE_DEAD are
 * KVM-internal states. KVM does not track REALM_SYSTEM_OFF or REALM_ZOMBIE
 * separately as they naturally lead to teardown.
 */
enum realm_state {
	/**
	 * @REALM_STATE_NONE:
	 *      Realm has not yet been created. rmi_realm_create() has not
	 *      yet been called.
	 */
	REALM_STATE_NONE,
	/**
	 * @REALM_STATE_NEW:
	 *      Realm is under construction, Realm Descriptor has been created,
	 *      but it is not yet activated. Memory may be populated.
	 */
	REALM_STATE_NEW,
	/**
	 * @REALM_STATE_ACTIVE:
	 *      Realm has been created and is eligible for execution with
	 *      rmi_rec_enter(). Memory may no longer be populated with known
	 *	contents.
	 */
	REALM_STATE_ACTIVE,
	/**
	 * @REALM_STATE_DYING:
	 *      Realm teardown is in progress or stopped after an RMI error.
	 */
	REALM_STATE_DYING,
	/**
	 * @REALM_STATE_DEAD:
	 *      Realm is unavailable for use. Set during activation so a failure
	 *      cannot be retried, and after root RTT undelegation during teardown.
	 *      It does not guarantee that all delegated pages were reclaimed.
	 */
	REALM_STATE_DEAD,
};

/**
 * struct realm - Additional per VM data for a Realm
 *
 * @rd_phys: Physical address of the RMM-managed Realm Descriptor (RD) granule
 * @sro: Preallocated SRO state context for Realm MMU operations
 * @state: The lifetime state machine for the realm
 * @ia_bits: Number of valid Input Address bits in the IPA
 * @start_level: Starting level of the Realm Translation Table
 * @stage2_unmapped: The Realm's protected stage-2 mappings have been removed
 */
struct realm {
	phys_addr_t rd_phys;
	/*
	 * Reused by RTT map/unmap SRO commands. Those commands are only issued
	 * from Realm stage-2 map/unmap paths while kvm->mmu_lock is held for
	 * write, including Realm fault handling where kvm_fault_lock() takes
	 * the write side, so concurrent use is serialized.
	 */
	struct rmi_sro_state *sro;
	enum realm_state state;
	unsigned int ia_bits;
	int start_level;
	bool stage2_unmapped;
};

u32 kvm_rmm_ipa_limit(void);

int kvm_init_realm(struct kvm *kvm);
void kvm_destroy_realm(struct kvm *kvm);
void kvm_realm_unmap_stage2_all(struct kvm *kvm);

enum kvm_gfn_range_filter;

void kvm_realm_unmap_range_filter(struct kvm *kvm,
				  unsigned long ipa,
				  unsigned long size,
				  bool may_block,
				  enum kvm_gfn_range_filter attr_filter);

/* mapped_top is the first IPA beyond the prefix installed by this call. */
int realm_map_ipa(struct kvm *kvm, phys_addr_t ipa,
		  kvm_pfn_t pfn, unsigned long map_size,
		  enum kvm_pgtable_prot prot,
		  struct kvm_mmu_memory_cache *memcache,
		  phys_addr_t *mapped_top);

static inline bool kvm_realm_is_private_address(struct realm *realm,
						unsigned long addr)
{
	return !(addr & BIT(realm->ia_bits - 1));
}

#endif /* __ASM_KVM_RMI_H */
