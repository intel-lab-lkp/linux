// SPDX-License-Identifier: GPL-2.0-only
/*
 * Kernel-based Virtual Machine driver for Linux
 *
 * This module enables kernel and guest-mode vCPU access to guest physical
 * memory with suitable invalidation mechanisms.
 *
 * Copyright © 2021 Amazon.com, Inc. or its affiliates.
 *
 * Authors:
 *   David Woodhouse <dwmw2@infradead.org>
 */

#include <linux/kvm_host.h>
#include <linux/kvm.h>
#include <linux/highmem.h>
#include <linux/module.h>
#include <linux/errno.h>

#include "kvm_mm.h"

/*
 * MMU notifier 'invalidate_range_start' hook.
 */
void gfn_to_pfn_cache_invalidate_start(struct kvm *kvm, unsigned long start,
				       unsigned long end)
{
	DECLARE_BITMAP(vcpu_bitmap, KVM_MAX_VCPUS);
	struct gfn_to_pfn_cache *gpc;
	bool evict_vcpus = false;
	bool cleared = false;

	spin_lock(&kvm->gpc_lock);

	/*
	 * Order the caller's earlier mn_active_invalidate_count increment
	 * (and gpc_invalidate_seq bump, for range_end) before the state
	 * reads below. This is a store->load ordering, which neither the
	 * unlock/lock the increment travelled through (RCtso) nor the
	 * acquire on the state read provides generically. It pairs with
	 * smp_mb__after_atomic() in hva_to_pfn_retry(): whichever side's
	 * full barrier executes second guarantees that either this walk
	 * observes GPC_BECOMING_VALID and vetoes the pending publish, or
	 * the refresh observes the elevated count / bumped seq and
	 * retries — closing the store-buffering window in which each
	 * side misses the other and a stale pfn gets published. (On x86
	 * both sides' locked RMW operations already provide this; generic
	 * code must not rely on that.)
	 */
	smp_mb__after_spinlock();

	list_for_each_entry(gpc, &kvm->gpc_list, list) {
		/*
		 * A cache covers only a single page, keyed by its uhva, so
		 * there is no length to consider.
		 *
		 * The acquire pairs with the release-publish in
		 * hva_to_pfn_retry() (for GPC_VALID) and with the
		 * smp_mb__before_atomic() before the GPC_BECOMING_VALID
		 * announce (for that bit): whichever is seen, the uhva read
		 * below is guaranteed to see the value stored before it. A
		 * stale uhva paired with a fresh state bit could otherwise
		 * cause a cache whose new uhva is in the invalidated range
		 * to be skipped.
		 *
		 * uhva is read once, with READ_ONCE(), and only after the
		 * state (the acquire provides that ordering): it is written
		 * (with WRITE_ONCE()) by __kvm_gpc_refresh() without holding
		 * gpc_lock. Note the refresh only mutates uhva while the
		 * state word is 0 — after its xchg, before its announce —
		 * so this walk cannot observe a half-updated cache: if
		 * either state bit is visible, the uhva is current.
		 *
		 * Keying on GPC_BECOMING_VALID as well as GPC_VALID means a
		 * cache whose refresh is in flight is *not* skipped: its
		 * uhva is already known at that point, and clearing the bit
		 * vetoes the pending publish. Testing only GPC_VALID would
		 * leave the window between the refresh's last invalidation
		 * check and its publish unprotected. (For an invalidation
		 * which begins before that check, this veto is belt and
		 * braces: the mn_active_invalidate_count / gpc_invalidate_seq
		 * check makes the refresh retry anyway. The window after
		 * that check has only the veto.)
		 *
		 * Keying on GPC_INVALIDATING too means a cache whose
		 * VALID-clearing party is still mid-grace-period is not
		 * skipped either: see the comment at the 'cleared' update
		 * below.
		 */
		unsigned long gpc_uhva;
		int old, new;

		old = atomic_read_acquire(&gpc->state);
		if (!(old & (GPC_VALID | GPC_BECOMING_VALID | GPC_INVALIDATING)))
			continue;

		gpc_uhva = READ_ONCE(gpc->uhva);
		if (gpc_uhva >= start && gpc_uhva < end) {
			/*
			 * Clear VALID and BECOMING_VALID; if VALID was set,
			 * also set INVALIDATING so that anyone else who wants
			 * to mutate reader-visible fields before our grace
			 * period below completes knows to wait for one of
			 * their own. (A cache which was merely becoming
			 * valid has no readers: the veto alone suffices.)
			 *
			 * 'old' is seeded from the read above; if the state
			 * changed since (e.g. the refresh published), the
			 * cmpxchg fails, reloads it, and goes around.
			 */
			do {
				new = old & ~(GPC_VALID | GPC_BECOMING_VALID);
				if (old & GPC_VALID)
					new |= GPC_INVALIDATING;
			} while (!atomic_try_cmpxchg(&gpc->state, &old, new));

			/*
			 * Wait below not only when this walk itself cleared
			 * GPC_VALID, but also when GPC_INVALIDATING alone
			 * was found: the party which cleared GPC_VALID (a
			 * concurrent walk, or a refresh/deactivation mid
			 * grace-period — they keep the marker up until their
			 * wait completes) may still be inside its own
			 * synchronize, with readers outstanding on the old
			 * mapping. Those readers are covered by *its* grace
			 * period, which this walk's caller does not wait
			 * for; it must begin (and finish) one of its own
			 * before the caller frees the page.
			 */
			if (old & (GPC_VALID | GPC_INVALIDATING))
				cleared = true;

			/*
			 * If a vCPU has the pfn pinned for direct use from
			 * guest mode, it must be forced out of guest mode
			 * before the invalidation may complete. The pin bit
			 * was set with a cmpxchg only while GPC_VALID held,
			 * so this same read of 'old' cannot miss it. It is
			 * NOT cleared here: only the vCPU itself (on request
			 * service, before re-pinning) or a mutator's xchg
			 * (which inherits the kick duty) may clear it. A
			 * stale pin costs at most a spurious request bit:
			 * kvm_make_vcpus_request_mask() only IPIs and waits
			 * for targets actually in guest mode.
			 */
			if (old & GPC_GUEST_USING) {
				if (!evict_vcpus) {
					evict_vcpus = true;
					bitmap_zero(vcpu_bitmap, KVM_MAX_VCPUS);
				}
				__set_bit(gpc->vcpu->vcpu_idx, vcpu_bitmap);
				/*
				 * Set this cache's own service request (what
				 * the vCPU must do before re-entering); the
				 * force-out below is common to all of them.
				 */
				__kvm_make_request(gpc->vcpu_req, gpc->vcpu);
			}
		}
	}
	spin_unlock(&kvm->gpc_lock);

	/*
	 * Force pinned vCPUs out of guest mode before waiting for the
	 * kernel readers below and before the caller zaps the page tables.
	 * KVM_REQ_OUTSIDE_GUEST_MODE carries KVM_REQUEST_WAIT, so this
	 * does not return until the vCPUs have left guest mode; they cannot
	 * re-enter with the stale mapping, because re-pinning requires
	 * GPC_VALID, which requires a refresh, which cannot complete until
	 * invalidate_range_end().
	 *
	 * This is safe on unblockable (OOM reaper) ranges too, with no
	 * special-casing: kvm_make_vcpus_request_mask() runs with
	 * preemption disabled and spin-waits for IPI acks; it never sleeps.
	 * Do not be tempted to skip the wait for !blockable ranges on the
	 * assumption that a reaped task's vCPUs are already stopped: that
	 * is false for process_mrelease(), which only requires
	 * SIGNAL_GROUP_EXIT, and a vCPU still in guest mode after this
	 * walk returns is exactly the use-after-free this kick exists to
	 * prevent.
	 */
	if (evict_vcpus)
		kvm_make_vcpus_request_mask(kvm, KVM_REQ_OUTSIDE_GUEST_MODE,
					    vcpu_bitmap);

	/*
	 * Readers may still be using the old mapping, having sampled
	 * GPC_VALID before it was cleared. Wait for them all to drain
	 * before the caller proceeds to zap the page tables; like a TLB
	 * shootdown, this guarantees no access via the stale mapping
	 * once the invalidation completes.
	 *
	 * This wait is safe even on unblockable ranges (the OOM reaper):
	 * the constraint there is not "no sleeping" but "no blocking on
	 * anything which may itself depend on memory allocation to make
	 * progress" (see the reasoning in commit 312364f3534c and its
	 * discussion). A GPC read-side critical section has no such
	 * dependency: readers never allocate, never take mmap_lock, and
	 * never sleep.
	 *
	 * The atomic variant: this stalls progress of the primary MMU
	 * operation which triggered the invalidation, and the readers being
	 * drained are bounded, short, non-sleeping sections, so the wait
	 * spins (preemption disabled) rather than sleeping — and never
	 * queues a callback, so it depends on no allocation at all. That
	 * satisfies even the strictest reading of the OOM-reaper
	 * requirement; it is also the only wait primitive permitted on a
	 * domain whose readers are the atomic flavor.
	 */
	if (cleared)
		synchronize_srcu_atomic(&kvm->gpc_srcu);

	/*
	 * Note the GPC_INVALIDATING markers set above are deliberately NOT
	 * cleared here: this walk dropped gpc_lock before waiting, so it
	 * cannot tell whether the marker it would clear is still the one
	 * it set (consider a republish-and-reinvalidate cycle completing
	 * entirely within this synchronize_srcu()). Leaving it standing is
	 * merely conservative: a later walk over the same uhva pays a
	 * redundant grace period, and the next mutation of the cache (a
	 * refresh or deactivation, which performs its own wait) retires
	 * it. Readers ignore the bit.
	 */
}

