// SPDX-License-Identifier: GPL-2.0-only
/*
 * Runtime IRQ isolation for cpuset isolated partitions.
 *
 * The requested affinity of an interrupt is never changed here.  A mask
 * derived from housekeeping tells irq_do_set_affinity() which CPUs must not
 * be programmed into the chip.  When the mask changes, active interrupts are
 * asked to reapply their requested affinity so that hardware converges
 * without losing the original request.
 */

#include <linux/bug.h>
#include <linux/cleanup.h>
#include <linux/cpu.h>
#include <linux/cpuhplock.h>
#include <linux/cpumask.h>
#include <linux/errno.h>
#include <linux/gfp.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/lockdep.h>
#include <linux/mutex.h>
#include <linux/printk.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/sched/isolation.h>
#include <linux/spinlock.h>
#include <linux/static_key.h>
#include <linux/topology.h>

#include "internals.h"

static DEFINE_STATIC_KEY_FALSE(irq_isolation_key);
static DEFINE_MUTEX(irq_isolation_mutex);
static cpumask_var_t irq_isolation_old;
static cpumask_var_t irq_isolation_curr;
static cpumask_var_t irq_isolation_changed;
static bool irq_isolation_ready;
/* Set once a runtime isolated CPU existed, never cleared. */
static bool irq_isolation_used;

bool irq_isolation_active(void)
{
	return static_branch_unlikely(&irq_isolation_key);
}

/*
 * Compute the fallback mask for an auto-placed IRQ.  @src is the requested
 * mask.  Must be called under RCU read lock and must never return a
 * boot-time isolcpus=domain CPU.
 */
static bool irq_isolation_fallback_mask(struct irq_data *data,
					const struct cpumask *src,
					struct cpumask *mask)
{
	const struct cpumask *hk = housekeeping_cpumask(HK_TYPE_DOMAIN);
	unsigned int cpu;
	int node;

	cpumask_and(mask, irq_default_affinity, hk);
	cpumask_and(mask, mask, cpu_online_mask);
	if (cpumask_empty(mask))
		cpumask_and(mask, hk, cpu_online_mask);
	if (cpumask_empty(mask))
		return false;

	/*
	 * Prefer a node which the request covers over the node the device
	 * sits on: a queue which a driver hinted onto another socket must
	 * not be pulled back to the device node when its CPUs become
	 * isolated.
	 */
	for_each_cpu(cpu, src) {
		node = cpu_to_node(cpu);
		if (node != NUMA_NO_NODE &&
		    cpumask_intersects(mask, cpumask_of_node(node))) {
			cpumask_and(mask, mask, cpumask_of_node(node));
			return true;
		}
	}

	node = irq_data_get_node(data);
	if (node != NUMA_NO_NODE) {
		const struct cpumask *node_mask = cpumask_of_node(node);

		if (cpumask_intersects(mask, node_mask))
			cpumask_and(mask, mask, node_mask);
	}
	return true;
}

bool irq_isolation_can_filter(struct irq_data *data)
{
	bool filterable = false;

	/*
	 * The flag is owned by the chip which actually routes the
	 * interrupt.  Every level which implements .irq_set_affinity has
	 * to declare itself either as the delivery level (FILTERABLE) or
	 * as a pure forwarder (PASSTHROUGH); an unmarked level disables
	 * filtering for the whole chain.  A level which does not implement
	 * .irq_set_affinity is not part of the affinity path and is
	 * skipped, matching irq_chip_set_affinity_parent().
	 */
	for (; data; data = irqd_get_parent_data(data)) {
		if (!data->chip || !data->chip->irq_set_affinity)
			continue;
		if (data->chip->flags & IRQCHIP_AFFINITY_FILTERABLE) {
			filterable = true;
			continue;
		}
		if (data->chip->flags & IRQCHIP_AFFINITY_PASSTHROUGH)
			continue;
		return false;
	}

	return filterable;
}

/*
 * Apply the runtime-isolation policy to @data's requested affinity and
 * store the mask to program in @out.  Returns false if the chip is not
 * filterable, isolation is inactive, @src is unaffected, or no online
 * target remains in @src.
 *
 * @out must not alias @src.
 */
