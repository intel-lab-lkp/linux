/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _KERNEL_RESOURCE_INTERNAL_H
#define _KERNEL_RESOURCE_INTERNAL_H

#include <linux/ioport.h>

#if IS_ENABLED(CONFIG_KUNIT)
/* Exposed for kernel/resource_kunit.c */
void __reserve_region_with_split(struct resource *root, resource_size_t start,
				 resource_size_t end, const char *name,
				 struct resource **hint);
struct memblock_type;
void __reserve_memblock_resources(struct memblock_type *type,
				  struct resource *res, unsigned int nr,
				  const char *name);
#endif

#endif /* _KERNEL_RESOURCE_INTERNAL_H */
