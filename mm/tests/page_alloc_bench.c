// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * KUnit synthetic performance benchmark for the page allocator.
 *
 * (C) 2009 Linux Foundation, Christoph Lameter <christoph.lameter@sifive.com>
 * (C) 2026 Google LLC, David Rientjes <rientjes@google.com>
 */
#include <kunit/test.h>
#include <linux/cache.h>
#include <linux/completion.h>
#include <linux/cpu.h>
#include <linux/cpumask.h>
#include <linux/err.h>
#include <linux/gfp.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/timex.h>
#include <linux/topology.h>

#define TEST_COUNT 1000

/* Highest order used by the concurrent tests, which allocate on every CPU. */
#define CONCURRENT_MAX_ORDER min(5, MAX_PAGE_ORDER)

/*
 * This is a benchmark, not a stress test: fail the allocation rather than
 * retry hard or invoke the oom killer if the system is short on memory.
 */
#define TEST_GFP (GFP_KERNEL | __GFP_COMP | __GFP_NOWARN | __GFP_NORETRY)

#define BENCH_FMT_LEN 48

struct bench_stat {
	cycles_t start_cycles;
	u64 start_ns;
	u64 cycles;
	u64 ns;
	u64 ops;
};

static void bench_start(struct bench_stat *stat)
{
	stat->start_cycles = get_cycles();
	stat->start_ns = ktime_get_ns();
}

static void bench_stop(struct bench_stat *stat, u64 ops)
{
	u64 stop_ns = ktime_get_ns();
	cycles_t stop_cycles = get_cycles();

	stat->cycles = (cycles_t)(stop_cycles - stat->start_cycles);
	stat->ns = stop_ns - stat->start_ns;
	stat->ops = ops;
}

static void bench_add(struct bench_stat *sum, const struct bench_stat *stat)
{
	sum->cycles += stat->cycles;
	sum->ns += stat->ns;
	sum->ops += stat->ops;
}

/* Format the average cost of an operation; not all arches have get_cycles() */
static const char *bench_fmt(char *buf, const struct bench_stat *stat)
{
	u64 ops = max(stat->ops, 1);
	u64 cycles = div64_u64(stat->cycles, ops);
	u64 ns = div64_u64(stat->ns, ops);

	if (cycles)
		scnprintf(buf, BENCH_FMT_LEN, "%llu cycles (%llu ns/op)", cycles, ns);
	else
		scnprintf(buf, BENCH_FMT_LEN, "%llu ns/op", ns);
	return buf;
}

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
 * Concurrent tests: one kthread is bound to each online CPU.  All threads
 * run phase 1 at the same time and, once every thread has completed it, run
 * phase 2 at the same time.
 */
struct page_alloc_ctx;

/*
 * Per-CPU state.  Each thread writes its results here, so keep the threads
 * from sharing cachelines with each other.
 */
struct page_alloc_thread {
	struct page_alloc_ctx *ctx;
	struct task_struct *task;
	unsigned int cpu;
	struct page **pages;
	struct bench_stat alloc;
	struct bench_stat free;
} ____cacheline_aligned_in_smp;

/*
 * State shared by all threads.  The completions are written to as threads
 * start and finish a phase, so nothing here may be accessed while a thread is
 * being timed: the phases copy what they need before starting the clock.
 */
struct page_alloc_ctx {
	struct page_alloc_thread *threads;	/* indexed by CPU */
	void (*phase1)(struct page_alloc_thread *t);
	void (*phase2)(struct page_alloc_thread *t);
	unsigned int order;
	unsigned int free_cpu;	/* CPU doing the frees for remote free */
	struct completion ready;
	struct completion start1;
	struct completion done1;
	struct completion start2;
};

/*
 * Allocate TEST_COUNT pages and later free them all again.
 */