/*
 * As gfn_to_hva_memslot(), but tolerate a KVM_MEM_READONLY slot for a
 * cache which promises never to write through its mapping.
 */
static unsigned long gpc_gfn_to_hva_memslot(struct gfn_to_pfn_cache *gpc,
					    struct kvm_memory_slot *slot,
					    gfn_t gfn)
{
	if (gpc->readonly)
		return gfn_to_hva_memslot_prot(slot, gfn, NULL);

	return gfn_to_hva_memslot(slot, gfn);
}

static bool kvm_gpc_is_valid_len(gpa_t gpa, unsigned long uhva,
				 unsigned long len)
{
	unsigned long offset = kvm_is_error_gpa(gpa) ? offset_in_page(uhva) :
						       offset_in_page(gpa);

	/*
	 * The cached access must fit within a single page. The 'len' argument
	 * to activate() and refresh() exists only to enforce that.
	 */
	return offset + len <= PAGE_SIZE;
}

bool kvm_gpc_check(struct gfn_to_pfn_cache *gpc, unsigned long len)
{
	struct kvm_memslots *slots = kvm_memslots(gpc->kvm);

	RCU_LOCKDEP_WARN(!srcu_read_lock_held(&gpc->kvm->gpc_srcu),
			 "kvm_gpc_check() without kvm->gpc_srcu read lock");

	/*
	 * Check valid *first*. The acquire pairs with the release-publish
	 * in hva_to_pfn_retry(), so every field read below — and any use
	 * of gpc->khva by the caller — is guaranteed to be from the
	 * published generation, not a stale value reordered from before
	 * the publish. The fields are then stable for the remainder of
	 * the RCU read-side critical section, because every mutator
	 * clears valid and waits a full grace period before changing
	 * anything.
	 */
	if (!(atomic_read_acquire(&gpc->state) & GPC_VALID))
		return false;

	if (!READ_ONCE(gpc->active))
		return false;

	/*
	 * If the page was cached from a memslot, make sure the memslots have
	 * not been re-configured.
	 */
	if (!kvm_is_error_gpa(gpc->gpa) &&
	    READ_ONCE(gpc->generation) != slots->generation)
		return false;

	if (kvm_is_error_hva(gpc->uhva))
		return false;

	if (!kvm_gpc_is_valid_len(gpc->gpa, gpc->uhva, len))
		return false;

	return true;
}
EXPORT_SYMBOL_FOR_KVM_INTERNAL(kvm_gpc_check);

