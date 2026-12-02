/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2026, Google LLC.
 */

#ifndef _LINUX_KHO_ABI_EXTMEM_H
#define _LINUX_KHO_ABI_EXTMEM_H

#include <linux/build_bug.h>
#include <linux/types.h>

/**
 * DOC: extmem kexec handover ABI
 *
 * The "extmem" KHO subtree preserves boot-carved external memory ranges across
 * kexec so the target kernel removes the same physical ranges from memblock
 * before page-allocator setup. Payload memory is omitted from KHO's preserved
 * page radix tree; only &struct kho_extmem_ser is preserved. Any incompatible
 * layout change requires bumping %KHO_EXTMEM_VERSION.
 */

#define EXTMEM_KHO_ENTRY_NAME	"extmem"
#define KHO_EXTMEM_VERSION	1

/**
 * struct kho_extmem_region_ser - Serialized descriptor for one extmem region
 * @base: Physical start address
 * @size: Size in bytes
 * @nid: Target NUMA node ID
 * @align_shift: Base-2 logarithm of region alignment in bytes
 */
struct kho_extmem_region_ser {
	u64 base;
	u64 size;
	s32 nid;
	u32 align_shift;
};

static_assert(sizeof(struct kho_extmem_region_ser) == 24);

/**
 * struct kho_extmem_ser - Root header for the "extmem" KHO subtree
 * @version: ABI version (%KHO_EXTMEM_VERSION)
 * @nr_regions: Number of entries in @regions
 * @regions: Serialized region descriptors
 */
struct kho_extmem_ser {
	u32 version;
	u32 nr_regions;
	struct kho_extmem_region_ser regions[];
};

static_assert(sizeof(struct kho_extmem_ser) == 8);

#endif /* _LINUX_KHO_ABI_EXTMEM_H */
