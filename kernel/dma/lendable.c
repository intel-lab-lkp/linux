// SPDX-License-Identifier: GPL-2.0-only
/*
 * Lendable DMA Contiguous Memory Pool
 *
 * Reserved-memory CMA pool compatible with "lendable-dma-pool" backed by
 * MEMBLOCK_PTEMAP so its pages can be unmapped from the kernel direct map.
 *
 * Copyright (C) 2026 Google LLC
 * Author: Vincent Donnefort <vdonnefort@google.com>
 */

#include <linux/cma.h>
#include <linux/init.h>
#include <linux/memblock.h>
#include <linux/mm.h>
#include <linux/of_reserved_mem.h>

#include "contiguous.h"

/*
 * rmem_cma_ops returns -ENODEV on invalid DT properties so "shared-dma-pool"
 * can fall back to rmem_dma_ops. "lendable-dma-pool" has no fallback, and
 * of_reserved_mem treats -ENODEV as non-fatal (leaving the region reserved),
 * so translate it to -EINVAL.
 */
static int __init rmem_lendable_err(int ret)
{
	return ret == -ENODEV ? -EINVAL : ret;
}

static int __init rmem_lendable_validate(unsigned long node, phys_addr_t *align)
{
	return rmem_lendable_err(rmem_cma_ops.node_validate(node, align));
}

static int __init rmem_lendable_fixup(unsigned long node, phys_addr_t base, phys_addr_t size)
{
	int ret;

	if (!IS_ALIGNED(base | size, CMA_MIN_ALIGNMENT_BYTES))
		return -EINVAL;

	ret = rmem_lendable_err(rmem_cma_ops.node_fixup(node, base, size));
	if (ret)
		return ret;

	return memblock_mark_ptemap(base, size);
}

static int __init rmem_lendable_setup(unsigned long node, struct reserved_mem *rmem)
{
	int ret = rmem_lendable_err(rmem_cma_ops.node_init(node, rmem));

	if (ret)
		memblock_clear_ptemap(rmem->base, rmem->size);

	return ret;
}

static int rmem_lendable_device_init(struct reserved_mem *rmem, struct device *dev)
{
	return rmem_cma_ops.device_init(rmem, dev);
}

static void rmem_lendable_device_release(struct reserved_mem *rmem, struct device *dev)
{
	rmem_cma_ops.device_release(rmem, dev);
}

static const struct reserved_mem_ops rmem_lendable_ops = {
	.node_validate	= rmem_lendable_validate,
	.node_fixup	= rmem_lendable_fixup,
	.node_init	= rmem_lendable_setup,
	.device_init	= rmem_lendable_device_init,
	.device_release	= rmem_lendable_device_release,
};

RESERVEDMEM_OF_DECLARE(cma_lendable, "lendable-dma-pool", &rmem_lendable_ops);