/*
 * A mutator's xchg of the state word to zero may have consumed a live
 * GPC_GUEST_USING pin. Clearing that bit obliges the clearer to do what
 * the invalidation walk would have done: post the cache's service
 * request and force the vCPU out of guest mode, waiting until it has
 * left, before mutating or tearing down what the guest may be using.
 *
 * The service request is posted unconditionally: consuming a pin means
 * whatever physical address the vCPU had latched (e.g. into a hardware
 * control structure) is stale, and only the request handler makes that
 * good. That holds even when the pinning vCPU is the caller itself —
 * a vCPU refreshing its own pinned cache may re-map at a different pfn,
 * and without the request nothing would rewrite the stale address
 * before the next guest entry. Only the waited force-out is skipped in
 * that case: a vCPU running a refresh is by definition not in guest
 * mode. (The vCPU's own unpin is the one silent path, in
 * kvm_gpc_unpin_for_guest(), because unpinning asserts the address is
 * no longer latched anywhere.)
 */
static void gpc_kick_pinned_vcpu(struct gfn_to_pfn_cache *gpc, int old_state)
{
	DECLARE_BITMAP(vcpu_bitmap, KVM_MAX_VCPUS);

	if (!(old_state & GPC_GUEST_USING))
		return;
	if (WARN_ON_ONCE(!gpc->vcpu))
		return;

	__kvm_make_request(gpc->vcpu_req, gpc->vcpu);

	if (kvm_get_running_vcpu() == gpc->vcpu)
		return;

	/*
	 * As in the invalidation walk: force the vCPU out of guest mode and
	 * wait until it has left (KVM_REQ_OUTSIDE_GUEST_MODE carries
	 * KVM_REQUEST_WAIT). A plain kvm_vcpu_kick() would not wait.
	 */
	bitmap_zero(vcpu_bitmap, KVM_MAX_VCPUS);
	__set_bit(gpc->vcpu->vcpu_idx, vcpu_bitmap);
	kvm_make_vcpus_request_mask(gpc->kvm, KVM_REQ_OUTSIDE_GUEST_MODE,
				    vcpu_bitmap);
}

