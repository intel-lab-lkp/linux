// SPDX-License-Identifier: GPL-2.0-or-later
#include "alloc_multi_api.h"
#include "../mm_init.h"
#include <linux/align.h>

static void setup_fragmented_32k(phys_addr_t base)
{
	reset_memblock_regions();
	ASSERT_EQ(memblock_add(base, SZ_32K), 0);
	ASSERT_EQ(memblock_reserve(base + SZ_4K, SZ_4K), 0);
	ASSERT_EQ(memblock_reserve(base + 5 * SZ_4K, SZ_4K), 0);
}

static int alloc_multi_checks(void)
{
	struct memblock_contig_range ranges[4];
	phys_addr_t base = ALIGN(dummy_physical_memory_base(), SZ_4K);
	int nr;

	PREFIX_PUSH();

	/* Bottom-up trim across 4K, 12K, and 8K free spans, sorted by base. */
	setup_fragmented_32k(base);
	nr = memblock_reserve_contig_multi(SZ_16K, SZ_4K, SZ_4K, base,
					   NUMA_NO_NODE, 0, ranges, 4);
	ASSERT_EQ(nr, 2);
	ASSERT_EQ(ranges[0].base, base + SZ_8K);
	ASSERT_EQ(ranges[0].size, 3 * SZ_4K);
	ASSERT_EQ(ranges[1].base, base + 6 * SZ_4K);
	ASSERT_EQ(ranges[1].size, SZ_4K);

	/* Top-down trim on the same layout takes the upper 4K of [24K, 32K). */
	setup_fragmented_32k(base);
	nr = memblock_reserve_contig_multi(SZ_16K, SZ_4K, SZ_4K, base,
					   NUMA_NO_NODE,
					   MEMBLOCK_CONTIG_TOP_DOWN, ranges, 4);
	ASSERT_EQ(nr, 2);
	ASSERT_EQ(ranges[0].base, base + SZ_8K);
	ASSERT_EQ(ranges[0].size, 3 * SZ_4K);
	ASSERT_EQ(ranges[1].base, base + 7 * SZ_4K);
	ASSERT_EQ(ranges[1].size, SZ_4K);

	/* Range straddling min_addr is clamped at min_addr, not skipped. */
	reset_memblock_regions();
	ASSERT_EQ(memblock_add(base, SZ_32K), 0);
	nr = memblock_reserve_contig_multi(SZ_16K, SZ_4K, SZ_4K, base + SZ_8K,
					   NUMA_NO_NODE, 0, ranges, 2);
	ASSERT_EQ(nr, 1);
	ASSERT_EQ(ranges[0].base, base + SZ_8K);
	ASSERT_EQ(ranges[0].size, SZ_16K);

	/* Unsatisfied strict request rolls back partial reservations. */
	reset_memblock_regions();
	ASSERT_EQ(memblock_add(base, SZ_32K), 0);
	ASSERT_EQ(memblock_reserve(base + SZ_8K, SZ_8K), 0);
	nr = memblock_reserve_contig_multi(7 * SZ_4K, SZ_4K, SZ_4K, base,
					   NUMA_NO_NODE, 0, ranges, 4);
	ASSERT_EQ(nr, -ENOMEM);
	ASSERT_EQ(memblock.reserved.cnt, 1);
	ASSERT_EQ(memblock.reserved.total_size, SZ_8K);

	/* ALLOW_PARTIAL reserves all aligned spans up to PHYS_ADDR_MAX. */
	nr = memblock_reserve_contig_multi(PHYS_ADDR_MAX, SZ_4K, SZ_4K, base,
					   NUMA_NO_NODE,
					   MEMBLOCK_CONTIG_TOP_DOWN |
					   MEMBLOCK_CONTIG_ALLOW_PARTIAL,
					   ranges, 4);
	ASSERT_EQ(nr, 2);
	ASSERT_EQ(ranges[0].base, base);
	ASSERT_EQ(ranges[0].size, SZ_8K);
	ASSERT_EQ(ranges[1].base, base + SZ_16K);
	ASSERT_EQ(ranges[1].size, SZ_16K);

	/* Non-mirrored spans remain eligible under mirrored_kernelcore. */
	reset_memblock_regions();
	ASSERT_EQ(memblock_add(base, SZ_32K), 0);
	mirrored_kernelcore = true;
	ASSERT_EQ(memblock_mark_mirror(base, SZ_8K), 0);
	nr = memblock_reserve_contig_multi(SZ_16K, SZ_4K, SZ_4K, base,
					   NUMA_NO_NODE, 0, ranges, 2);
	ASSERT_EQ(nr, 1);
	ASSERT_EQ(ranges[0].base, base + SZ_8K);
	mirrored_kernelcore = false;

	test_pass_pop();
	return 0;
}

int memblock_alloc_multi_checks(void)
{
	prefix_reset();
	prefix_push("memblock_reserve_contig_multi");
	test_print("Running memblock_reserve_contig_multi tests...\n");

	reset_memblock_attributes();
	dummy_physical_memory_init();
	run_top_down(alloc_multi_checks);
	run_bottom_up(alloc_multi_checks);
	dummy_physical_memory_cleanup();
	prefix_pop();

	return 0;
}
