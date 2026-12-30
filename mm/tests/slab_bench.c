// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * KUnit synthetic performance benchmark for the slab allocator.
 *
 * (C) 2009 Linux Foundation, Christoph Lameter <christoph.lameter@sifive.com>
 * (C) 2026 Google LLC, David Rientjes <rientjes@google.com>
 */
#include <kunit/test.h>
#include <linux/cpumask.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/slab.h>

#include "bench.h"

#define TEST_COUNT 10000

/* Object sizes used by the single threaded tests */
#define TEST_MIN_SIZE 8
#define TEST_MAX_SIZE (PAGE_SIZE << 2)

/* Largest object size used by the concurrent tests, which run on every CPU */
#define CONCURRENT_MAX_SIZE PAGE_SIZE

/*
 * This is a benchmark, not a stress test: fail the allocation rather than
 * retry hard or invoke the oom killer if the system is short on memory.
 */
#define TEST_GFP (GFP_KERNEL | __GFP_NOWARN | __GFP_NORETRY)

static void slab_test_kvfree(void *arg)
{
	kvfree(arg);
}

/*
 * Test 1: Allocate TEST_COUNT objects of each size, then free them all.
 */
static void slab_test_kmalloc_then_kfree(struct kunit *test)
{
	char alloc_buf[BENCH_FMT_LEN], free_buf[BENCH_FMT_LEN];
	struct bench_stat alloc, free;
	unsigned int nr, i;
	size_t size;
	void **objs;

	/* The array is too large to require physically contiguous memory */
	objs = kvcalloc(TEST_COUNT, sizeof(*objs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, objs);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, slab_test_kvfree, objs), 0);

	for (size = TEST_MIN_SIZE; size <= TEST_MAX_SIZE; size <<= 1) {
		bench_start(&alloc);
		for (nr = 0; nr < TEST_COUNT; nr++) {
			void *p = kmalloc(size, TEST_GFP);

			if (!p)
				break;
			objs[nr] = p;
		}
		bench_stop(&alloc, nr);

		bench_start(&free);
		for (i = 0; i < nr; i++)
			kfree(objs[i]);
		bench_stop(&free, nr);

		if (!nr) {
			kunit_info(test, "size %zu: unable to allocate objects\n", size);
			continue;
		}

		kunit_info(test, "size %zu: %u ops: kmalloc -> %s, kfree -> %s\n",
			   size, nr, bench_fmt(alloc_buf, &alloc),
			   bench_fmt(free_buf, &free));
	}
}

/*
 * Test 2: Allocate an object of each size and immediately free it, TEST_COUNT
 * times.
 */
static void slab_test_kmalloc_kfree_pair(struct kunit *test)
{
	char buf[BENCH_FMT_LEN];
	struct bench_stat pair;
	unsigned int nr;
	size_t size;

	for (size = TEST_MIN_SIZE; size <= TEST_MAX_SIZE; size <<= 1) {
		bench_start(&pair);
		for (nr = 0; nr < TEST_COUNT; nr++) {
			void *p = kmalloc(size, TEST_GFP);

			if (!p)
				break;
			kfree(p);
		}
		bench_stop(&pair, nr);

		if (!nr) {
			kunit_info(test, "size %zu: unable to allocate objects\n", size);
			continue;
		}

		kunit_info(test, "size %zu: %u ops: kmalloc/kfree pair -> %s\n",
			   size, nr, bench_fmt(buf, &pair));
	}
}

/*
 * Concurrent tests, see bench_run_concurrent().  bench_ctx.arg is the object
 * size and bench_thread.objs holds the allocated objects.
 */

/*
 * Allocate TEST_COUNT objects and later free them all again.
 */
static void kmalloc_then_kfree_phase1(struct bench_thread *t)
{
	size_t size = t->ctx->arg;
	void **objs = t->objs;
	unsigned int nr;

	bench_start(&t->alloc);
	for (nr = 0; nr < TEST_COUNT; nr++) {
		void *p = kmalloc(size, TEST_GFP);

		if (!p)
			break;
		objs[nr] = p;
	}
	bench_stop(&t->alloc, nr);
}

static void kmalloc_then_kfree_phase2(struct bench_thread *t)
{
	void **objs = t->objs;
	unsigned int nr = t->alloc.ops;
	unsigned int i;

	bench_start(&t->free);
	for (i = 0; i < nr; i++)
		kfree(objs[i]);
	bench_stop(&t->free, nr);
}

/*
 * Allocate an object and immediately free it, TEST_COUNT times.
 */
static void kmalloc_kfree_pair_phase1(struct bench_thread *t)
{
	size_t size = t->ctx->arg;
	unsigned int nr;

	bench_start(&t->alloc);
	for (nr = 0; nr < TEST_COUNT; nr++) {
		void *p = kmalloc(size, TEST_GFP);

		if (!p)
			break;
		kfree(p);
	}
	bench_stop(&t->alloc, nr);
}