bool kvm_gpc_pin_for_guest(struct gfn_to_pfn_cache *gpc)
{
	int old, new;

	/*
	 * Fail closed on a cache initialized without a vCPU: proceeding
	 * would arm the gpc->vcpu->vcpu_idx dereference in the
	 * invalidation walk, crashing inside the mmu_notifier rather
	 * than in the misusing caller.
	 */
	if (WARN_ON_ONCE(!gpc->vcpu))
		return false;
	WARN_ON_ONCE(kvm_get_running_vcpu() != gpc->vcpu);

	/*
	 * Set GPC_GUEST_USING only while GPC_VALID holds: the pin then
	 * cannot race with an invalidation, because the invalidation walk
	 * reads the whole state word in one atomic operation — either it
	 * sees VALID (and this pin, if set) and kicks; or the publish which
	 * set VALID has not happened and the walk's veto of
	 * GPC_BECOMING_VALID prevents it. The acquire pairs with the
	 * release-publish so the pinned pfn/khva are the published ones.
	 */
	old = atomic_read_acquire(&gpc->state);
	do {
		if (!(old & GPC_VALID))
			return false;
		new = old | GPC_GUEST_USING;
	} while (!atomic_try_cmpxchg(&gpc->state, &old, new));

	return true;
}
EXPORT_SYMBOL_FOR_KVM_INTERNAL(kvm_gpc_pin_for_guest);

void kvm_gpc_unpin_for_guest(struct gfn_to_pfn_cache *gpc)
{
	/*
	 * Only the pinning vCPU itself may unpin — except on teardown
	 * paths (vCPU destruction), which run with no running-vCPU
	 * context but with the vCPU necessarily out of guest mode.
	 */
	WARN_ON_ONCE(gpc->vcpu && kvm_get_running_vcpu() &&
		     kvm_get_running_vcpu() != gpc->vcpu);

	/*
	 * The vCPU's last access to the pfn must be visible before the pin
	 * is seen clear by an invalidator deciding it need not kick
	 * (atomic_andnot() alone is unordered). In practice the VM-exit
	 * which preceded this call already serialized the guest's accesses,
	 * but the API should not depend on its callers' exit paths. A pin
	 * already consumed by a mutator's xchg makes this a harmless no-op.
	 */
	smp_mb__before_atomic();
	atomic_andnot(GPC_GUEST_USING, &gpc->state);
}
EXPORT_SYMBOL_FOR_KVM_INTERNAL(kvm_gpc_unpin_for_guest);

static void *gpc_map(kvm_pfn_t pfn)
{
	if (pfn_valid(pfn))
		return kmap(pfn_to_page(pfn));

#ifdef CONFIG_HAS_IOMEM
	return memremap(pfn_to_hpa(pfn), PAGE_SIZE, MEMREMAP_WB);
#else
	return NULL;
#endif
}

static void gpc_unmap(kvm_pfn_t pfn, void *khva)
{
	/* Unmap the old pfn/page if it was mapped before. */
	if (is_error_noslot_pfn(pfn) || !khva)
		return;

	if (pfn_valid(pfn)) {
		kunmap(pfn_to_page(pfn));
		return;
	}

#ifdef CONFIG_HAS_IOMEM
	memunmap(khva);
#endif
}

static inline bool mmu_notifier_retry_cache(struct kvm *kvm, unsigned long gpc_seq)
{
	/*
	 * mn_active_invalidate_count acts for all intents and purposes
	 * like mmu_invalidate_in_progress here; but the latter cannot
	 * be used here because the invalidation of caches in the
	 * mmu_notifier event occurs _before_ mmu_invalidate_in_progress
	 * is elevated.
	 *
	 * Note, it does not matter that mn_active_invalidate_count
	 * is not protected by any lock the refresher holds.  It is
	 * guaranteed to be elevated before the mmu_notifier walk, and
	 * isn't dropped until after gpc_invalidate_seq is updated.
	 */
	if (kvm->mn_active_invalidate_count)
		return true;

	/*
	 * Ensure mn_active_invalidate_count is read before
	 * gpc_invalidate_seq.  This pairs with the smp_wmb() in
	 * kvm_mmu_notifier_invalidate_range_end() to guarantee either the
	 * old (non-zero) value of mn_active_invalidate_count or the
	 * new (incremented) value of gpc_invalidate_seq is observed.
	 */
	smp_rmb();
	return kvm->gpc_invalidate_seq != gpc_seq;
}

