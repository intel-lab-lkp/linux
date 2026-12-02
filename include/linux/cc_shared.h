/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_CC_SHARED_H
#define _LINUX_CC_SHARED_H

#include <linux/gfp_types.h>
#include <linux/types.h>

/*
 * Architectures may override this to return the granule used for transitions
 * between private and shared memory. The value must be a power of two and no
 * smaller than PAGE_SIZE.
 */
size_t arch_cc_shared_granule_size(void);

size_t cc_shared_granule_size(void);
int cc_shared_round_size(size_t requested, size_t *size);
bool cc_shared_range_valid(phys_addr_t base, size_t size);
int cc_make_shared(void *addr, size_t size);
int cc_make_private(void *addr, size_t size);
void *alloc_cc_shared_node(int nid, gfp_t gfp, size_t len);
void *alloc_cc_shared(gfp_t gfp, size_t len);
size_t cc_shared_alloc_size(void *addr);
void free_cc_shared(void *addr);

#endif /* _LINUX_CC_SHARED_H */