/*
 * Allocate TEST_COUNT objects on every CPU except one, and then free all of
 * the objects from that one CPU.
 */
static void remote_free_phase1(struct bench_thread *t)
{
	/* Perform no allocations on the freeing CPU */
	if (t->cpu == t->ctx->single_cpu)
		return;

	kmalloc_then_kfree_phase1(t);
}

static void remote_free_phase2(struct bench_thread *t)
{
	struct bench_ctx *ctx = t->ctx;
	struct bench_thread *threads = ctx->threads;
	unsigned int nr = 0;
	unsigned int cpu, i;

	/* All frees are completed on a single CPU */
	if (t->cpu != ctx->single_cpu)
		return;

	bench_start(&t->free);
	for_each_online_cpu(cpu) {
		void **objs = threads[cpu].objs;
		unsigned int ops = threads[cpu].alloc.ops;

		for (i = 0; i < ops; i++)
			kfree(objs[i]);
		nr += ops;
	}
	bench_stop(&t->free, nr);
}

/*
 * Allocate TEST_COUNT objects for each of the other CPUs on a single CPU (the
 * producer) while all of the other CPUs (the consumers) free the objects as
 * soon as they are handed over.
 *
 * The producer sets its bench_thread.data once it will not hand over any more
 * objects.
 */
static void alloc_n_free_produce(struct bench_thread *t)
{
	struct bench_thread *threads = t->ctx->threads;
	size_t size = t->ctx->arg;
	unsigned int nr = 0;
	unsigned int cpu, i;

	bench_start(&t->alloc);
	for (i = 0; i < TEST_COUNT; i++) {
		for_each_online_cpu(cpu) {
			void *p;

			if (cpu == t->cpu)
				continue;

			p = kmalloc(size, TEST_GFP);
			if (!p)
				goto out;

			/* Pairs with smp_load_acquire() in the consumer */
			smp_store_release(&threads[cpu].objs[i], p);
			nr++;
		}
	}
out:
	bench_stop(&t->alloc, nr);
	/* No more objects will be handed over, e.g. if an allocation failed */
	smp_store_release(&t->data, 1);
}

static void alloc_n_free_consume(struct bench_thread *t)
{
	struct bench_ctx *ctx = t->ctx;
	unsigned long *producer_done = &ctx->threads[ctx->single_cpu].data;
	void **objs = t->objs;
	unsigned int nr;
	void *p;

	bench_start(&t->free);
	for (nr = 0; nr < TEST_COUNT; nr++) {
		for (;;) {
			/*
			 * Check whether the producer is done before looking
			 * for the object so that no object is missed.
			 */
			unsigned long done = smp_load_acquire(producer_done);

			/* Pairs with smp_store_release() in the producer */
			p = smp_load_acquire(&objs[nr]);
			if (p)
				break;
			if (done)
				goto out;
			cpu_relax();
			/*
			 * The producer may sleep in the allocator: do not
			 * hog this CPU on kernels without preemption.
			 */
			cond_resched();
		}

		kfree(p);
	}
out:
	bench_stop(&t->free, nr);
}

static void alloc_n_free_phase1(struct bench_thread *t)
{
	if (t->cpu == t->ctx->single_cpu)
		alloc_n_free_produce(t);
	else
		alloc_n_free_consume(t);
}

static int slab_run_concurrent(void (*phase1)(struct bench_thread *t),
			       void (*phase2)(struct bench_thread *t),
			       size_t size,
			       struct bench_stat *alloc,
			       struct bench_stat *free)
{
	return bench_run_concurrent("slab_bench", phase1, phase2, size,
				    TEST_COUNT, alloc, free);
}

/*
 * Test 3: Concurrently allocate TEST_COUNT objects on all CPUs, then
 * concurrently free them.
 */
static void slab_test_concurrent_kmalloc_then_kfree(struct kunit *test)
{
	char alloc_buf[BENCH_FMT_LEN], free_buf[BENCH_FMT_LEN];
	struct bench_stat alloc, free;
	size_t size;
	int cpus;

	for (size = TEST_MIN_SIZE; size <= CONCURRENT_MAX_SIZE; size <<= 1) {
		cpus = slab_run_concurrent(kmalloc_then_kfree_phase1,
					   kmalloc_then_kfree_phase2,
					   size, &alloc, &free);
		KUNIT_ASSERT_GT(test, cpus, 0);

		if (!alloc.ops) {
			kunit_info(test, "size %zu: unable to allocate objects\n", size);
			continue;
		}

		kunit_info(test, "size %zu: %d cpus, %llu ops: kmalloc -> %s, kfree -> %s\n",
			   size, cpus, alloc.ops, bench_fmt(alloc_buf, &alloc),
			   bench_fmt(free_buf, &free));
	}
}

