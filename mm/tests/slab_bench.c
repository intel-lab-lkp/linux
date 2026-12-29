// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * KUnit synthetic performance benchmark for the slab allocator.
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

#define TEST_COUNT 10000

/* Object sizes used by the single threaded tests */
#define TEST_MIN_SIZE 8
#define TEST_MAX_SIZE (PAGE_SIZE << 2)

/* Largest object size used by the concurrent tests, which run on every CPU */
#define CONCURRENT_MAX_SIZE PAGE_SIZE

/*
 * This is a benchmark, not a stress test: fail the allocation rather than
 * retry hard or invoke the OOM killer if the system is short on memory.
 */
#define TEST_GFP (GFP_KERNEL | __GFP_NOWARN | __GFP_NORETRY)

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
 * Test 1: Allocate TEST_COUNT objects of each size, then free them all.
 */
static void slab_test_kmalloc_then_kfree(struct kunit *test)
{
	char alloc_buf[BENCH_FMT_LEN], free_buf[BENCH_FMT_LEN];
	struct bench_stat alloc, free;
	unsigned int nr, i;
	size_t size;
	void **objs;

	objs = kunit_kcalloc(test, TEST_COUNT, sizeof(*objs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, objs);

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
 * Concurrent tests: one kthread is bound to each online CPU.  All threads
 * run phase 1 at the same time and, once every thread has completed it, run
 * phase 2 at the same time.
 */
struct slab_ctx;

/*
 * Per-CPU state.  Each thread writes its results here, so keep the threads
 * from sharing cachelines with each other.
 */
struct slab_thread {
	struct slab_ctx *ctx;
	struct task_struct *task;
	unsigned int cpu;
	void **objs;
	struct bench_stat alloc;
	struct bench_stat free;
	bool producer_done;	/* 1 alloc N free only: set by the producer */
} ____cacheline_aligned_in_smp;

/*
 * State shared by all threads.  The completions are written to as threads
 * start and finish a phase, so nothing here may be accessed while a thread is
 * being timed: the phases copy what they need before starting the clock.
 */
struct slab_ctx {
	struct slab_thread *threads;	/* indexed by CPU */
	void (*phase1)(struct slab_thread *t);
	void (*phase2)(struct slab_thread *t);
	size_t size;
	unsigned int single_cpu;	/* CPU with a special role, if any */
	struct completion ready;
	struct completion start1;
	struct completion done1;
	struct completion start2;
};

/*
 * Allocate TEST_COUNT objects and later free them all again.
 */
static void kmalloc_then_kfree_phase1(struct slab_thread *t)
{
	size_t size = t->ctx->size;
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

static void kmalloc_then_kfree_phase2(struct slab_thread *t)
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
static void kmalloc_kfree_pair_phase1(struct slab_thread *t)
{
	size_t size = t->ctx->size;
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
static void remote_free_phase1(struct slab_thread *t)
{
	/* Perform no allocations on the freeing CPU */
	if (t->cpu == t->ctx->single_cpu)
		return;

	kmalloc_then_kfree_phase1(t);
}

static void remote_free_phase2(struct slab_thread *t)
{
	struct slab_ctx *ctx = t->ctx;
	struct slab_thread *threads = ctx->threads;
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
 */
static void alloc_n_free_produce(struct slab_thread *t)
{
	struct slab_thread *threads = t->ctx->threads;
	size_t size = t->ctx->size;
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
	smp_store_release(&t->producer_done, true);
}

static void alloc_n_free_consume(struct slab_thread *t)
{
	struct slab_ctx *ctx = t->ctx;
	bool *producer_done = &ctx->threads[ctx->single_cpu].producer_done;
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
			bool done = smp_load_acquire(producer_done);

			/* Pairs with smp_store_release() in the producer */
			p = smp_load_acquire(&objs[nr]);
			if (p)
				break;
			if (done)
				goto out;
			cpu_relax();
		}

		kfree(p);
	}
out:
	bench_stop(&t->free, nr);
}

static void alloc_n_free_phase1(struct slab_thread *t)
{
	if (t->cpu == t->ctx->single_cpu)
		alloc_n_free_produce(t);
	else
		alloc_n_free_consume(t);
}

static int slab_thread_fn(void *data)
{
	struct slab_thread *t = data;
	struct slab_ctx *ctx = t->ctx;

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
static int slab_run_concurrent(void (*phase1)(struct slab_thread *t),
			       void (*phase2)(struct slab_thread *t),
			       size_t size,
			       struct bench_stat *alloc,
			       struct bench_stat *free)
{
	struct slab_ctx ctx = {
		.phase1 = phase1,
		.phase2 = phase2,
		.size = size,
	};
	struct slab_thread *t;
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
	ctx.single_cpu = cpumask_first(cpu_online_mask);

	for_each_online_cpu(cpu) {
		t = &ctx.threads[cpu];
		t->ctx = &ctx;
		t->cpu = cpu;
		t->objs = kvcalloc_node(TEST_COUNT, sizeof(*t->objs),
					GFP_KERNEL, cpu_to_node(cpu));
		if (!t->objs) {
			ret = -ENOMEM;
			goto out;
		}

		t->task = kthread_create_on_node(slab_thread_fn, t,
						 cpu_to_node(cpu),
						 "slab_bench/%u", cpu);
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
		kvfree(t->objs);

		bench_add(alloc, &t->alloc);
		bench_add(free, &t->free);
	}
	cpus_read_unlock();
	kvfree(ctx.threads);

	return ret ? ret : nr_threads;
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
