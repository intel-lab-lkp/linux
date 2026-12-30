// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * KUnit synthetic performance benchmark for the page allocator.
 *
 * (C) 2009 Linux Foundation, Christoph Lameter <christoph.lameter@sifive.com>
 * (C) 2026 Google LLC, David Rientjes <rientjes@google.com>
 */
#include <kunit/test.h>
#include <linux/cpumask.h>
#include <linux/gfp.h>
#include <linux/minmax.h>
#include <linux/mm.h>

#include "bench.h"

#define TEST_COUNT 1000

/* Highest order used by the concurrent tests, which allocate on every CPU. */
#define CONCURRENT_MAX_ORDER min(5, MAX_PAGE_ORDER)

/*
 * This is a benchmark, not a stress test: fail the allocation rather than
 * retry hard or invoke the oom killer if the system is short on memory.
 */
#define TEST_GFP (GFP_KERNEL | __GFP_COMP | __GFP_NOWARN | __GFP_NORETRY)

/*
 * Test 1: Allocate TEST_COUNT pages of each order, then free them all.
 */
static void page_alloc_test_alloc_then_free(struct kunit *test)
{
	char alloc_buf[BENCH_FMT_LEN], free_buf[BENCH_FMT_LEN];
	struct bench_stat alloc, free;
	struct page **pages;
	unsigned int order;
	unsigned int nr, i;

	pages = kunit_kcalloc(test, TEST_COUNT, sizeof(*pages), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pages);

	for (order = 0; order <= MAX_PAGE_ORDER; order++) {
		bench_start(&alloc);
		for (nr = 0; nr < TEST_COUNT; nr++) {
			struct page *page = alloc_pages(TEST_GFP, order);

			if (!page)
				break;
			pages[nr] = page;
		}
		bench_stop(&alloc, nr);

		bench_start(&free);
		for (i = 0; i < nr; i++)
			__free_pages(pages[i], order);
		bench_stop(&free, nr);

		if (!nr) {
			kunit_info(test, "order %u: unable to allocate pages\n", order);
			continue;
		}

		kunit_info(test, "order %u: %u ops: alloc_pages -> %s, __free_pages -> %s\n",
			   order, nr, bench_fmt(alloc_buf, &alloc),
			   bench_fmt(free_buf, &free));
	}
}

/*
 * Test 2: Allocate a page of each order and immediately free it, TEST_COUNT
 * times.
 */
static void page_alloc_test_alloc_free_pair(struct kunit *test)
{
	char buf[BENCH_FMT_LEN];
	struct bench_stat pair;
	unsigned int order;
	unsigned int nr;

	for (order = 0; order <= MAX_PAGE_ORDER; order++) {
		bench_start(&pair);
		for (nr = 0; nr < TEST_COUNT; nr++) {
			struct page *page = alloc_pages(TEST_GFP, order);

			if (!page)
				break;
			__free_pages(page, order);
		}
		bench_stop(&pair, nr);

		if (!nr) {
			kunit_info(test, "order %u: unable to allocate pages\n", order);
			continue;
		}

		kunit_info(test, "order %u: %u ops: alloc/free pair -> %s\n",
			   order, nr, bench_fmt(buf, &pair));
	}
}

/*
 * Concurrent tests, see bench_run_concurrent().  bench_ctx.arg is the order
 * and bench_thread.objs holds the allocated pages.
 */

/*
 * Allocate TEST_COUNT pages and later free them all again.
 */
static void alloc_then_free_phase1(struct bench_thread *t)
{
	unsigned int order = t->ctx->arg;
	void **pages = t->objs;
	unsigned int nr;

	bench_start(&t->alloc);
	for (nr = 0; nr < TEST_COUNT; nr++) {
		struct page *page = alloc_pages(TEST_GFP, order);

		if (!page)
			break;
		pages[nr] = page;
	}
	bench_stop(&t->alloc, nr);
}

static void alloc_then_free_phase2(struct bench_thread *t)
{
	unsigned int order = t->ctx->arg;
	void **pages = t->objs;
	unsigned int nr = t->alloc.ops;
	unsigned int i;

	bench_start(&t->free);
	for (i = 0; i < nr; i++)
		__free_pages(pages[i], order);
	bench_stop(&t->free, nr);
}

/*
 * Allocate a page and immediately free it, TEST_COUNT times.
 */
static void alloc_free_pair_phase1(struct bench_thread *t)
{
	unsigned int order = t->ctx->arg;
	unsigned int nr;

	bench_start(&t->alloc);
	for (nr = 0; nr < TEST_COUNT; nr++) {
		struct page *page = alloc_pages(TEST_GFP, order);

		if (!page)
			break;
		__free_pages(page, order);
	}
	bench_stop(&t->alloc, nr);
}

/*
 * Allocate TEST_COUNT pages on every CPU except one, and then free all of the
 * pages from that one CPU.
 */
static void remote_free_phase1(struct bench_thread *t)
{
	/* Perform no allocations on the freeing CPU */
	if (t->cpu == t->ctx->single_cpu)
		return;

	alloc_then_free_phase1(t);
}

