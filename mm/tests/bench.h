/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Helpers shared by the KUnit synthetic performance benchmarks in mm/tests:
 * timing of operations and running a benchmark concurrently on all CPUs.
 *
 * (C) 2009 Linux Foundation, Christoph Lameter <christoph.lameter@sifive.com>
 * (C) 2026 Google LLC, David Rientjes <rientjes@google.com>
 */
#ifndef _MM_TESTS_BENCH_H
#define _MM_TESTS_BENCH_H

#include <linux/cache.h>
#include <linux/completion.h>
#include <linux/cpu.h>
#include <linux/cpumask.h>
#include <linux/err.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/timex.h>
#include <linux/topology.h>

#define BENCH_FMT_LEN 48

struct bench_stat {
	cycles_t start_cycles;
	u64 start_ns;
	u64 cycles;
	u64 ns;
	u64 ops;
};

static inline void bench_start(struct bench_stat *stat)
{
	stat->start_cycles = get_cycles();
	stat->start_ns = ktime_get_ns();
}

static inline void bench_stop(struct bench_stat *stat, u64 ops)
{
	u64 stop_ns = ktime_get_ns();
	cycles_t stop_cycles = get_cycles();

	stat->cycles = (cycles_t)(stop_cycles - stat->start_cycles);
	stat->ns = stop_ns - stat->start_ns;
	stat->ops = ops;
}

static inline void bench_add(struct bench_stat *sum,
			     const struct bench_stat *stat)
{
	sum->cycles += stat->cycles;
	sum->ns += stat->ns;
	sum->ops += stat->ops;
}

/* Format the average cost of an operation; not all arches have get_cycles() */
static inline const char *bench_fmt(char *buf, const struct bench_stat *stat)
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
 * Concurrent benchmarks: one kthread is bound to each online CPU.  All threads
 * run phase 1 at the same time and, once every thread has completed it, run
 * phase 2 at the same time.  Nothing is torn down until every thread has
 * completed phase 2, so a phase is never timed while another thread's state
 * is being freed and may access the state of the other threads.
 */
struct bench_ctx;

/*
 * Per-CPU state.  Each thread writes its results here, so keep the threads
 * from sharing cachelines with each other.
 */
struct bench_thread {
	struct bench_ctx *ctx;
	struct task_struct *task;
	unsigned int cpu;
	void **objs;		/* bench_ctx.nr_objs zeroed slots */
	struct bench_stat alloc;
	struct bench_stat free;
	unsigned long data;	/* for use by the benchmark */
} ____cacheline_aligned_in_smp;

/*
 * State shared by all threads.  The completions are written to as threads
 * start and finish a phase, so nothing here may be accessed while a thread is
 * being timed: the phases copy what they need before starting the clock.
 */
struct bench_ctx {
	struct bench_thread *threads;	/* indexed by CPU */
	void (*phase1)(struct bench_thread *t);
	void (*phase2)(struct bench_thread *t);
	unsigned long arg;		/* benchmark parameter, e.g. the size */
	unsigned int nr_objs;
	unsigned int single_cpu;	/* CPU with a special role, if any */
	struct completion ready;
	struct completion start1;
	struct completion done1;
	struct completion start2;
	struct completion done2;
};

static inline int bench_thread_fn(void *data)
{
	struct bench_thread *t = data;
	struct bench_ctx *ctx = t->ctx;

	complete(&ctx->ready);
	wait_for_completion(&ctx->start1);
	ctx->phase1(t);
	complete(&ctx->done1);
	wait_for_completion(&ctx->start2);
	if (ctx->phase2)
		ctx->phase2(t);
	complete(&ctx->done2);

	set_current_state(TASK_INTERRUPTIBLE);
	while (!kthread_should_stop()) {
		schedule();
		set_current_state(TASK_INTERRUPTIBLE);
	}
	__set_current_state(TASK_RUNNING);
	return 0;
}

/*
 * Run @phase1 and then the optional @phase2 concurrently on all online CPUs,
 * each with @nr_objs slots to store objects in, and sum up the results.
 *
 * Returns the number of CPUs that the benchmark ran on, or -errno if it could
 * not be run.
 */
static inline int bench_run_concurrent(const char *name,
				       void (*phase1)(struct bench_thread *t),
				       void (*phase2)(struct bench_thread *t),
				       unsigned long arg, unsigned int nr_objs,
				       struct bench_stat *alloc,
				       struct bench_stat *free)
{
	struct bench_ctx ctx = {
		.phase1 = phase1,
		.phase2 = phase2,
		.arg = arg,
		.nr_objs = nr_objs,
	};
	struct bench_thread *t;
	unsigned int nr_threads = 0;
	unsigned int cpu, i;
	int ret = 0;

	memset(alloc, 0, sizeof(*alloc));
	memset(free, 0, sizeof(*free));

	init_completion(&ctx.ready);
	init_completion(&ctx.start1);
	init_completion(&ctx.done1);
	init_completion(&ctx.start2);
	init_completion(&ctx.done2);

	ctx.threads = kvcalloc(nr_cpu_ids, sizeof(*ctx.threads), GFP_KERNEL);
	if (!ctx.threads)
		return -ENOMEM;

	/* Keep the set of online CPUs stable while the benchmark is running */
	cpus_read_lock();
	ctx.single_cpu = cpumask_first(cpu_online_mask);

	for_each_online_cpu(cpu) {
		t = &ctx.threads[cpu];
		t->ctx = &ctx;
		t->cpu = cpu;
		t->objs = kvcalloc_node(nr_objs, sizeof(*t->objs),
					GFP_KERNEL, cpu_to_node(cpu));
		if (!t->objs) {
			ret = -ENOMEM;
			goto out;
		}

		t->task = kthread_create_on_node(bench_thread_fn, t,
						 cpu_to_node(cpu),
						 "%s/%u", name, cpu);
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

	/* Wait until all threads have completed phase 2 */
	for (i = 0; i < nr_threads; i++)
		wait_for_completion(&ctx.done2);

out:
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

#endif /* _MM_TESTS_BENCH_H */
