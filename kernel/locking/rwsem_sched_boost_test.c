// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for rw_semaphore per-task hold tracking and scheduler
 * priority boosting.
 */

#include <kunit/test.h>
#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/rwsem.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <uapi/linux/sched/types.h>

static bool task_holds_rwsem(const struct task_struct *p,
			     const struct rw_semaphore *sem)
{
	int i;

	for (i = 0; i < CONFIG_RWSEM_SCHED_BOOST_SLOTS; i++) {
		if (READ_ONCE(p->held_rwsems[i]) == sem)
			return true;
	}
	return false;
}

static void test_basic_hold_and_release(struct kunit *test)
{
	DECLARE_RWSEM(sem);

	KUNIT_ASSERT_EQ(test, current->nr_held_rwsems, 0);
	KUNIT_ASSERT_EQ(test, atomic_read(&sem.max_waiter_prio), MAX_PRIO);

	down_read(&sem);
	KUNIT_EXPECT_EQ(test, current->nr_held_rwsems, 1);
	KUNIT_EXPECT_TRUE(test, task_holds_rwsem(current, &sem));
	up_read(&sem);

	KUNIT_EXPECT_EQ(test, current->nr_held_rwsems, 0);
	KUNIT_EXPECT_FALSE(test, task_holds_rwsem(current, &sem));

	KUNIT_ASSERT_EQ(test, down_read_trylock(&sem), 1);
	KUNIT_EXPECT_EQ(test, current->nr_held_rwsems, 1);
	up_read(&sem);
	KUNIT_EXPECT_EQ(test, current->nr_held_rwsems, 0);

	down_write(&sem);
	KUNIT_EXPECT_EQ(test, current->nr_held_rwsems, 1);
	KUNIT_EXPECT_TRUE(test, task_holds_rwsem(current, &sem));
	up_write(&sem);
	KUNIT_EXPECT_EQ(test, current->nr_held_rwsems, 0);

	KUNIT_ASSERT_EQ(test, down_write_trylock(&sem), 1);
	KUNIT_EXPECT_EQ(test, current->nr_held_rwsems, 1);
	up_write(&sem);
	KUNIT_EXPECT_EQ(test, current->nr_held_rwsems, 0);
}

static void test_interleaved_unlock(struct kunit *test)
{
	DECLARE_RWSEM(sem_a);
	DECLARE_RWSEM(sem_b);
	DECLARE_RWSEM(sem_c);

	down_read(&sem_a);
	down_read(&sem_b);
	down_read(&sem_c);
	KUNIT_EXPECT_EQ(test, current->nr_held_rwsems,
			min(3, CONFIG_RWSEM_SCHED_BOOST_SLOTS));

	/* Release out of acquisition order: B, A, C. */
	up_read(&sem_b);
	KUNIT_EXPECT_FALSE(test, task_holds_rwsem(current, &sem_b));
	up_read(&sem_a);
	KUNIT_EXPECT_FALSE(test, task_holds_rwsem(current, &sem_a));
	up_read(&sem_c);
	KUNIT_EXPECT_EQ(test, current->nr_held_rwsems, 0);
}

static void test_overflow_graceful(struct kunit *test)
{
	const int total = CONFIG_RWSEM_SCHED_BOOST_SLOTS + 3;
	struct rw_semaphore *sems;
	int i;

	sems = kunit_kcalloc(test, total, sizeof(*sems), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sems);

	for (i = 0; i < total; i++)
		init_rwsem(&sems[i]);

	for (i = 0; i < total; i++)
		down_read(&sems[i]);

	KUNIT_EXPECT_EQ(test, current->nr_held_rwsems,
			CONFIG_RWSEM_SCHED_BOOST_SLOTS);

	for (i = 0; i < total; i++)
		up_read(&sems[i]);

	KUNIT_EXPECT_EQ(test, current->nr_held_rwsems, 0);
	for (i = 0; i < total; i++)
		KUNIT_EXPECT_FALSE(test, task_holds_rwsem(current, &sems[i]));
}

static void test_downgrade_write(struct kunit *test)
{
	DECLARE_RWSEM(sem);

	down_write(&sem);
	KUNIT_EXPECT_EQ(test, current->nr_held_rwsems, 1);
	KUNIT_EXPECT_TRUE(test, task_holds_rwsem(current, &sem));

	downgrade_write(&sem);
	KUNIT_EXPECT_EQ(test, current->nr_held_rwsems, 1);
	KUNIT_EXPECT_TRUE(test, task_holds_rwsem(current, &sem));

	up_read(&sem);
	KUNIT_EXPECT_EQ(test, current->nr_held_rwsems, 0);
}

