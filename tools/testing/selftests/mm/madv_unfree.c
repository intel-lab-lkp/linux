// SPDX-License-Identifier: GPL-2.0-only
/*
 * MADV_UNFREE: keep what is left of a range given up with MADV_FREE.
 *
 * MADV_PAGEOUT stands in for memory pressure: it has reclaim look at exactly
 * the pages of the range, and reclaim frees a lazyfree page where it would
 * write any other anonymous page to swap.
 */

#define _GNU_SOURCE
#include "kselftest_harness.h"
#include <asm-generic/mman.h> /* Force the import of the tools version. */
#include <errno.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <linux/mman.h>
#include <unistd.h>
#include "vm_util.h"

#ifndef MADV_UNFREE
#define MADV_UNFREE 7
#endif

#define FILL 0xa5

static size_t page_size;

static void fill(char *p, size_t len)
{
	size_t i;

	memset(p, FILL, len);
	for (i = 0; i < len / page_size; i++)
		*(uint64_t *)(p + i * page_size) = i + 1;
}

static bool page_intact(const char *p, size_t i)
{
	const char *page = p + i * page_size;

	return *(const uint64_t *)page == i + 1 &&
	       (unsigned char)page[page_size - 1] == FILL;
}

static bool page_zero(const char *p, size_t i)
{
	const char *page = p + i * page_size;

	return *(const uint64_t *)page == 0 && page[page_size - 1] == 0;
}

static size_t count_intact(const char *p, size_t len)
{
	size_t i, n = 0;

	for (i = 0; i < len / page_size; i++)
		n += page_intact(p, i);
	return n;
}

static size_t count_zero(const char *p, size_t len)
{
	size_t i, n = 0;

	for (i = 0; i < len / page_size; i++)
		n += page_zero(p, i);
	return n;
}

/*
 * A speculative reference can keep a page from being freed for a moment, so
 * try for a while, as droppable.c does.
 */
static bool pageout_until_zero(char *p, size_t len)
{
	int tries;

	for (tries = 0; tries < 10; tries++) {
		if (madvise(p, len, MADV_PAGEOUT))
			return false;
		if (count_zero(p, len) == len / page_size)
			return true;
		sleep(1);
	}
	return false;
}

static unsigned long lazyfree_kb(void)
{
	unsigned long kb = 0;
	char line[128];
	FILE *f;

	f = fopen("/proc/self/smaps_rollup", "r");
	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "LazyFree: %lu kB", &kb) == 1)
			break;
	fclose(f);
	return kb;
}

FIXTURE(unfree)
{
	char *area;	/* what was mapped */
	size_t area_len;
	char *p;	/* the part the tests use, aligned to its own size */
	size_t len;
};

FIXTURE_VARIANT(unfree)
{
	bool thp;
};

FIXTURE_VARIANT_ADD(unfree, small_pages)
{
	.thp = false,
};

FIXTURE_VARIANT_ADD(unfree, huge_pmd)
{
	.thp = true,
};