/*
 * Test 4: Concurrently allocate and immediately free objects on all CPUs.
 */
static void slab_test_concurrent_kmalloc_kfree_pair(struct kunit *test)
{
	struct bench_stat pair, unused;
	char buf[BENCH_FMT_LEN];
	size_t size;
	int cpus;

	for (size = TEST_MIN_SIZE; size <= CONCURRENT_MAX_SIZE; size <<= 1) {
		cpus = slab_run_concurrent(kmalloc_kfree_pair_phase1, NULL,
					   size, &pair, &unused);
		KUNIT_ASSERT_GT(test, cpus, 0);

		if (!pair.ops) {
			kunit_info(test, "size %zu: unable to allocate objects\n", size);
			continue;
		}

		kunit_info(test, "size %zu: %d cpus, %llu ops: kmalloc/kfree pair -> %s\n",
			   size, cpus, pair.ops, bench_fmt(buf, &pair));
	}
}

/*
 * Test 5: Concurrently allocate TEST_COUNT objects on all CPUs but one, then
 * free all of the objects from that one CPU.
 */
static void slab_test_remote_free(struct kunit *test)
{
	char alloc_buf[BENCH_FMT_LEN], free_buf[BENCH_FMT_LEN];
	struct bench_stat alloc, free;
	size_t size;
	int cpus;

	if (num_online_cpus() < 2)
		kunit_skip(test, "remote free requires at least 2 online CPUs");

	for (size = TEST_MIN_SIZE; size <= CONCURRENT_MAX_SIZE; size <<= 1) {
		cpus = slab_run_concurrent(remote_free_phase1,
					   remote_free_phase2,
					   size, &alloc, &free);
		KUNIT_ASSERT_GT(test, cpus, 0);

		/* CPUs may have gone offline since the check above */
		if (cpus < 2)
			kunit_skip(test, "remote free requires at least 2 online CPUs");

		if (!alloc.ops) {
			kunit_info(test, "size %zu: unable to allocate objects\n", size);
			continue;
		}

		kunit_info(test, "size %zu: %d cpus, %llu ops: kmalloc -> %s, remote kfree -> %s\n",
			   size, cpus, alloc.ops, bench_fmt(alloc_buf, &alloc),
			   bench_fmt(free_buf, &free));
	}
}

/*
 * Test 6: Allocate objects on one CPU while all other CPUs concurrently free
 * them.  The cost of a free includes the time that a consumer spent waiting
 * for the producer to hand over the object.
 */
static void slab_test_alloc_n_free(struct kunit *test)
{
	char alloc_buf[BENCH_FMT_LEN], free_buf[BENCH_FMT_LEN];
	struct bench_stat alloc, free;
	size_t size;
	int cpus;

	if (num_online_cpus() < 2)
		kunit_skip(test, "1 alloc N free requires at least 2 online CPUs");

	for (size = TEST_MIN_SIZE; size <= CONCURRENT_MAX_SIZE; size <<= 1) {
		cpus = slab_run_concurrent(alloc_n_free_phase1, NULL,
					   size, &alloc, &free);
		KUNIT_ASSERT_GT(test, cpus, 0);

		/* CPUs may have gone offline since the check above */
		if (cpus < 2)
			kunit_skip(test, "1 alloc N free requires at least 2 online CPUs");

		if (!alloc.ops) {
			kunit_info(test, "size %zu: unable to allocate objects\n", size);
			continue;
		}

		kunit_info(test, "size %zu: %d cpus, %llu ops: kmalloc -> %s, remote wait+kfree -> %s\n",
			   size, cpus, alloc.ops, bench_fmt(alloc_buf, &alloc),
			   bench_fmt(free_buf, &free));
	}
}

static struct kunit_case slab_test_cases[] = {
	KUNIT_CASE_SLOW(slab_test_kmalloc_then_kfree),
	KUNIT_CASE_SLOW(slab_test_kmalloc_kfree_pair),
	KUNIT_CASE_SLOW(slab_test_concurrent_kmalloc_then_kfree),
	KUNIT_CASE_SLOW(slab_test_concurrent_kmalloc_kfree_pair),
	KUNIT_CASE_SLOW(slab_test_remote_free),
	KUNIT_CASE_SLOW(slab_test_alloc_n_free),
	{}
};

static struct kunit_suite slab_test_suite = {
	.name = "slab",
	.test_cases = slab_test_cases,
};
kunit_test_suite(slab_test_suite);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Christoph Lameter <christoph.lameter@sifive.com>");
MODULE_AUTHOR("David Rientjes <rientjes@google.com>");
MODULE_DESCRIPTION("KUnit benchmark test for the slab allocator");