struct boost_ctx {
	struct rw_semaphore sem;
	struct completion reader_locked;
	struct completion reader_done;
	bool holder_is_writer;
	bool holder_is_idle;
	int waiter_nice;
	int observed_boost_prio;
	int observed_prio;
	int observed_nice;
	int post_unlock_boost_prio;
	int post_unlock_prio;
	u64 reader_work_ns;
};

static int wakeup_holder_fn(void *arg)
{
	struct boost_ctx *ctx = arg;

	if (ctx->holder_is_idle) {
		struct sched_param sp = { .sched_priority = 0 };

		sched_setscheduler_nocheck(current, SCHED_IDLE, &sp);
	} else {
		set_user_nice(current, 19);
	}
	if (ctx->holder_is_writer)
		down_write(&ctx->sem);
	else
		down_read(&ctx->sem);
	complete(&ctx->reader_locked);

	/* Sleep so the higher-priority contender queues on ctx->sem first. */
	msleep(25);

	ctx->observed_boost_prio = current->rwsem_boost_prio;
	ctx->observed_prio = current->prio;
	ctx->observed_nice = task_nice(current);

	if (ctx->holder_is_writer)
		up_write(&ctx->sem);
	else
		up_read(&ctx->sem);
	ctx->post_unlock_boost_prio = current->rwsem_boost_prio;
	ctx->post_unlock_prio = current->prio;
	complete(&ctx->reader_done);
	return 0;
}

static void run_wakeup_boost_case(struct kunit *test, bool holder_is_writer,
				  bool holder_is_idle, int waiter_nice)
{
	struct boost_ctx *ctx;
	struct task_struct *holder;
	int saved_nice = task_nice(current);
	int exp_prio = NICE_TO_PRIO(waiter_nice);
	int exp_post_prio = holder_is_idle ? DEFAULT_PRIO : NICE_TO_PRIO(19);

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->holder_is_writer = holder_is_writer;
	ctx->holder_is_idle = holder_is_idle;
	ctx->waiter_nice = waiter_nice;
	init_rwsem(&ctx->sem);
	init_completion(&ctx->reader_locked);
	init_completion(&ctx->reader_done);

	holder = kthread_run(wakeup_holder_fn, ctx,
			     holder_is_writer ? "rwsem_wr_hld" : "rwsem_rd_hld");
	KUNIT_ASSERT_FALSE(test, IS_ERR(holder));

	wait_for_completion(&ctx->reader_locked);
	set_user_nice(current, waiter_nice);
	if (holder_is_writer) {
		down_read(&ctx->sem);
		up_read(&ctx->sem);
	} else {
		down_write(&ctx->sem);
		up_write(&ctx->sem);
	}
	set_user_nice(current, saved_nice);

	wait_for_completion(&ctx->reader_done);

	KUNIT_EXPECT_EQ(test, ctx->observed_boost_prio, exp_prio);
	KUNIT_EXPECT_EQ(test, ctx->observed_prio, exp_prio);
	if (!holder_is_idle)
		KUNIT_EXPECT_EQ(test, ctx->observed_nice, 19);
	KUNIT_EXPECT_EQ(test, ctx->post_unlock_boost_prio, MAX_PRIO);
	KUNIT_EXPECT_EQ(test, ctx->post_unlock_prio, exp_post_prio);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->sem.max_waiter_prio), MAX_PRIO);
}

static void test_contention_wakeup_boost(struct kunit *test)
{
	run_wakeup_boost_case(test, false, false, -10);
}

static void test_writer_holder_wakeup_boost(struct kunit *test)
{
	run_wakeup_boost_case(test, true, false, -10);
}

static void test_sched_idle_holder_boost_cap(struct kunit *test)
{
	run_wakeup_boost_case(test, false, true, 10);
}

static int hog_fn(void *arg)
{
	set_user_nice(current, 0);
	while (!kthread_should_stop()) {
		cpu_relax();
		cond_resched();
	}
	return 0;
}