static kvm_pfn_t hva_to_pfn_retry(struct gfn_to_pfn_cache *gpc)
{
	/* Note, the new page offset may be different than the old! */
	void *old_khva = (void *)PAGE_ALIGN_DOWN((uintptr_t)gpc->khva);
	void *old_khva_exact = gpc->khva;
	kvm_pfn_t old_pfn = gpc->pfn;
	kvm_pfn_t new_pfn = KVM_PFN_ERR_FAULT;
	void *new_khva = NULL;
	unsigned long gpc_seq;
	struct page *page;
	int state;

	struct kvm_follow_pfn kfp = {
		.slot = gpc->memslot,
		.gfn = gpa_to_gfn(gpc->gpa),
		.flags = gpc->readonly ? 0 : FOLL_WRITE,
		.hva = gpc->uhva,
		.refcounted_page = &page,
	};

	lockdep_assert_held(&gpc->refresh_lock);

	WARN_ON_ONCE(atomic_read(&gpc->state) & GPC_VALID);

	do {
		/*
		 * Announce the intent to publish before the uhva is resolved
		 * and before any lock is dropped. From here on an
		 * invalidation of this uhva will clear the bit, and the
		 * cmpxchg below will then fail and send us around again.
		 * This is what makes the check-and-publish atomic with
		 * respect to the mmu_notifier walk without holding a lock
		 * across it.
		 *
		 * The barrier orders the caller's gpc->uhva store before the
		 * bit becoming visible (atomic_or() alone is unordered, and
		 * x86's lock-or being a full barrier must not be relied on
		 * in generic code). It pairs with the atomic_read_acquire()
		 * in gfn_to_pfn_cache_invalidate_start(): a walker which
		 * observes the bit observes the uhva this refresh is
		 * resolving, and so aims its veto correctly.
		 */
		smp_mb__before_atomic();
		atomic_or(GPC_BECOMING_VALID, &gpc->state);

		/*
		 * Order the announce store before the gpc_invalidate_seq
		 * and mn_active_invalidate_count reads which follow
		 * (store->load; atomic_or() alone is unordered). Pairs
		 * with smp_mb__after_spinlock() in
		 * gfn_to_pfn_cache_invalidate_start(); see the comment
		 * there for the store-buffering window this closes.
		 */
		smp_mb__after_atomic();

		gpc_seq = gpc->kvm->gpc_invalidate_seq;
		smp_rmb();

		/*
		 * If the previous iteration "failed" due to an mmu_notifier
		 * event, release the pfn and unmap the kernel virtual address
		 * from the previous attempt.  Unmapping might sleep, so this
		 * needs to be done after dropping the lock.  Opportunistically
		 * check for resched while the lock isn't held.
		 */
		if (new_pfn != KVM_PFN_ERR_FAULT) {
			/*
			 * Keep the mapping if the previous iteration reused
			 * the existing mapping and didn't create a new one.
			 */
			if (new_khva != old_khva)
				gpc_unmap(new_pfn, new_khva);

			kvm_release_page_unused(page);

			cond_resched();
		}

		new_pfn = hva_to_pfn(&kfp);
		if (is_error_noslot_pfn(new_pfn))
			goto out_error;

		/*
		 * Obtain a new kernel mapping if KVM itself will access the
		 * pfn.  Note, kmap() and memremap() can both sleep, so this
		 * can sleep, which is fine: this path holds no spinning locks.
		 */
		/*
		 * Compare against the *published* pfn captured at entry, via
		 * a local: gpc->pfn must not be consulted mid-loop. (A
		 * previous iteration's vetoed publish attempt must not be
		 * able to leak its doomed pfn into this comparison.)
		 */
		if (new_pfn == old_pfn)
			new_khva = old_khva;
		else
			new_khva = gpc_map(new_pfn);

		if (!new_khva) {
			kvm_release_page_unused(page);
			goto out_error;
		}

		if (mmu_notifier_retry_cache(gpc->kvm, gpc_seq))
			continue;

		gpc->pfn = new_pfn;
		gpc->khva = new_khva + offset_in_page(gpc->uhva);

		/*
		 * Publish: BECOMING_VALID => VALID, but only if the bit is
		 * still set. If an invalidation of this uhva landed at any
		 * point since it was set — including in the window after the
		 * retry check just above — the bit is gone, the cmpxchg fails
		 * and we go around again. The release ordering pairs with the
		 * atomic_read_acquire() in kvm_gpc_check() so the pfn/khva
		 * stores are visible before GPC_VALID is. (The stores must
		 * precede the VALID publish; a reader which observes VALID
		 * must observe the fields it covers.)
		 */
		state = GPC_BECOMING_VALID;
		if (atomic_try_cmpxchg_release(&gpc->state, &state, GPC_VALID))
			break;

		/*
		 * Vetoed: an invalidation cleared GPC_BECOMING_VALID after
		 * the retry check above. No reader ever saw the values just
		 * stored (VALID was never set for them), but the loop's own
		 * cleanup and aliasing logic must not see them either —
		 * restore the published values. This runs under refresh_lock
		 * with the cache unpublished, so it is single-writer plain
		 * stores.
		 */
		gpc->pfn = old_pfn;
		gpc->khva = old_khva_exact;
	} while (1);

	/*
	 * Put the reference to the _new_ page.  The page is now tracked by the
	 * cache and can be safely migrated, swapped, etc... as the cache will
	 * invalidate any mappings in response to relevant mmu_notifier events.
	 */
	kvm_release_page_clean(page);

	return 0;

out_error:
	/*
	 * Withdraw the announcement: no publish is coming. Leaving the bit
	 * set would be harmless — an invalidation walk would merely veto a
	 * publish which was never going to happen, and the next refresh or
	 * deactivation starts by xchg'ing the whole state word to zero —
	 * but clearing it here keeps the invariant that GPC_BECOMING_VALID
	 * means a refresh is between announce and publish. Only VALID can
	 * have been set here by anyone else, and only by our own publish
	 * (which didn't happen), and INVALIDATING only by whoever clears
	 * VALID; the sole concurrent writer is an invalidation walk also
	 * clearing this bit, so a plain andnot cannot lose an update.
	 */
	atomic_andnot(GPC_BECOMING_VALID, &gpc->state);
	return -EFAULT;
}

