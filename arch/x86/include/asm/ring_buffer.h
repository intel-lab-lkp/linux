/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASM_X86_RING_BUFFER_H
#define _ASM_X86_RING_BUFFER_H

#include <linux/cacheflush.h>
#include <linux/minmax.h>
#include <linux/sizes.h>
#include <asm/cpufeature.h>
#include <asm/special_insns.h>

/* Flush cache on persistent ring buffer */
static inline void arch_ring_buffer_flush_range(unsigned long start,
						unsigned long end)
{
	if (start >= end)
		return;

	if (!cpu_feature_enabled(X86_FEATURE_CLFLUSH)) {
		wbinvd();
		return;
	}

	while (start < end) {
		unsigned int size = min_t(unsigned long, end - start, SZ_2G);

		clflush_cache_range((void *)start, size);
		start += size;
	}
}

#endif /* _ASM_X86_RING_BUFFER_H */
