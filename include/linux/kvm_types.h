/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef __KVM_TYPES_H__
#define __KVM_TYPES_H__

#include <linux/bits.h>
#include <linux/export.h>
#include <linux/types.h>
#include <asm/kvm_types.h>

#ifdef KVM_SUB_MODULES
#define EXPORT_SYMBOL_FOR_KVM_INTERNAL(symbol) \
	EXPORT_SYMBOL_FOR_MODULES(symbol, __stringify(KVM_SUB_MODULES))
#define EXPORT_SYMBOL_FOR_KVM(symbol) \
	EXPORT_SYMBOL_FOR_MODULES(symbol, "kvm," __stringify(KVM_SUB_MODULES))
#else
#define EXPORT_SYMBOL_FOR_KVM_INTERNAL(symbol)
/*
 * Allow architectures to provide a custom EXPORT_SYMBOL_FOR_KVM, but only
 * if there are no submodules, e.g. to allow suppressing exports if KVM=m, but
 * kvm.ko won't actually be built (due to lack of at least one submodule).
 */
#ifndef EXPORT_SYMBOL_FOR_KVM
#if IS_MODULE(CONFIG_KVM)
#define EXPORT_SYMBOL_FOR_KVM(symbol) EXPORT_SYMBOL_FOR_MODULES(symbol, "kvm")
#else
#define EXPORT_SYMBOL_FOR_KVM(symbol)
#endif /* IS_MODULE(CONFIG_KVM) */
#endif /* EXPORT_SYMBOL_FOR_KVM */
#endif

#ifndef __ASSEMBLER__

#include <linux/mutex.h>
#include <linux/spinlock_types.h>

struct kvm;
struct kvm_async_pf;
struct kvm_device_ops;
struct kvm_gfn_range;
struct kvm_interrupt;
struct kvm_irq_routing_table;
struct kvm_memory_slot;
struct kvm_one_reg;
struct kvm_run;
struct kvm_userspace_memory_region;
struct kvm_vcpu;
struct kvm_vcpu_init;
struct kvm_memslots;

enum kvm_mr_change;

/*
 * Address types:
 *
 *  gva - guest virtual address
 *  gpa - guest physical address
 *  gfn - guest frame number
 *  hva - host virtual address
 *  hpa - host physical address
 *  hfn - host frame number
 */

typedef unsigned long  gva_t;
typedef u64            gpa_t;
typedef u64            gfn_t;

#define INVALID_GPA	(~(gpa_t)0)

typedef unsigned long  hva_t;
typedef u64            hpa_t;
typedef u64            hfn_t;

typedef hfn_t kvm_pfn_t;

struct gfn_to_hva_cache {
	u64 generation;
	gpa_t gpa;
	unsigned long hva;
	unsigned long len;
	struct kvm_memory_slot *memslot;
};