bool irq_isolation_select_mask(struct irq_data *data,
			       const struct cpumask *src, struct cpumask *out)
{
	bool auto_placed;

	if (!irq_isolation_active() || !irq_isolation_can_filter(data) ||
	    !irqd_can_balance(data) || irqd_affinity_is_managed(data))
		return false;

	rcu_read_lock();
	housekeeping_runtime_isolated(out);
	cpumask_andnot(out, src, out);
	/*
	 * Do not touch masks which contain no runtime-isolated CPU.  Doing
	 * so would also strip boot-time isolcpus=domain CPUs from an
	 * otherwise unaffected request.
	 */
	if (cpumask_equal(out, src)) {
		rcu_read_unlock();
		return false;
	}

	/*
	 * A remaining online target keeps the boot isolcpus=domain CPUs in
	 * the mask, for explicit and automatic placements alike.  Only when
	 * runtime isolation removed every online target may an automatic
	 * placement be redirected to online HK_TYPE_DOMAIN CPUs; an
	 * explicit request which lost all targets is preserved.
	 */
	auto_placed = irq_affinity_is_auto(irq_data_to_desc(data));
	if (!cpumask_intersects(out, cpu_online_mask) && auto_placed)
		irq_isolation_fallback_mask(data, src, out);

	/*
	 * An explicit request which lost every online target, or an
	 * automatic placement without a housekeeping target, is kept as
	 * requested.  Report the mask as unchanged so that the caller does
	 * not retry it after -ENOSPC and does not widen a single-target
	 * IRQ thread beyond its effective CPU.
	 */
	if (!cpumask_intersects(out, cpu_online_mask)) {
		rcu_read_unlock();
		return false;
	}
	rcu_read_unlock();
	return true;
}

/**
 * irq_copy_programmed_affinity - Snapshot the mask the chip is asked to use
 * @irq:	Interrupt number
 * @mask:	Storage for the snapshot
 *
 * The affinity notifier reports the requested mask.  Runtime IRQ isolation
 * may program a different mask for a filterable chip: the request with the
 * runtime-isolated CPUs removed, or an automatic relocation when the request
 * lost its last online target.  A consumer which spreads work over several
 * CPUs, such as a reverse map, has to follow that mask.  The effective
 * affinity is a single target on chips which only deliver to one CPU and is
 * the wrong input for a multi-CPU map.
 *
 * Returns: true when the policy changed the requested mask.
 * Must not be called with desc->lock held.
 */
bool irq_copy_programmed_affinity(unsigned int irq, struct cpumask *mask)
{
	struct irq_desc *desc = irq_to_desc(irq);
	const struct cpumask *req;

	if (!desc)
		return false;

	guard(raw_spinlock_irqsave)(&desc->lock);
	/*
	 * A deferred move keeps the newest request in the pending mask and
	 * the notifier reports that mask; the descriptor affinity is only
	 * updated when the move completes.
	 */
	if (irq_move_pending(&desc->irq_data))
		req = irq_desc_get_pending_mask(desc);
	else
		req = desc->irq_common_data.affinity;
	if (cpumask_empty(req))
		return false;

	return irq_isolation_select_mask(&desc->irq_data, req, mask);
}

/**
 * irq_isolation_widen_mask - Preferred emergency mask after the filtered
 *			      placement failed
 * @desc:	Interrupt descriptor
 * @mask:	Requested mask which just failed
 * @out:	Storage for the widened mask
 *
 * An automatically placed interrupt may widen the search to the online
 * housekeeping CPUs when the requested mask has no vector left.  The
 * administrator's irq_default_affinity is honoured first, so an
 * emergency placement does not spill onto a CPU excluded with
 * irqaffinity= while another default CPU has a vector; only when it is
 * empty is the full housekeeping set used.
 *
 * An explicit request is never widened here.
 *
 * Returns: true when @out contains a CPU outside @mask.
 */
bool irq_isolation_widen_mask(struct irq_desc *desc,
			      const struct cpumask *mask, struct cpumask *out)
{
	const struct cpumask *hk;

	if (!irq_affinity_is_auto(desc))
		return false;

	rcu_read_lock();
	hk = housekeeping_cpumask(HK_TYPE_DOMAIN);
	cpumask_and(out, irq_default_affinity, hk);
	cpumask_and(out, out, cpu_online_mask);
	if (cpumask_empty(out))
		cpumask_and(out, hk, cpu_online_mask);
	rcu_read_unlock();

	return !cpumask_empty(out) && !cpumask_subset(out, mask);
}

/**
 * irq_isolation_widen_mask_full - Full housekeeping emergency mask
 * @desc:	Interrupt descriptor
 * @mask:	Requested mask which just failed
 * @out:	Storage for the widened mask
 *
 * The second -ENOSPC retry: the preferred irq_default_affinity subset
 * was already tried and is exhausted, so use every online housekeeping
 * CPU.  The requested mask stays the last resort in the caller.
 *
 * Returns: true when @out contains a CPU outside @mask.
 */
