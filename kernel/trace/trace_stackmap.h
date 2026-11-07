/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _TRACE_STACKMAP_H
#define _TRACE_STACKMAP_H

#include <linux/types.h>

#define FTRACE_STACKMAP_MAX_DEPTH	64

/* A cookie holds the generation in its high half and the slot below. */
#define FTRACE_STACKMAP_COOKIE_GEN_SHIFT	32

struct trace_array;
struct ftrace_stackmap;

int ftrace_stackmap_alloc(struct trace_array *tr);
bool ftrace_stackmap_get_cookie(struct ftrace_stackmap *smap,
				unsigned long *ips, unsigned int nr_entries,
				u64 *cookie);

extern const struct file_operations ftrace_stackmap_fops;
extern const struct file_operations ftrace_stackmap_stat_fops;

#endif /* _TRACE_STACKMAP_H */