struct gfn_to_pfn_cache {
	u64 generation;
	gpa_t gpa;
	unsigned long uhva;
	struct kvm_memory_slot *memslot;
	struct kvm *kvm;
	/*
	 * A cache initialized with kvm_gpc_init_for_vcpu() may be pinned for
	 * direct use from guest mode (its pfn stuffed into hardware control
	 * structures such as vmcs02 fields) by setting GPC_GUEST_USING while
	 * GPC_VALID holds. When such a cache is invalidated, @vcpu is kicked
	 * out of guest mode with @vcpu_req, whose handler must re-pin (via a
	 * refresh which cannot complete until the invalidation ends) or exit.
	 */
	struct kvm_vcpu *vcpu;
	u32 vcpu_req;
	struct list_head list;
	struct mutex refresh_lock;
	void *khva;
	kvm_pfn_t pfn;
	bool active;
	/*
	 * GPC_VALID, GPC_BECOMING_VALID, GPC_INVALIDATING and
	 * GPC_GUEST_USING live in a single atomic word so that a refresh can
	 * publish (BECOMING_VALID => VALID) with a single conditional RMW, an
	 * invalidation can veto that publish by clearing both of those bits
	 * (setting INVALIDATING in the same operation if VALID was set, to
	 * record that its grace period is still owed) and observe in the same
	 * read whether a vCPU has the pfn pinned for guest-mode use
	 * (GUEST_USING, set by the vCPU with a cmpxchg only while VALID
	 * holds, cleared only by that vCPU or by a mutator's xchg), and a
	 * mutator can consume the whole state with one xchg to learn whether
	 * it must wait for readers and/or kick the pinning vCPU before
	 * touching anything they see. See the comments in pfncache.c.
	 *
	 * 'active' deliberately stays separate: the invalidation and
	 * mutation paths operate on the word without having to care about
	 * racing with deactivation, which is ordered by refresh_lock
	 * instead.
	 */
	atomic_t state;
	/*
	 * KVM never marks the cached page dirty in its memslot; userspace
	 * must assume the page is always dirty (as for the Xen shared_info
	 * page, written on every event channel delivery).
	 */
	bool never_dirty;
	/*
	 * The cache is mapped without FOLL_WRITE and KVM must never write
	 * through khva: for guest pages KVM only reads (e.g. the L1 MSR
	 * bitmap), which the guest may legitimately place in memory its VMM
	 * maps read-only. Implies never_dirty (there is nothing to mark).
	 */
	bool readonly;
};

/* The cache is valid: pfn and khva may be used by readers. */
#define GPC_VALID		0x1
/*
 * A refresh is in flight and intends to publish. Set before the uhva is
 * resolved, so an invalidation of that uhva can veto the publish even
 * though the cache is not yet valid.
 */
#define GPC_BECOMING_VALID	0x2
/*
 * GPC_VALID has been cleared but the grace period for readers of the
 * previously published mapping has not yet completed. Nothing may mutate
 * reader-visible fields (pfn, khva, uhva, gpa, memslot) until whoever
 * next needs to do so has waited it out. Set by whichever party clears
 * GPC_VALID; cleared after a synchronize_srcu() which began after the
 * VALID clear.
 */
#define GPC_INVALIDATING	0x4
#define GPC_GUEST_USING		0x8

#ifdef KVM_ARCH_NR_OBJS_PER_MEMORY_CACHE
/*
 * Memory caches are used to preallocate memory ahead of various MMU flows,
 * e.g. page fault handlers.  Gracefully handling allocation failures deep in
 * MMU flows is problematic, as is triggering reclaim, I/O, etc... while
 * holding MMU locks.  Note, these caches act more like prefetch buffers than
 * classical caches, i.e. objects are not returned to the cache on being freed.
 *
 * The @capacity field and @objects array are lazily initialized when the cache
 * is topped up (__kvm_mmu_topup_memory_cache()).
 */
struct kvm_mmu_memory_cache {
	gfp_t gfp_zero;
	gfp_t gfp_custom;
	u64 init_value;
	struct kmem_cache *kmem_cache;
	int capacity;
	int nobjs;
	void **objects;
};
#endif

#define HALT_POLL_HIST_COUNT			32

struct kvm_vm_stat_generic {
	u64 remote_tlb_flush;
	u64 remote_tlb_flush_requests;
};

struct kvm_vcpu_stat_generic {
	u64 halt_successful_poll;
	u64 halt_attempted_poll;
	u64 halt_poll_invalid;
	u64 halt_wakeup;
	u64 halt_poll_success_ns;
	u64 halt_poll_fail_ns;
	u64 halt_wait_ns;
	u64 halt_poll_success_hist[HALT_POLL_HIST_COUNT];
	u64 halt_poll_fail_hist[HALT_POLL_HIST_COUNT];
	u64 halt_wait_hist[HALT_POLL_HIST_COUNT];
	u64 blocking;
};

#define KVM_STATS_NAME_SIZE	48
#endif /* !__ASSEMBLER__ */

#endif /* __KVM_TYPES_H__ */