static int __kvm_gpc_refresh(struct gfn_to_pfn_cache *gpc, gpa_t gpa, unsigned long uhva)
{
	unsigned long page_offset;
	bool unmap_old = false;
	unsigned long old_uhva;
	kvm_pfn_t old_pfn;
	int old_state;
	void *old_khva;
	int ret;

	/* Either gpa or uhva must be valid, but not both */
	if (WARN_ON_ONCE(kvm_is_error_gpa(gpa) == kvm_is_error_hva(uhva)))
		return -EINVAL;

	lockdep_assert_held(&gpc->refresh_lock);

	if (!gpc->active)
		return -EINVAL;

	/*
	 * Resolve the target uHVA (and memslot, for a GPA-based cache) before
	 * deciding whether anything needs to be invalidated at all.
	 *
	 * If the cache is still valid and this refresh resolves to exactly the
	 * same uHVA, in the same memslot, for the same GPA, then nothing which
	 * a reader can observe is changing: the gPA => uHVA translation is
	 * unchanged, and GPC_VALID being set is precisely the assertion that
	 * the second stage (uHVA => PFN, and the kernel mapping of it) is
	 * still good. No mapping is retired, so there is nothing for a grace
	 * period to wait for. At most the memslot generation needs updating,
	 * which no reader consults except via kvm_gpc_check() itself.
	 *
	 * All of the following must hold to take this shortcut:
	 *
	 *  - GPC_VALID: the PFN and its kernel mapping are still good.
	 *  - the resolved uHVA is unchanged. kvm_gpc_check() validates
	 *    'offset + len <= PAGE_SIZE' from gpc->uhva/gpa on the reader's
	 *    behalf, and the reader then accesses gpc->khva for 'len' bytes
	 *    with no recheck; moving the offset under a live reader would let
	 *    it run off the end of the page.
	 *  - the memslot is unchanged. kvm_gpc_mark_dirty_in_slot() uses
	 *    gpc->memslot, so replacing it under a reader could mark the wrong
	 *    slot dirty and thus lose a dirty page for live migration.
	 *  - the gPA is unchanged, as it provides the gfn for dirty tracking.
	 */
	if (atomic_read(&gpc->state) & GPC_VALID) {
		struct kvm_memory_slot *new_slot = gpc->memslot;
		unsigned long new_uhva = KVM_HVA_ERR_BAD;
		u64 new_generation = gpc->generation;

		if (kvm_is_error_gpa(gpa)) {
			new_uhva = uhva;
		} else {
			struct kvm_memslots *slots = kvm_memslots(gpc->kvm);
			gfn_t gfn = gpa_to_gfn(gpa);

			new_generation = slots->generation;
			new_slot = __gfn_to_memslot(slots, gfn);
			if (new_slot)
				new_uhva = gpc_gfn_to_hva_memslot(gpc, new_slot, gfn) +
					   offset_in_page(gpa);
		}

		if (!kvm_is_error_hva(new_uhva) && new_uhva == gpc->uhva &&
		    new_slot == gpc->memslot && gpa == gpc->gpa) {
			/*
			 * Nothing to invalidate. A concurrent reader may be
			 * using the cache right now and can safely continue
			 * to do so; only the memslot generation, which is
			 * read solely by kvm_gpc_check(), may need updating.
			 */
			if (new_generation != gpc->generation)
				WRITE_ONCE(gpc->generation, new_generation);

			return 0;
		}
	}

	/*
	 * Take the cache invalid and wait for all current readers to
	 * drain before mutating anything they might be looking at. Once
	 * the grace period has elapsed, this task (serialized by
	 * refresh_lock) owns all the cache fields exclusively: readers
	 * check valid (with an acquire load) inside their SRCU read-side
	 * critical sections and back off. This mirrors what a TLB
	 * shootdown does for the hardware page tables.
	 *
	 * The clear and the test are one operation on purpose, and the wait
	 * triggers on GPC_INVALIDATING as well as GPC_VALID: an mmu_notifier
	 * invalidation which cleared GPC_VALID a moment ago is not
	 * necessarily finished — its grace period may still be running, with
	 * readers which sampled GPC_VALID before the clear still
	 * dereferencing gpc->khva. GPC_INVALIDATING is set by whoever clears
	 * GPC_VALID precisely so that this path knows those readers may
	 * exist. Our own grace-period wait below necessarily begins after
	 * that clear, so waiting here covers them; only then may
	 * reader-visible fields (uhva, gpa, memslot, and later pfn/khva) be
	 * mutated or the old mapping torn down.
	 *
	 * The xchg leaves GPC_INVALIDATING *standing* (rather than clearing
	 * the word outright) for the duration of the wait, for the same
	 * reason it is tested: an mmu_notifier walk which arrives while
	 * this grace period is still running must not read a zero state,
	 * skip the cache, and let its caller free the page under readers
	 * only this wait covers. The marker comes down only once the drain
	 * is complete and the readers it advertised cannot exist.
	 */
	old_state = atomic_xchg(&gpc->state, GPC_INVALIDATING);
	gpc_kick_pinned_vcpu(gpc, old_state);
	if (old_state & (GPC_VALID | GPC_INVALIDATING))
		synchronize_srcu_atomic(&gpc->kvm->gpc_srcu);
	atomic_set(&gpc->state, 0);

	old_pfn = gpc->pfn;
	old_khva = (void *)PAGE_ALIGN_DOWN((uintptr_t)gpc->khva);
	old_uhva = PAGE_ALIGN_DOWN(gpc->uhva);

	if (kvm_is_error_gpa(gpa)) {
		page_offset = offset_in_page(uhva);

		gpc->gpa = INVALID_GPA;
		gpc->memslot = NULL;
		/*
		 * uhva stores are WRITE_ONCE(): the invalidation walks read
		 * it without holding refresh_lock. This mutation window is
		 * safe because the state word is 0 here (cleared by the
		 * xchg above, announced again only in hva_to_pfn_retry()
		 * after these stores), so no walk will match this cache.
		 */
		WRITE_ONCE(gpc->uhva, PAGE_ALIGN_DOWN(uhva));
	} else {
		struct kvm_memslots *slots = kvm_memslots(gpc->kvm);

		page_offset = offset_in_page(gpa);

		if (gpc->gpa != gpa || gpc->generation != slots->generation ||
		    kvm_is_error_hva(gpc->uhva)) {
			gfn_t gfn = gpa_to_gfn(gpa);

			gpc->gpa = gpa;
			gpc->generation = slots->generation;
			gpc->memslot = __gfn_to_memslot(slots, gfn);
			WRITE_ONCE(gpc->uhva,
				   gpc_gfn_to_hva_memslot(gpc, gpc->memslot, gfn));

			if (kvm_is_error_hva(gpc->uhva)) {
				ret = -EFAULT;
				goto out;
			}
		} else {
			WRITE_ONCE(gpc->uhva, old_uhva);
		}
	}

	/* Note: the offset must be correct before calling hva_to_pfn_retry() */
	WRITE_ONCE(gpc->uhva, gpc->uhva + page_offset);

	/*
	 * Always redo the HVA to PFN lookup: an invalidation of our uhva
	 * may have raced with (or followed) the valid-clearing above, in
	 * which case the notifier walk skipped this cache (valid was
	 * already false) and the old pfn may already be stale. The
	 * gpc_invalidate_seq check in hva_to_pfn_retry() is what detects
	 * that race, so the lookup path is the only safe way to publish.
	 * If the mapping is in fact unchanged, hva_to_pfn_retry() reuses
	 * the existing kernel mapping for the same pfn.
	 */
	ret = hva_to_pfn_retry(gpc);

 out:
	/*
	 * Invalidate the cache and purge the pfn/khva if the refresh failed.
	 * Some/all of the uhva, gpa, and memslot generation info may still be
	 * valid, leave it as is.
	 */
	if (ret) {
		WARN_ON_ONCE(atomic_read(&gpc->state) & GPC_VALID);
		gpc->pfn = KVM_PFN_ERR_FAULT;
		gpc->khva = NULL;
	}

	unmap_old = (old_pfn != gpc->pfn);
	if (unmap_old)
		gpc_unmap(old_pfn, old_khva);

	return ret;
}

