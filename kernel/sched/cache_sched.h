/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Cache-aware scheduling: the interface between fair.c and the cache
 * group's own compilation unit, kernel/sched/cache_sched.c.
 */
#ifndef _KERNEL_SCHED_CACHE_SCHED_H
#define _KERNEL_SCHED_CACHE_SCHED_H

#include <linux/sched.h>

#ifdef CONFIG_SCHED_CACHE

struct sched_cache_group *
sched_cache_alloc_group(struct sched_cache_time __percpu *_pcpu_sched);
void sched_cache_group_put(struct sched_cache_group *grp);
void sched_cache_group_detach(struct sched_cache_group *grp);

#endif /* CONFIG_SCHED_CACHE */

#endif /* _KERNEL_SCHED_CACHE_SCHED_H */