static void remote_free_phase2(struct bench_thread *t)
{
	struct bench_ctx *ctx = t->ctx;
	struct bench_thread *threads = ctx->threads;
	unsigned int order = ctx->arg;
	unsigned int nr = 0;
	unsigned int cpu, i;

	/* All frees are completed on a single CPU */
	if (t->cpu != ctx->single_cpu)
		return;

	bench_start(&t->free);
	for_each_online_cpu(cpu) {
		void **pages = threads[cpu].objs;
		unsigned int ops = threads[cpu].alloc.ops;

		for (i = 0; i < ops; i++)
			__free_pages(pages[i], order);
		nr += ops;
	}
	bench_stop(&t->free, nr);
}

static int page_alloc_run_concurrent(void (*phase1)(struct bench_thread *t),
				     void (*phase2)(struct bench_thread *t),
				     unsigned int order,
				     struct bench_stat *alloc,
				     struct bench_stat *free)
{
	return bench_run_concurrent("pa_bench", phase1, phase2, order,
				    TEST_COUNT, alloc, free);
}

/*
 * Test 3: Concurrently allocate TEST_COUNT pages on all CPUs, then
 * concurrently free them.
 */
static void page_alloc_test_concurrent_alloc_then_free(struct kunit *test)
{
	char alloc_buf[BENCH_FMT_LEN], free_buf[BENCH_FMT_LEN];
	struct bench_stat alloc, free;
	unsigned int order;
	int cpus;

	for (order = 0; order <= CONCURRENT_MAX_ORDER; order++) {
		cpus = page_alloc_run_concurrent(alloc_then_free_phase1,
						 alloc_then_free_phase2,
						 order, &alloc, &free);
		KUNIT_ASSERT_GT(test, cpus, 0);

		if (!alloc.ops) {
			kunit_info(test, "order %u: unable to allocate pages\n", order);
			continue;
		}

		kunit_info(test, "order %u: %d cpus, %llu ops: alloc_pages -> %s, __free_pages -> %s\n",
			   order, cpus, alloc.ops, bench_fmt(alloc_buf, &alloc),
			   bench_fmt(free_buf, &free));
	}
}

/*
 * Test 4: Concurrently allocate and immediately free pages on all CPUs.
 */
static void page_alloc_test_concurrent_alloc_free_pair(struct kunit *test)
{
	struct bench_stat pair, unused;
	char buf[BENCH_FMT_LEN];
	unsigned int order;
	int cpus;

	for (order = 0; order <= CONCURRENT_MAX_ORDER; order++) {
		cpus = page_alloc_run_concurrent(alloc_free_pair_phase1, NULL,
						 order, &pair, &unused);
		KUNIT_ASSERT_GT(test, cpus, 0);

		if (!pair.ops) {
			kunit_info(test, "order %u: unable to allocate pages\n", order);
			continue;
		}

		kunit_info(test, "order %u: %d cpus, %llu ops: alloc/free pair -> %s\n",
			   order, cpus, pair.ops, bench_fmt(buf, &pair));
	}
}

/*
 * Test 5: Concurrently allocate TEST_COUNT pages on all CPUs but one, then
 * free all of the pages from that one CPU.
 */
static void page_alloc_test_remote_free(struct kunit *test)
{
	char alloc_buf[BENCH_FMT_LEN], free_buf[BENCH_FMT_LEN];
	struct bench_stat alloc, free;
	unsigned int order;
	int cpus;

	if (num_online_cpus() < 2)
		kunit_skip(test, "remote free requires at least 2 online CPUs");

	for (order = 0; order <= CONCURRENT_MAX_ORDER; order++) {
		cpus = page_alloc_run_concurrent(remote_free_phase1,
						 remote_free_phase2,
						 order, &alloc, &free);
		KUNIT_ASSERT_GT(test, cpus, 0);

		/* CPUs may have gone offline since the check above */
		if (cpus < 2)
			kunit_skip(test, "remote free requires at least 2 online CPUs");

		if (!alloc.ops) {
			kunit_info(test, "order %u: unable to allocate pages\n", order);
			continue;
		}

		kunit_info(test, "order %u: %d cpus, %llu ops: alloc_pages -> %s, remote __free_pages -> %s\n",
			   order, cpus, alloc.ops, bench_fmt(alloc_buf, &alloc),
			   bench_fmt(free_buf, &free));
	}
}

static struct kunit_case page_alloc_test_cases[] = {
	KUNIT_CASE_SLOW(page_alloc_test_alloc_then_free),
	KUNIT_CASE_SLOW(page_alloc_test_alloc_free_pair),
	KUNIT_CASE_SLOW(page_alloc_test_concurrent_alloc_then_free),
	KUNIT_CASE_SLOW(page_alloc_test_concurrent_alloc_free_pair),
	KUNIT_CASE_SLOW(page_alloc_test_remote_free),
	{}
};

static struct kunit_suite page_alloc_test_suite = {
	.name = "page_alloc",
	.test_cases = page_alloc_test_cases,
};
kunit_test_suite(page_alloc_test_suite);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Christoph Lameter <christoph.lameter@sifive.com>");
MODULE_AUTHOR("David Rientjes <rientjes@google.com>");
MODULE_DESCRIPTION("KUnit benchmark test for the page allocator");