static void alloc_then_free_phase1(struct page_alloc_thread *t)
{
	unsigned int order = t->ctx->order;
	struct page **pages = t->pages;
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

static void alloc_then_free_phase2(struct page_alloc_thread *t)
{
	unsigned int order = t->ctx->order;
	struct page **pages = t->pages;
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
static void alloc_free_pair_phase1(struct page_alloc_thread *t)
{
	unsigned int order = t->ctx->order;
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
static void remote_free_phase1(struct page_alloc_thread *t)
{
	/* Perform no allocations on the freeing CPU */
	if (t->cpu == t->ctx->free_cpu)
		return;

	alloc_then_free_phase1(t);
}

static void remote_free_phase2(struct page_alloc_thread *t)
{
	struct page_alloc_ctx *ctx = t->ctx;
	struct page_alloc_thread *threads = ctx->threads;
	unsigned int order = ctx->order;
	unsigned int nr = 0;
	unsigned int cpu, i;

	/* All frees are completed on a single CPU */
	if (t->cpu != ctx->free_cpu)
		return;

	bench_start(&t->free);
	for_each_online_cpu(cpu) {
		struct page **pages = threads[cpu].pages;
		unsigned int ops = threads[cpu].alloc.ops;

		for (i = 0; i < ops; i++)
			__free_pages(pages[i], order);
		nr += ops;
	}
	bench_stop(&t->free, nr);
}

static int page_alloc_thread_fn(void *data)
{
	struct page_alloc_thread *t = data;
	struct page_alloc_ctx *ctx = t->ctx;

	complete(&ctx->ready);
	wait_for_completion(&ctx->start1);
	ctx->phase1(t);
	complete(&ctx->done1);
	wait_for_completion(&ctx->start2);
	if (ctx->phase2)
		ctx->phase2(t);

	set_current_state(TASK_INTERRUPTIBLE);
	while (!kthread_should_stop()) {
		schedule();
		set_current_state(TASK_INTERRUPTIBLE);
	}
	__set_current_state(TASK_RUNNING);
	return 0;
}

/*
 * Run @phase1 and then the optional @phase2 concurrently on all online CPUs
 * and sum up the results.
 *
 * Returns the number of CPUs that the test ran on, or -errno if the test
 * could not be run.
 */
static int page_alloc_run_concurrent(void (*phase1)(struct page_alloc_thread *t),
				     void (*phase2)(struct page_alloc_thread *t),
				     unsigned int order,
				     struct bench_stat *alloc,
				     struct bench_stat *free)
{
	struct page_alloc_ctx ctx = {
		.phase1 = phase1,
		.phase2 = phase2,
		.order = order,
	};
	struct page_alloc_thread *t;
	unsigned int nr_threads = 0;
	unsigned int cpu, i;
	int ret = 0;

	memset(alloc, 0, sizeof(*alloc));
	memset(free, 0, sizeof(*free));

	init_completion(&ctx.ready);
	init_completion(&ctx.start1);
	init_completion(&ctx.done1);
	init_completion(&ctx.start2);

	ctx.threads = kvcalloc(nr_cpu_ids, sizeof(*ctx.threads), GFP_KERNEL);
	if (!ctx.threads)
		return -ENOMEM;

	/* Keep the set of online CPUs stable while the test is running */
	cpus_read_lock();
	ctx.free_cpu = cpumask_first(cpu_online_mask);

	for_each_online_cpu(cpu) {
		t = &ctx.threads[cpu];
		t->ctx = &ctx;
		t->cpu = cpu;
		t->pages = kvcalloc_node(TEST_COUNT, sizeof(*t->pages),
					 GFP_KERNEL, cpu_to_node(cpu));
		if (!t->pages) {
			ret = -ENOMEM;
			goto out;
		}

		t->task = kthread_create_on_node(page_alloc_thread_fn, t,
						 cpu_to_node(cpu),
						 "pa_kunit/%u", cpu);
		if (IS_ERR(t->task)) {
			ret = PTR_ERR(t->task);
			t->task = NULL;
			goto out;
		}
		kthread_bind(t->task, cpu);
		nr_threads++;
	}

	for_each_online_cpu(cpu)
		wake_up_process(ctx.threads[cpu].task);

	/* Wait until all threads are running */
	for (i = 0; i < nr_threads; i++)
		wait_for_completion(&ctx.ready);
	complete_all(&ctx.start1);

	/* Wait until all threads have completed phase 1 */
	for (i = 0; i < nr_threads; i++)
		wait_for_completion(&ctx.done1);
	complete_all(&ctx.start2);

out:
	/* Threads exit once they have completed phase 2 */
	for_each_online_cpu(cpu) {
		t = &ctx.threads[cpu];
		if (t->task)
			kthread_stop(t->task);
		kvfree(t->pages);

		bench_add(alloc, &t->alloc);
		bench_add(free, &t->free);
	}
	cpus_read_unlock();
	kvfree(ctx.threads);

	return ret ? ret : nr_threads;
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
