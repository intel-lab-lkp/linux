// SPDX-License-Identifier: GPL-2.0-only

#include <linux/ioport.h>
#include <linux/mm.h>
#include <linux/pfn.h>
#include <asm/io.h>
#include <asm/page.h>

struct devmem_ram_range {
	unsigned long next_pfn;
	unsigned long end_pfn;
	bool complete;
};

static int devmem_ram_range_check(unsigned long pfn, unsigned long nr_pages,
				  void *arg)
{
	struct devmem_ram_range *range = arg;
	unsigned long last_pfn;

	if (pfn != range->next_pfn)
		return 1;

	last_pfn = pfn + nr_pages - 1;
	if (last_pfn < pfn)
		return 1;
	if (last_pfn > range->end_pfn)
		last_pfn = range->end_pfn;

	for (;;) {
		if (!pfn_valid(pfn))
			return 1;
		if (pfn == last_pfn)
			break;
		pfn++;
	}

	if (last_pfn == range->end_pfn) {
		range->complete = true;
		return 0;
	}

	range->next_pfn = last_pfn + 1;
	return 0;
}

/*
 * You really should not be using read() or write() on /dev/mem. Restrict
 * these operations to ranges that are completely covered by System RAM with
 * valid struct page backing. Device access should use proper I/O accessors,
 * and /dev/mem mmap() keeps its separate policy below.
 */
int valid_phys_addr_range(phys_addr_t addr, size_t size)
{
	struct devmem_ram_range range;
	phys_addr_t end;
	phys_addr_t linear_start;
	unsigned long start_pfn;
	unsigned long nr_pages;

	if (!size)
		return 1;

	end = addr + size - 1;
	if (end < addr)
		return 0;

	linear_start = __pa(PAGE_OFFSET);
	if (addr < linear_start)
		return 0;

	start_pfn = PHYS_PFN(addr);
	range.end_pfn = PHYS_PFN(end);
	if (range.end_pfn < start_pfn)
		return 0;

	nr_pages = range.end_pfn - start_pfn + 1;
	range.next_pfn = start_pfn;
	range.complete = false;

	return !walk_system_ram_range(start_pfn, nr_pages, &range,
				      devmem_ram_range_check) &&
	       range.complete;
}

/*
 * Preserve the existing /dev/mem mmap() range policy. Access filtering for
 * mmap() is still handled by range_is_allowed().
 */
int valid_mmap_phys_addr_range(unsigned long pfn, size_t size)
{
	return 1;
}
