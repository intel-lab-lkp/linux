// SPDX-License-Identifier: GPL-2.0-only
/*
 * Runtime IRQ isolation for cpuset isolated partitions.
 *
 * The isolated set is not stored here: the filter derives it from the
 * housekeeping masks, and irq_do_set_affinity() programs the resulting
 * mask.  Only the static key which says whether a runtime partition
 * exists is kept up to date.
 */

#include <linux/cpumask.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/jump_label.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/sched/isolation.h>
#include <linux/static_key.h>
#include <linux/topology.h>

#include "internals.h"

static DEFINE_STATIC_KEY_FALSE(irq_isolation_key);

bool irq_isolation_active(void)
{
	return static_branch_unlikely(&irq_isolation_key);
}

bool irq_isolation_affinity_auto(struct irq_data *data)
{
	return irq_affinity_is_auto(irq_data_to_desc(data));
}

/*
 * Return true when @mask contains a CPU of @node.  cpumask_of_node() is
 * cleared for the CPUs of a node when they go offline, so a request which
 * still covers the node would look empty there and lose its node
 * preference.  cpu_to_node() stays valid for offline CPUs.
 */
static bool irq_isolation_covers_node(const struct cpumask *mask, int node)
{
	unsigned int cpu;

	for_each_cpu_and(cpu, mask, cpu_possible_mask) {
		if (cpu_to_node(cpu) == node)
			return true;
	}

	return false;
}

/*
 * Compute the fallback mask for an auto-placed IRQ.  @src is the requested
 * mask.  Must never return a boot-time isolcpus=domain CPU.
 *
 * The policy cores take every mask as an argument: @def is
 * irq_default_affinity, @hk the HK_TYPE_DOMAIN housekeeping mask and @onl
 * cpu_online_mask.  The wrappers pass the live masks under the RCU read
 * lock which protects them; the KUnit tests pass plain masks and need no
 * live cpuset partition.
 */
bool __irq_isolation_fallback_mask(struct irq_data *data,
				   const struct cpumask *src,
				   const struct cpumask *def,
				   const struct cpumask *hk,
				   const struct cpumask *onl,
				   struct cpumask *mask)
{
	int node;

	cpumask_and(mask, def, hk);
	cpumask_and(mask, mask, onl);
	if (cpumask_empty(mask))
		cpumask_and(mask, hk, onl);
	if (cpumask_empty(mask))
		return false;

	/*
	 * Prefer the device node when the request covers it: a request
	 * which spans several nodes must not be parked on the lowest
	 * numbered one.  A queue which a driver hinted onto another socket
	 * does not cover the device node and keeps that hint below.  Walk
	 * the nodes the request covers, not its CPUs: a socket-sized
	 * request would otherwise repeat the node mask test for every one
	 * of its CPUs.
	 */
	node = irq_data_get_node(data);
	if (node != NUMA_NO_NODE && irq_isolation_covers_node(src, node) &&
	    cpumask_intersects(mask, cpumask_of_node(node))) {
		cpumask_and(mask, mask, cpumask_of_node(node));
		return true;
	}

