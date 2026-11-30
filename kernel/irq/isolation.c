// SPDX-License-Identifier: GPL-2.0-only
/*
 * Runtime IRQ isolation for cpuset isolated partitions.
 *
 * The requested affinity of an interrupt is never changed here.  A mask
 * derived from housekeeping tells irq_do_set_affinity() which CPUs must not
 * be programmed into the chip.
 */

#include <linux/cpumask.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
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