bool irq_isolation_widen_mask_full(struct irq_desc *desc,
				   const struct cpumask *mask,
				   struct cpumask *out)
{
	const struct cpumask *hk;

	if (!irq_affinity_is_auto(desc))
		return false;

	rcu_read_lock();
	hk = housekeeping_cpumask(HK_TYPE_DOMAIN);
	cpumask_and(out, hk, cpu_online_mask);
	rcu_read_unlock();

	return !cpumask_empty(out) && !cpumask_subset(out, mask);
}

/*
 * Return true when @changed contains a CPU which left a runtime-isolated
 * partition and is part of @affinity.  Such a CPU was filtered out before
 * and is a valid target again.
 *
 * Must be called under RCU read lock.
 */
static bool irq_reapply_restores_target(const struct cpumask *changed,
					const struct cpumask *affinity)
{
	unsigned int cpu;

	for_each_cpu_and(cpu, changed, affinity) {
		if (!housekeeping_runtime_isolated_cpu(cpu))
			return true;
	}

	return false;
}

/**
 * irq_isolation_needs_reapply - Does @changed affect this interrupt?
 * @desc:	Interrupt descriptor, desc->lock held
 * @changed:	Old/current difference of the runtime-isolated set
 *
 * A change may isolate a CPU the interrupt is running on, take a CPU out
 * of the requested mask, return a CPU to it, move the programmed mask, or
 * leave an emergency fallback outside the request while isolation is
 * going away.  Only the interrupts where one of those applies have to be
 * re-applied; everything else keeps its programming untouched.  A CPU
 * which enters isolation while it sits in the request changes the policy
 * mask even when the chip already targets another member, so a registered
 * notifier has to run and the reverse map has to drop it.  An automatic
 * placement which sits outside its request is in the emergency fallback;
 * its mask follows the housekeeping set, so every change reaches it.
 *
 * Returns: true when the interrupt has to be re-applied.
 */
bool irq_isolation_needs_reapply(struct irq_desc *desc,
				 const struct cpumask *changed)
{
	struct irq_data *data = &desc->irq_data;
	const struct cpumask *eff, *affinity;
	bool restored, trapped = false;
	bool unaffected, needs_restore, notify_changed;

	lockdep_assert_held(&desc->lock);
	WARN_ON_ONCE(!changed);

	eff = irq_data_get_effective_affinity_mask(data);
	affinity = desc->irq_common_data.affinity;

	rcu_read_lock();

	/*
	 * An automatic placement may be stuck on an isolated CPU, or
	 * parked outside its request after the isolation went away.
	 *
	 * While isolation is active, an automatic placement which sits
	 * outside its request is in the emergency fallback: its programmed
	 * mask is derived from the housekeeping set, not from the request,
	 * so every isolation change can change it.  Converge it even when
	 * the change does not touch the current CPU.
	 */
	if (irq_affinity_is_auto(desc)) {
		if (irq_isolation_active())
			trapped = cpumask_empty(eff) ||
				  housekeeping_runtime_isolated_intersects(eff) ||
				  (!cpumask_empty(eff) &&
				   !cpumask_intersects(eff, affinity));
		else
			trapped = !cpumask_empty(eff) &&
				  !cpumask_intersects(eff, affinity);
	}

	/*
	 * A CPU which left a runtime-isolated partition is a valid target
	 * again.  Hand the full requested mask to the irqchip again even
	 * when the current effective mask still intersects it, so a chip
	 * which can place the interrupt on another target includes the
	 * returning CPU, and so that the notifier and the IRQ threads see
	 * the restored request.  The request itself is never changed.
	 */
	restored = irq_reapply_restores_target(changed, affinity);

	/*
	 * A CPU which enters isolation changes the policy mask even if the
	 * chip is not delivering on it: the request loses a target, so a
	 * consumer which follows the programmed mask has to be told.
	 * Only the notifier consumer needs the update, and only it gets
	 * the chip reprogrammed; an interrupt without a notifier keeps its
	 * current target and does not pay for a hardware write.  While a
	 * move is queued, the pending mask carries the newest request and
	 * is the mask the notifier reports.
	 */
	notify_changed = desc->affinity_notify &&
			 (cpumask_intersects(changed, affinity) ||
			  (irq_move_pending(data) &&
			   cpumask_intersects(changed,
					      irq_desc_get_pending_mask(desc))));

	rcu_read_unlock();

	/*
	 * A CPU which just left a runtime-isolated partition must pull back
	 * an interrupt that was displaced away from it, even while other
	 * partitions remain active.
	 */
	if (cpumask_intersects(changed, affinity) &&
	    !cpumask_intersects(eff, affinity))
		trapped = true;

	/*
	 * An empty effective mask means the chip does not report its
	 * programming; treat the programmed placement as unaffected here
	 * and let @trapped, @restored and @notify_changed decide.  A
	 * change which does not touch the effective CPU and does not
	 * change the request leaves the chip alone.
	 */
	unaffected = cpumask_empty(eff) || !cpumask_intersects(changed, eff);
	/*
	 * With runtime isolation gone the -ENOSPC emergency fallback may
	 * have parked the interrupt outside its requested mask; converge it
	 * even when @changed did not touch the programmed mask.
	 */
	needs_restore = !irq_isolation_active() && !cpumask_empty(eff) &&
			!cpumask_intersects(eff, affinity);

	return trapped || restored || notify_changed ||
	       !unaffected || needs_restore;
}

