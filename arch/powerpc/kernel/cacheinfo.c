// SPDX-License-Identifier: GPL-2.0-only
/*
 * PowerPC cacheinfo support using generic cacheinfo
 *
 * Copyright 2008,2026 IBM Corporation
 *
 * Author: Nathan Lynch
 * Author: Shrikanth Hegde
 */

#include <linux/cacheinfo.h>
#include <linux/cpumask.h>
#include <linux/errno.h>
#include <linux/of.h>
#include <linux/percpu.h>

#include <asm/cputhreads.h>
#include <asm/smp.h>

/*
 * A firmware CPU node can represent multiple hardware cache groups.
 * Use the first logical CPU in the corresponding thread-group mask as
 * the identifier of that cache instance.
 */
int cacheinfo_get_arch_id(unsigned int cpu, unsigned int level,
			  unsigned int *id)
{
	const struct cpumask *mask = NULL;

	if (has_big_cores && level == 1)
		mask = per_cpu(thread_group_l1_cache_map, cpu);
	else if (thread_group_shares_l2 && level == 2)
		mask = per_cpu(thread_group_l2_cache_map, cpu);
	else if (thread_group_shares_l3 && level == 3)
		mask = per_cpu(thread_group_l3_cache_map, cpu);

	if (!mask || cpumask_empty(mask))
		return -ENOENT;

	*id = cpumask_first(mask);
	if (*id >= nr_cpu_ids)
		return -ENOENT;

	return 0;
}

static void powerpc_cache_leaf_init(struct cacheinfo *leaf,
				    unsigned int level,
				    enum cache_type type)
{
	leaf->level = level;
	leaf->type = type;
}

/*
 * A node carrying cache-unified represents one unified cache leaf.
 * Other nodes represent separate data and instruction cache leaves.
 *
 * Few older powerpc implementation may have unified cache without
 * explicit cache-unified and only specify cache-size.
 */
static bool powerpc_cache_is_unified(struct device_node *np)
{
	return of_property_read_bool(np, "cache-unified") ||
	       of_property_present(np, "cache-size");
}

static unsigned int powerpc_cache_leaves(struct device_node *np)
{
	return powerpc_cache_is_unified(np) ? 1 : 2;
}

int init_cache_level(unsigned int cpu)
{
	struct cpu_cacheinfo *ci = get_cpu_cacheinfo(cpu);
	struct device_node *next;
	struct device_node *np;
	unsigned int leaves = 0;
	unsigned int levels = 0;

	np = of_cpu_device_node_get(cpu);
	if (!np)
		return -ENOENT;

	for (;;) {
		leaves += powerpc_cache_leaves(np);
		levels++;

		next = of_find_next_cache_node(np);
		of_node_put(np);
		np = next;

		if (!np)
			break;
	}

	if (!leaves)
		return -ENOENT;

	ci->num_levels = levels;
	ci->num_leaves = leaves;

	return 0;
}

int populate_cache_leaves(unsigned int cpu)
{
	struct cpu_cacheinfo *ci = get_cpu_cacheinfo(cpu);
	struct cacheinfo *leaf = ci->info_list;
	struct device_node *next;
	struct device_node *np;
	unsigned int index = 0;
	unsigned int level = 1;

	np = of_cpu_device_node_get(cpu);
	if (!np)
		return -ENOENT;

	for (;;) {
		bool unified = powerpc_cache_is_unified(np);

		if (unified) {
			if (index >= ci->num_leaves)
				goto err;

			powerpc_cache_leaf_init(&leaf[index++], level,
						CACHE_TYPE_UNIFIED);
		} else {
			if (index + 1 >= ci->num_leaves)
				goto err;

			powerpc_cache_leaf_init(&leaf[index++], level,
						CACHE_TYPE_DATA);
			powerpc_cache_leaf_init(&leaf[index++], level,
						CACHE_TYPE_INST);
		}

		next = of_find_next_cache_node(np);
		of_node_put(np);
		np = next;

		if (!np)
			break;

		level++;
	}

	if (index != ci->num_leaves)
		return -EINVAL;

	return 0;

err:
	of_node_put(np);
	return -EINVAL;
}