int kvm_gpc_refresh(struct gfn_to_pfn_cache *gpc, unsigned long len)
{
	unsigned long uhva;

	guard(mutex)(&gpc->refresh_lock);

	if (!kvm_gpc_is_valid_len(gpc->gpa, gpc->uhva, len))
		return -EINVAL;

	/*
	 * If the GPA is valid then ignore the HVA, as a cache can be GPA-based
	 * or HVA-based, not both.  For GPA-based caches, the HVA will be
	 * recomputed during refresh if necessary.
	 */
	uhva = kvm_is_error_gpa(gpc->gpa) ? gpc->uhva : KVM_HVA_ERR_BAD;

	return __kvm_gpc_refresh(gpc, gpc->gpa, uhva);
}
EXPORT_SYMBOL_FOR_KVM_INTERNAL(kvm_gpc_refresh);

void __kvm_gpc_init(struct gfn_to_pfn_cache *gpc, struct kvm *kvm,
		    bool never_dirty, bool readonly,
		    struct kvm_vcpu *vcpu, u32 vcpu_req)
{
	mutex_init(&gpc->refresh_lock);

	gpc->kvm = kvm;
	gpc->pfn = KVM_PFN_ERR_FAULT;
	gpc->gpa = INVALID_GPA;
	gpc->uhva = KVM_HVA_ERR_BAD;
	gpc->active = false;
	atomic_set(&gpc->state, 0);
	/*
	 * A read-only cache maps without FOLL_WRITE, so writing through
	 * gpc->khva would hit a mapping which may lack write permission;
	 * there is never anything to mark dirty.
	 */
	gpc->never_dirty = never_dirty || readonly;
	gpc->readonly = readonly;