FIXTURE_SETUP(unfree)
{
	cpu_set_t one;
	int cpu;

	page_size = getpagesize();

	/*
	 * MADV_FREE moves pages to the lazyfree state through a per-CPU batch
	 * that later calls drain on the CPU they run on. Stay on one CPU so
	 * that the tests know which state they are looking at.
	 */
	cpu = sched_getcpu();
	if (cpu >= 0) {
		CPU_ZERO(&one);
		CPU_SET(cpu, &one);
		sched_setaffinity(0, sizeof(one), &one);
	}

	self->len = read_pmd_pagesize();
	if (!self->len)
		self->len = 2UL << 20;
	self->area_len = 2 * self->len;
	self->area = mmap(NULL, self->area_len, PROT_READ | PROT_WRITE,
			  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	ASSERT_NE(self->area, MAP_FAILED);
	self->p = (char *)(((uintptr_t)self->area + self->len - 1) &
			   ~(self->len - 1));

	if (madvise(self->p, self->len, MADV_UNFREE)) {
		ASSERT_EQ(errno, EINVAL);
		SKIP(return, "MADV_UNFREE is not supported");
	}

	if (variant->thp) {
		if (madvise(self->p, self->len, MADV_HUGEPAGE))
			SKIP(return, "MADV_HUGEPAGE is not supported");
		fill(self->p, self->len);
		if (!check_huge_anon(self->p, self->len, 1, self->len))
			SKIP(return, "no huge page was given");
	} else {
		madvise(self->p, self->len, MADV_NOHUGEPAGE);
		fill(self->p, self->len);
	}

	/* Does MADV_PAGEOUT free lazyfree pages here at all? */
	ASSERT_EQ(madvise(self->p, self->len, MADV_FREE), 0);
	if (!pageout_until_zero(self->p, self->len))
		SKIP(return, "MADV_PAGEOUT does not free MADV_FREE pages here");

	/*
	 * Looking at the freed pages mapped the zero page. Unmap it, so that
	 * filling the range again can be given a huge page again.
	 */
	ASSERT_EQ(madvise(self->p, self->len, MADV_DONTNEED), 0);
	fill(self->p, self->len);
	if (variant->thp && !check_huge_anon(self->p, self->len, 1, self->len))
		SKIP(return, "no huge page was given the second time");
}

FIXTURE_TEARDOWN(unfree)
{
	munmap(self->area, self->area_len);
}

/* The pages were only queued for the lazyfree state when MADV_UNFREE ran. */
TEST_F(unfree, kept_when_free_was_still_queued)
{
	int i;

	ASSERT_EQ(madvise(self->p, self->len, MADV_FREE), 0);
	ASSERT_EQ(madvise(self->p, self->len, MADV_UNFREE), 0);

	for (i = 0; i < 3; i++)
		ASSERT_EQ(madvise(self->p, self->len, MADV_PAGEOUT), 0);

	ASSERT_EQ(count_intact(self->p, self->len), self->len / page_size);
}

/* The pages were lazyfree already: smaps says so before, and not after. */
TEST_F(unfree, kept_when_already_lazyfree)
{
	unsigned long before, freed;
	int i;

	before = lazyfree_kb();
	ASSERT_EQ(madvise(self->p, self->len, MADV_FREE), 0);
	/* The second call starts by draining what the first one queued. */
	ASSERT_EQ(madvise(self->p, self->len, MADV_FREE), 0);
	freed = lazyfree_kb();
	if (freed != before + self->len / 1024)
		SKIP(return, "the pages did not all turn lazyfree (%lu kB of %zu)",
		     freed - before, self->len / 1024);

	ASSERT_EQ(madvise(self->p, self->len, MADV_UNFREE), 0);
	ASSERT_EQ(lazyfree_kb(), before);

	for (i = 0; i < 3; i++)
		ASSERT_EQ(madvise(self->p, self->len, MADV_PAGEOUT), 0);

	ASSERT_EQ(count_intact(self->p, self->len), self->len / page_size);

	/* And it can be given up again. */
	ASSERT_EQ(madvise(self->p, self->len, MADV_FREE), 0);
	ASSERT_TRUE(pageout_until_zero(self->p, self->len));
}

/* Only the half that was taken back is kept. */
TEST_F(unfree, half)
{
	size_t half = self->len / 2;

	if (variant->thp)
		SKIP(return, "one huge page is kept or freed as a whole");

	ASSERT_EQ(madvise(self->p, self->len, MADV_FREE), 0);
	ASSERT_EQ(madvise(self->p, half, MADV_UNFREE), 0);

	ASSERT_TRUE(pageout_until_zero(self->p + half, half));
	ASSERT_EQ(count_intact(self->p, half), half / page_size);
}

/* What reclaim already freed is not brought back, and is usable again. */
TEST_F(unfree, freed_pages_stay_freed)
{
	ASSERT_EQ(madvise(self->p, self->len, MADV_FREE), 0);
	ASSERT_TRUE(pageout_until_zero(self->p, self->len));

	ASSERT_EQ(madvise(self->p, self->len, MADV_UNFREE), 0);
	ASSERT_EQ(count_zero(self->p, self->len), self->len / page_size);

	fill(self->p, self->len);
	ASSERT_EQ(count_intact(self->p, self->len), self->len / page_size);
}

TEST(refused)
{
	size_t len = 16 * getpagesize();
	char *p;

	p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
		 -1, 0);
	ASSERT_NE(p, MAP_FAILED);
	if (madvise(p, len, MADV_UNFREE)) {
		ASSERT_EQ(errno, EINVAL);
		SKIP(return, "MADV_UNFREE is not supported");
	}

	/* Nothing mapped. */
	ASSERT_EQ(munmap(p, len), 0);
	ASSERT_EQ(madvise(p, len, MADV_UNFREE), -1);
	ASSERT_EQ(errno, ENOMEM);

	/* Not anonymous memory in the kernel's sense: it is shmem. */
	p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS,
		 -1, 0);
	ASSERT_NE(p, MAP_FAILED);
	ASSERT_EQ(madvise(p, len, MADV_UNFREE), -1);
	ASSERT_EQ(errno, EINVAL);
	ASSERT_EQ(munmap(p, len), 0);

	/* Droppable memory is freed whatever was written to it. */
	p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_DROPPABLE,
		 -1, 0);
	if (p != MAP_FAILED) {
		ASSERT_EQ(madvise(p, len, MADV_UNFREE), -1);
		ASSERT_EQ(errno, EINVAL);
		ASSERT_EQ(munmap(p, len), 0);
	}
}

TEST_HARNESS_MAIN
