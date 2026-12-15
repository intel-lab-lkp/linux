/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASM_X86_RING_BUFFER_H
#define _ASM_X86_RING_BUFFER_H

#include <linux/cacheflush.h>
#include <linux/printk.h>
#include <asm/cpufeature.h>

/* Flush cache on persistent ring buffer */
static inline void arch_ring_buffer_flush_range(unsigned long start,
						unsigned long end)
{
	if (start >= end)
		return;

	if (!cpu_feature_enabled(X86_FEATURE_CLFLUSH)) {
		pr_warn_once("x86/tracing: CLFLUSH is not supported; cannot flush persistent ring buffer cache\n");
		return;
	}

	clflush_cache_range((void *)start, end - start);
}

#endif /* _ASM_X86_RING_BUFFER_H */