static int busy_reader_fn(void *arg)
{
	struct boost_ctx *ctx = arg;
	u64 start, end;
	int i;

	set_user_nice(current, 19);
	down_read(&ctx->sem);
	start = ktime_get_ns();
	complete(&ctx->reader_locked);

	/*
	 * Busy-loop for ~10ms of CPU work while competing against nice=0
	 * hogs; once the nice=-10 writer blocks on ctx->sem, tick/preempt
	 * hooks should boost this reader to prio 110.
	 */
	for (i = 0; i < 20; i++) {
		u64 t0 = ktime_get_ns();

		while (ktime_get_ns() - t0 < 500 * NSEC_PER_USEC)
			cpu_relax();
		cond_resched();
	}
	end = ktime_get_ns();

	ctx->observed_boost_prio = current->rwsem_boost_prio;
	ctx->observed_prio = current->prio;
	ctx->observed_nice = task_nice(current);
	ctx->reader_work_ns = end - start;

	up_read(&ctx->sem);
	ctx->post_unlock_boost_prio = current->rwsem_boost_prio;
	ctx->post_unlock_prio = current->prio;
	complete(&ctx->reader_done);
	return 0;
}

static u64 run_one_inversion_iter(struct kunit *test, struct boost_ctx *ctx)
{
	struct task_struct *reader;
	int saved_nice = task_nice(current);
	u64 wait_ns;

	reinit_completion(&ctx->reader_locked);
	reinit_completion(&ctx->reader_done);

	reader = kthread_run(busy_reader_fn, ctx, "rwsem_busy_rdr");
	KUNIT_ASSERT_FALSE(test, IS_ERR(reader));

	wait_for_completion(&ctx->reader_locked);
	set_user_nice(current, -10);
	wait_ns = ktime_get_ns();
	down_write(&ctx->sem);
	wait_ns = ktime_get_ns() - wait_ns;
	up_write(&ctx->sem);
	set_user_nice(current, saved_nice);

	wait_for_completion(&ctx->reader_done);
	return wait_ns;
}

static void start_hogs(struct kunit *test, struct task_struct **hogs, int count)
{
	int i;

	for (i = 0; i < count; i++) {
		hogs[i] = kthread_run(hog_fn, NULL, "rwsem_hog%d", i);
		KUNIT_ASSERT_FALSE(test, IS_ERR(hogs[i]));
	}
}

static void stop_hogs(struct task_struct **hogs, int count)
{
	int i;

	for (i = 0; i < count; i++)
		kthread_stop(hogs[i]);
}

static void test_preemption_inversion_latency(struct kunit *test)
{
	struct boost_ctx *ctx;
	struct task_struct *hogs[4];
	const int iters = 3;
	u64 ctrl_sum = 0, treat_sum = 0;
	u64 ctrl_max = 0, treat_max = 0;
	int i;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	init_rwsem(&ctx->sem);
	init_completion(&ctx->reader_locked);
	init_completion(&ctx->reader_done);

	start_hogs(test, hogs, ARRAY_SIZE(hogs));

	rwsem_sched_boost_set(false);
	for (i = 0; i < iters; i++) {
		u64 w = run_one_inversion_iter(test, ctx);

		ctrl_sum += w;
		ctrl_max = max(ctrl_max, w);
		KUNIT_EXPECT_EQ(test, ctx->observed_boost_prio, MAX_PRIO);
	}

	rwsem_sched_boost_set(true);
	for (i = 0; i < iters; i++) {
		u64 w = run_one_inversion_iter(test, ctx);

		treat_sum += w;
		treat_max = max(treat_max, w);
		KUNIT_EXPECT_EQ(test, ctx->observed_boost_prio,
				NICE_TO_PRIO(-10));
		KUNIT_EXPECT_EQ(test, ctx->observed_prio, NICE_TO_PRIO(-10));
		KUNIT_EXPECT_EQ(test, ctx->post_unlock_boost_prio, MAX_PRIO);
	}

	stop_hogs(hogs, ARRAY_SIZE(hogs));

	kunit_info(test,
		   "A/B (n=%d, 4 hogs): Control mean=%llu ms max=%llu ms | Treatment mean=%llu ms max=%llu ms\n",
		   iters,
		   (ctrl_sum / iters) / NSEC_PER_MSEC,
		   ctrl_max / NSEC_PER_MSEC,
		   (treat_sum / iters) / NSEC_PER_MSEC,
		   treat_max / NSEC_PER_MSEC);

	KUNIT_EXPECT_LT(test, treat_sum, ctrl_sum);
}