/**
 * irq_isolation_restore_affinity - Re-evaluate an unmanaged IRQ on CPU online
 * @desc:	interrupt descriptor, desc->lock held
 * @cpu:	CPU which just came online
 *
 * An AUTO IRQ may be parked on a runtime-isolated CPU or displaced to a
 * remote NUMA node when no local housekeeping CPU was online.  A returning
 * CPU may also bring back a request which was filtered away, or complete an
 * emergency fallback of the CPU offline path.  Return true when @cpu can
 * improve the placement and the caller should reapply the requested
 * affinity.
 */
bool irq_isolation_restore_affinity(struct irq_desc *desc, unsigned int cpu)
{
	const struct cpumask *affinity = irq_data_get_affinity_mask(&desc->irq_data);
	struct irq_data *data = &desc->irq_data;
	int node = irq_data_get_node(data);
	bool isolated_cpu, trapped;
	const struct cpumask *eff;

	lockdep_assert_held(&desc->lock);

	if (!irq_isolation_can_filter(data) || !irqd_can_balance(data) ||
	    irqd_affinity_is_managed(data))
		return false;

	eff = irq_data_get_effective_affinity_mask(data);
	/*
	 * A chip which does not report its programming cannot be reasoned
	 * about; do not rebind on every CPU online event.
	 */
	if (cpumask_empty(eff))
		return false;

	if (!irq_isolation_active()) {
		/*
		 * Isolation is gone, but a CPU offline may have parked the
		 * interrupt outside its requested mask through the -ENOSPC
		 * emergency fallback.  Nothing else reprograms an unmanaged
		 * IRQ when a CPU comes online, so converge here.
		 *
		 * Only do that on a system which used runtime isolation at
		 * least once.  A pristine system keeps the upstream "leave
		 * unmanaged interrupts alone" behaviour, even when the
		 * vector fallback placed one outside its request.
		 */
		if (!READ_ONCE(irq_isolation_used))
			return false;
		return cpumask_test_cpu(cpu, affinity) &&
		       !cpumask_intersects(eff, affinity);
	}

	rcu_read_lock();
	isolated_cpu = housekeeping_runtime_isolated_cpu(cpu);
	if (isolated_cpu) {
		/*
		 * A CPU which just entered an isolated partition cannot
		 * improve any placement; the filter would only remove it
		 * again.  Return before the NUMA and request checks so that
		 * the caller does not program the chip and notify for
		 * nothing.
		 */
		rcu_read_unlock();
		return false;
	}
	trapped = housekeeping_runtime_isolated_intersects(eff);
	rcu_read_unlock();

	if (!cpumask_test_cpu(cpu, affinity)) {
		/*
		 * Do not redirect an explicit mask which does not contain
		 * the new CPU.  An AUTO fallback, however, may still be
		 * parked on a runtime-isolated CPU or on a remote NUMA
		 * node.  Only a request which wants the device node counts
		 * as displaced; a queue which was hinted onto another node
		 * is already where it belongs.
		 */
		return irq_affinity_is_auto(desc) &&
		       (trapped ||
			(node != NUMA_NO_NODE && cpu_to_node(cpu) == node &&
			 cpumask_intersects(affinity, cpumask_of_node(node)) &&
			 !cpumask_intersects(eff, cpumask_of_node(node))));
	}

	/*
	 * The CPU is back in the requested mask.  Reapply only if the IRQ
	 * is still parked on an isolated CPU or its effective mask no
	 * longer intersects the request; avoid rebinding every unmanaged
	 * IRQ on each CPU online event.
	 */
	return trapped || !cpumask_intersects(eff, affinity);
}