	/*
	 * A vCPU-owned cache must come with a service request for the
	 * invalidation walk to post; request 0 is a real request
	 * (KVM_REQ_TLB_FLUSH on x86), so a missing one cannot be allowed
	 * to alias it. Refuse the vcpu rather than arm that footgun —
	 * the pin API then fails closed on !gpc->vcpu.
	 */
	if (WARN_ON_ONCE(vcpu && !vcpu_req))
		vcpu = NULL;
	gpc->vcpu = vcpu;
	gpc->vcpu_req = vcpu_req;
}
EXPORT_SYMBOL_FOR_KVM_INTERNAL(__kvm_gpc_init);

static int __kvm_gpc_activate(struct gfn_to_pfn_cache *gpc, gpa_t gpa, unsigned long uhva,
			      unsigned long len)
{
	struct kvm *kvm = gpc->kvm;

	if (!kvm_gpc_is_valid_len(gpa, uhva, len))
		return -EINVAL;

	guard(mutex)(&gpc->refresh_lock);

	if (!gpc->active) {
		if (KVM_BUG_ON(atomic_read(&gpc->state) & GPC_VALID, kvm))
			return -EIO;

		spin_lock(&kvm->gpc_lock);
		list_add(&gpc->list, &kvm->gpc_list);
		spin_unlock(&kvm->gpc_lock);

		/*
		 * Activate the cache after adding it to the list, a concurrent
		 * refresh must not establish a mapping until the cache is
		 * reachable by mmu_notifier events. (Refreshes are serialized
		 * by refresh_lock, which we hold; the store ordering matters
		 * only against the notifier walk, which holds gpc_lock.)
		 */
		WRITE_ONCE(gpc->active, true);
	}
	return __kvm_gpc_refresh(gpc, gpa, uhva);
}

int kvm_gpc_activate(struct gfn_to_pfn_cache *gpc, gpa_t gpa, unsigned long len)
{
	/*
	 * Explicitly disallow INVALID_GPA so that the magic value can be used
	 * by KVM to differentiate between GPA-based and HVA-based caches.
	 */
	if (WARN_ON_ONCE(kvm_is_error_gpa(gpa)))
		return -EINVAL;

	return __kvm_gpc_activate(gpc, gpa, KVM_HVA_ERR_BAD, len);
}
EXPORT_SYMBOL_FOR_KVM_INTERNAL(kvm_gpc_activate);

int kvm_gpc_activate_hva(struct gfn_to_pfn_cache *gpc, unsigned long uhva, unsigned long len)
{
	if (!access_ok((void __user *)uhva, len))
		return -EINVAL;

	return __kvm_gpc_activate(gpc, INVALID_GPA, uhva, len);
}

void kvm_gpc_deactivate(struct gfn_to_pfn_cache *gpc)
{
	struct kvm *kvm = gpc->kvm;
	kvm_pfn_t old_pfn;
	void *old_khva;
	int old_state;

	guard(mutex)(&gpc->refresh_lock);

	if (gpc->active) {
		/*
		 * Mark the cache inactive and invalid, and wait for all
		 * current readers to drain, before tearing down the mapping
		 * they may have been using. Refreshes are excluded by
		 * refresh_lock, which we hold.
		 */
		WRITE_ONCE(gpc->active, false);

		/*
		 * As in __kvm_gpc_refresh(): clear and test in one
		 * operation, waiting on GPC_INVALIDATING as well as
		 * GPC_VALID. An invalidation which cleared GPC_VALID first
		 * may still be inside its own synchronize_srcu() with
		 * readers outstanding — it left GPC_INVALIDATING set to say
		 * so — and the unmap below must not run under those readers.
		 * And, also as there, leave GPC_INVALIDATING standing until
		 * the drain completes, so that an mmu_notifier walk arriving
		 * mid-wait does not read a zero state and skip the cache.
		 */
		old_state = atomic_xchg(&gpc->state, GPC_INVALIDATING);
		gpc_kick_pinned_vcpu(gpc, old_state);
		if (old_state & (GPC_VALID | GPC_INVALIDATING))
			synchronize_srcu_atomic(&kvm->gpc_srcu);
		atomic_set(&gpc->state, 0);

		/*
		 * Leave the GPA => uHVA cache intact, it's protected by the
		 * memslot generation.  The PFN lookup needs to be redone every
		 * time as mmu_notifier protection is lost when the cache is
		 * removed from the VM's gpc_list.
		 */
		old_khva = gpc->khva - offset_in_page(gpc->khva);
		gpc->khva = NULL;

		old_pfn = gpc->pfn;
		gpc->pfn = KVM_PFN_ERR_FAULT;

		spin_lock(&kvm->gpc_lock);
		list_del(&gpc->list);
		spin_unlock(&kvm->gpc_lock);

		gpc_unmap(old_pfn, old_khva);
	}
}
EXPORT_SYMBOL_FOR_KVM_INTERNAL(kvm_gpc_deactivate);