static void test_no_false_promotion_uncontended(struct kunit *test)
{
	struct boost_ctx *ctx;
	struct task_struct *hogs[2];
	struct task_struct *reader;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	init_rwsem(&ctx->sem);
	init_completion(&ctx->reader_locked);
	init_completion(&ctx->reader_done);

	start_hogs(test, hogs, ARRAY_SIZE(hogs));

	rwsem_sched_boost_set(true);
	reader = kthread_run(busy_reader_fn, ctx, "rwsem_fp_rdr");
	KUNIT_ASSERT_FALSE(test, IS_ERR(reader));

	wait_for_completion(&ctx->reader_locked);
	/* No waiter blocks on ctx->sem. */
	wait_for_completion(&ctx->reader_done);

	stop_hogs(hogs, ARRAY_SIZE(hogs));

	KUNIT_EXPECT_EQ(test, ctx->observed_boost_prio, MAX_PRIO);
	KUNIT_EXPECT_EQ(test, ctx->observed_prio, NICE_TO_PRIO(19));
	KUNIT_EXPECT_EQ(test, ctx->observed_nice, 19);
}

static noinline u64 bench_read_fastpath(struct rw_semaphore *sem, int iters)
{
	u64 start = ktime_get_ns();
	int i;

	for (i = 0; i < iters; i++) {
		down_read(sem);
		barrier();
		up_read(sem);
	}
	return ktime_get_ns() - start;
}

static noinline u64 bench_write_fastpath(struct rw_semaphore *sem, int iters)
{
	u64 start = ktime_get_ns();
	int i;

	for (i = 0; i < iters; i++) {
		down_write(sem);
		barrier();
		up_write(sem);
	}
	return ktime_get_ns() - start;
}

static void test_fastpath_overhead(struct kunit *test)
{
	DECLARE_RWSEM(outer1);
	DECLARE_RWSEM(outer2);
	DECLARE_RWSEM(sem);
	const int rounds = 5;
	const int per_round = 200000;
	const u64 total_ops = (u64)rounds * per_round;
	u64 r_off = 0, r_on = 0;
	u64 w_off = 0, w_on = 0;
	u64 n_off = 0, n_on = 0;
	int i;

	/* Warmup instruction and branch caches. */
	bench_read_fastpath(&sem, 10000);
	bench_write_fastpath(&sem, 10000);

	for (i = 0; i < rounds; i++) {
		rwsem_sched_boost_set(false);
		r_off += bench_read_fastpath(&sem, per_round);
		w_off += bench_write_fastpath(&sem, per_round);

		rwsem_sched_boost_set(true);
		r_on += bench_read_fastpath(&sem, per_round);
		w_on += bench_write_fastpath(&sem, per_round);
	}

	/* Measure nested read fastpath with 2 outer slots already occupied. */
	for (i = 0; i < rounds; i++) {
		rwsem_sched_boost_set(false);
		down_read(&outer1);
		down_read(&outer2);
		n_off += bench_read_fastpath(&sem, per_round);
		up_read(&outer2);
		up_read(&outer1);

		rwsem_sched_boost_set(true);
		down_read(&outer1);
		down_read(&outer2);
		n_on += bench_read_fastpath(&sem, per_round);
		up_read(&outer2);
		up_read(&outer1);
	}

	kunit_info(test,
		   "Fastpath (%llu ops): read off=%llu.%02llu on=%llu.%02llu ns/op | write off=%llu.%02llu on=%llu.%02llu ns/op | nested2 read off=%llu.%02llu on=%llu.%02llu ns/op\n",
		   total_ops,
		   (r_off / total_ops), (r_off * 100 / total_ops) % 100,
		   (r_on / total_ops), (r_on * 100 / total_ops) % 100,
		   (w_off / total_ops), (w_off * 100 / total_ops) % 100,
		   (w_on / total_ops), (w_on * 100 / total_ops) % 100,
		   (n_off / total_ops), (n_off * 100 / total_ops) % 100,
		   (n_on / total_ops), (n_on * 100 / total_ops) % 100);
}

static struct kunit_case rwsem_sched_boost_test_cases[] = {
	KUNIT_CASE(test_basic_hold_and_release),
	KUNIT_CASE(test_interleaved_unlock),
	KUNIT_CASE(test_overflow_graceful),
	KUNIT_CASE(test_downgrade_write),
	KUNIT_CASE(test_contention_wakeup_boost),
	KUNIT_CASE(test_writer_holder_wakeup_boost),
	KUNIT_CASE(test_sched_idle_holder_boost_cap),
	KUNIT_CASE(test_preemption_inversion_latency),
	KUNIT_CASE(test_no_false_promotion_uncontended),
	KUNIT_CASE(test_fastpath_overhead),
	{}
};

static struct kunit_suite rwsem_sched_boost_test_suite = {
	.name = "rwsem_sched_boost",
	.test_cases = rwsem_sched_boost_test_cases,
};

kunit_test_suite(rwsem_sched_boost_test_suite);

MODULE_LICENSE("GPL");