static void irq_isolation_reapply_all(const struct cpumask *changed)
{
	unsigned int irq;

	lockdep_assert_cpus_held();
	irq_lock_sparse();
	for_each_active_irq(irq) {
		struct irq_desc *desc = irq_to_desc(irq);

		if (!desc)
			continue;

		/*
		 * Lockless pre-check to keep the walk short.  The two bits
		 * are written under desc->lock by request_irq() and
		 * irq_update_affinity_desc(), so this read is advisory;
		 * irq_reapply_affinity() re-checks them under the lock.
		 */
		if (irqd_is_per_cpu(&desc->irq_data) ||
		    irqd_affinity_is_managed(&desc->irq_data))
			continue;

		raw_spin_lock_irq(&desc->lock);
		irq_reapply_affinity(desc, changed);
		raw_spin_unlock_irq(&desc->lock);
		cond_resched();
	}
	irq_unlock_sparse();
}

static int __init irq_isolation_init(void)
{
	if (!zalloc_cpumask_var(&irq_isolation_old, GFP_KERNEL) ||
	    !zalloc_cpumask_var(&irq_isolation_curr, GFP_KERNEL) ||
	    !zalloc_cpumask_var(&irq_isolation_changed, GFP_KERNEL)) {
		pr_err("genirq: Failed to allocate runtime IRQ isolation masks\n");
		free_cpumask_var(irq_isolation_old);
		free_cpumask_var(irq_isolation_curr);
		free_cpumask_var(irq_isolation_changed);
		return -ENOMEM;
	}

	irq_isolation_ready = true;
	return 0;
}
early_initcall(irq_isolation_init);

/**
 * irq_isolation_update - reapply a new runtime IRQ isolation mask
 *
 * Called from process context after housekeeping has committed the new
 * runtime isolation set.  The set is not stored in genirq; filtering reads
 * the current housekeeping difference directly.  Only the previous/current
 * difference is kept to compute the reapply delta.
 *
 * Context: must be called without cpus_read_lock() or cpus_write_lock()
 * held.  The read lock is taken around the static key update and the
 * reapply walk to keep cpu_online_mask stable while programming the chips.
 */
void irq_isolation_update(void)
{
	bool active;

	if (!irq_isolation_ready)
		return;

	/*
	 * The CPU hotplug lock is acquired below.  A caller which already
	 * holds it, for example a CPU hotplug callback under
	 * cpus_write_lock(), would deadlock when this function takes the
	 * read lock; taking it there would also invert the
	 * cpuset_top_mutex -> cpus_read_lock order this design relies on.
	 */
#ifdef CONFIG_HOTPLUG_CPU
	/*
	 * Without hotplug the cpus lock helpers are stubs which report the
	 * lock as held, so the assertion would fire spuriously; it only
	 * makes sense when the lock exists.
	 */
	lockdep_assert(!lockdep_is_cpus_held());
#endif

	guard(mutex)(&irq_isolation_mutex);

	rcu_read_lock();
	housekeeping_runtime_isolated(irq_isolation_curr);
	rcu_read_unlock();
	active = !cpumask_empty(irq_isolation_curr);
	if (active)
		WRITE_ONCE(irq_isolation_used, true);

	if (cpumask_equal(irq_isolation_old, irq_isolation_curr))
		return;

	cpumask_xor(irq_isolation_changed, irq_isolation_old,
		    irq_isolation_curr);
	cpumask_copy(irq_isolation_old, irq_isolation_curr);

	/*
	 * Keep irq_isolation_mutex held while the changed mask is consumed,
	 * and take the CPU hotplug read lock once for the static key update
	 * and the reapply walk.  static_branch_enable() would take it again
	 * internally; entering both under one lock also keeps a CPU coming
	 * online in between from observing a half-updated state.  The
	 * established order is irq_isolation_mutex -> cpus_read_lock ->
	 * sparse_irq_lock -> desc->lock.
	 */
	cpus_read_lock();
	if (active && !static_key_enabled(&irq_isolation_key))
		static_branch_enable_cpuslocked(&irq_isolation_key);
	else if (!active && static_key_enabled(&irq_isolation_key))
		static_branch_disable_cpuslocked(&irq_isolation_key);
	irq_isolation_reapply_all(irq_isolation_changed);
	cpus_read_unlock();
}