	for_each_online_node(node) {
		if (!irq_isolation_covers_node(src, node))
			continue;
		if (cpumask_intersects(mask, cpumask_of_node(node))) {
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

/*
 * irq_chip_set_affinity_parent() only exists with hierarchical domains.
 * Keep the test out of the function body so a !CONFIG_IRQ_DOMAIN_HIERARCHY
 * build does not reference the symbol.
 */
#ifdef CONFIG_IRQ_DOMAIN_HIERARCHY
static bool irq_isolation_generic_forwarder(struct irq_chip *chip)
{
	return chip->irq_set_affinity == irq_chip_set_affinity_parent;
}
#else
static inline bool irq_isolation_generic_forwarder(struct irq_chip *chip)
{
	return false;
}
#endif

bool irq_isolation_can_filter(struct irq_data *data)
{
	/*
	 * The flag is owned by the chip which actually routes the
	 * interrupt.  A FILTERABLE level is terminal: it owns the delivery
	 * target, so the walk stops there; the parent levels beyond it are
	 * not part of the affinity decision (an ITS LPI never reaches the
	 * GIC level, for example).  Every forwarding level between
	 * desc->irq_data and the terminal which implements
	 * .irq_set_affinity must be PASSTHROUGH; the generic
	 * irq_chip_set_affinity_parent() forwarder counts without a mark
	 * and does not disable filtering.  An unmarked *custom* forwarder
	 * on that path disables filtering for the chain.  A level which
	 * does not implement .irq_set_affinity is not part of the affinity
	 * path and is skipped, matching irq_chip_set_affinity_parent().
	 */
	for (; data; data = irqd_get_parent_data(data)) {
		if (!data->chip || !data->chip->irq_set_affinity)
			continue;
		if (data->chip->flags & IRQCHIP_AFFINITY_FILTERABLE)
			return true;
		if (data->chip->flags & IRQCHIP_AFFINITY_PASSTHROUGH)
			continue;
		/*
		 * irq_chip_set_affinity_parent() only forwards to the
		 * parent and derives no state from the mask, so it is a
		 * passthrough by construction.  Recognising it keeps every
		 * domain which uses the generic helper from needing a
		 * hand-written mark; a custom forwarder still has to
		 * declare itself.
		 */
		if (irq_isolation_generic_forwarder(data->chip))
			continue;
		return false;
	}

	return false;
}

/*
 * Apply the runtime-isolation policy to @src and store the mask to program
 * in @out.  @out must contain the runtime-isolated set on entry and is
 * replaced by the policy mask when the function returns true; on a false
 * return @out is scratch and must not be used.
 *
 * Returns false when @src is unaffected or when no online target remains.
 *
 * @out must not alias @src.
 */
bool __irq_isolation_select_mask(struct irq_data *data,
				 const struct cpumask *src,
				 struct cpumask *out,
				 const struct cpumask *def,
				 const struct cpumask *hk,
				 const struct cpumask *onl)
{
	bool auto_placed;

	cpumask_andnot(out, src, out);
	auto_placed = irq_affinity_is_auto(irq_data_to_desc(data));
	/*
	 * Do not touch masks which contain no runtime-isolated CPU.  Doing
	 * so would also strip boot-time isolcpus=domain CPUs from an
	 * otherwise unaffected request.  An automatic request without an
	 * online target is the exception: leaving it untouched would make
	 * irq_do_set_affinity() fail with -EINVAL.  The fallback below
	 * relocates it to an online housekeeping CPU instead.
	 */
	if (cpumask_equal(out, src) &&
	    (!auto_placed || cpumask_intersects(out, onl)))
		return false;

	/*
	 * A remaining online target keeps the boot isolcpus=domain CPUs in
	 * the mask, for explicit and automatic placements alike.  Only when
	 * runtime isolation removed every online target may an automatic
	 * placement be redirected to online HK_TYPE_DOMAIN CPUs; an
	 * explicit request which lost all targets is preserved.
	 */
	if (!cpumask_intersects(out, onl) && auto_placed)
		__irq_isolation_fallback_mask(data, src, def, hk, onl, out);

	/*
	 * An explicit request which lost every online target, or an
	 * automatic placement without a housekeeping target, is kept as
	 * requested.  Report the mask as unchanged so that the caller does
	 * not retry it after -ENOSPC.
	 */
	if (!cpumask_intersects(out, onl))
		return false;

	return true;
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
	const struct cpumask *hk;
	bool filtered;

	if (!irq_isolation_active() || !irq_isolation_can_filter(data) ||
	    !irqd_can_balance(data) || irqd_affinity_is_managed(data))
		return false;

	rcu_read_lock();
	housekeeping_runtime_isolated(out);
	hk = housekeeping_cpumask(HK_TYPE_DOMAIN);
	filtered = __irq_isolation_select_mask(data, src, out,
					       irq_default_affinity, hk,
					       cpu_online_mask);
	rcu_read_unlock();

	return filtered;
}

/*
 * Return true when the interrupt is programmed on an online CPU which
 * runtime isolation does not exclude.  An empty effective mask means the
 * chip does not report its placement; the caller may retry the request
 * then.
 *
 * Must be called with desc->lock held.
 */
bool irq_isolation_target_valid(struct irq_data *data)
{
	const struct cpumask *eff = irq_data_get_effective_affinity_mask(data);
	bool valid;

	if (cpumask_empty(eff))
		return false;

	rcu_read_lock();
	valid = cpumask_intersects(eff, cpu_online_mask) &&
		!housekeeping_runtime_isolated_intersects(eff);
	rcu_read_unlock();

	return valid;
}

/*
 * Return true when the emergency widening adds a CPU which the failed
 * placement did not try.  @auto_placed is the placement provenance, @def is
 * irq_default_affinity, @hk the HK_TYPE_DOMAIN mask and @onl cpu_online_mask;
 * @full selects the whole housekeeping set for the second retry.  The core
 * keeps no state of its own.  The live @hk pointer is protected by the
 * caller's RCU read lock; a plain mask needs no protection.
 */
bool __irq_isolation_widen_mask(bool auto_placed, bool full,
				const struct cpumask *req,
				const struct cpumask *def,
				const struct cpumask *hk,
				const struct cpumask *onl,
				struct cpumask *out)
{
	const struct cpumask *src;
	bool expanded = false;
	unsigned int cpu;

	if (!auto_placed)
		return false;

	src = full ? hk : def;
	for_each_cpu_and(cpu, src, hk) {
		if (!cpumask_test_cpu(cpu, onl) ||
		    cpumask_test_cpu(cpu, out))
			continue;
		/*
		 * The first placement already offered the request's
		 * housekeeping CPUs, so only a CPU outside @req makes the
		 * full widening worth a retry.  The wider mask built below
		 * still contains those CPUs; this test only decides whether
		 * the retry adds anything.
		 */
		if (full && cpumask_test_cpu(cpu, req))
			continue;
		expanded = true;
		break;
	}
	if (expanded) {
		cpumask_and(out, src, hk);
		cpumask_and(out, out, onl);
	}

	return expanded;
}

/**
 * irq_isolation_widen_mask - Next emergency mask after a failed placement
 * @desc:	Interrupt descriptor
 * @full:	Use the whole housekeeping set instead of irq_default_affinity
 * @req:	The requested mask the first placement was derived from
 * @out:	Holds the mask which just failed; replaced by the wider one
 *
 * An automatically placed interrupt may widen the search to the online
 * housekeeping CPUs when its filtered placement has no vector left.  The
 * administrator's irq_default_affinity is honoured first, so an emergency
 * placement does not spill onto a CPU excluded with irqaffinity= while
 * another default CPU has a vector; @full selects the whole housekeeping
 * set for the second retry.  A mask which adds no CPU outside @out, or no
 * CPU outside @req for the full widening, is not worth a retry: the chip
 * would only rescan a vector matrix it already rejected.  The test and
 * the new mask are computed in one RCU read section.
 *
 * An explicit request is never widened here.
 *
 * Returns: true when @out was replaced with a mask which contains a CPU
 * which was not tried yet.
 */
bool irq_isolation_widen_mask(struct irq_desc *desc, bool full,
			      const struct cpumask *req, struct cpumask *out)
{
	bool expanded;

	rcu_read_lock();
	expanded = __irq_isolation_widen_mask(irq_affinity_is_auto(desc), full,
					      req, irq_default_affinity,
					      housekeeping_cpumask(HK_TYPE_DOMAIN),
					      cpu_online_mask, out);
	rcu_read_unlock();

	return expanded;
}

/*
 * Serializes the static-key update.  housekeeping_update() can run from
 * the cpuset write path and from the queued CPU-hotplug work, and the
 * read-compute-write below must not interleave.  Lock order is
 * irq_isolation_mutex -> cpus_read_lock (taken by static_key_enable());
 * no descriptor lock is taken under it.
 */
static DEFINE_MUTEX(irq_isolation_mutex);

/**
 * irq_isolation_update - Track whether a runtime isolated partition exists
 *
 * Called by housekeeping_update() after the new runtime isolation set has
 * been committed; only cpuset_top_mutex is held.  The set itself is not
 * stored: the filters derive it from the live housekeeping masks.  A
 * system without a runtime partition pays one branch in the placement
 * paths and nothing else.
 */
void irq_isolation_update(void)
{
	bool active;

	guard(mutex)(&irq_isolation_mutex);

	rcu_read_lock();
	active = housekeeping_runtime_isolated_intersects(cpu_possible_mask);
	rcu_read_unlock();

	if (active && !static_key_enabled(&irq_isolation_key))
		static_branch_enable(&irq_isolation_key);
	else if (!active && static_key_enabled(&irq_isolation_key))
		static_branch_disable(&irq_isolation_key);
}
