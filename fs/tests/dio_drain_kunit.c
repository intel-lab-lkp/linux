// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/iomap.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/uio.h>

struct dio_drain_race;

struct dio_drain_test {
	struct inode inode;
	struct super_block sb;
	struct inode_dio_drain *drain;
	struct dio_drain_race *race;
};

static void dio_drain_test_complete(struct inode *inode)
{
	struct dio_drain_test *ctx = inode->i_private;

	inode_dio_drain_complete(inode, ctx->drain);
}

static const struct inode_operations dio_drain_test_iops = {
	.dio_drain_complete = dio_drain_test_complete,
};

static int dio_drain_test_init(struct kunit *test)
{
	struct dio_drain_test *ctx;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	inode_init_once(&ctx->inode);
	init_rwsem(&ctx->inode.i_rwsem);
	ctx->inode.i_mapping = &ctx->inode.i_data;
	ctx->inode.i_data.host = &ctx->inode;
	ctx->inode.i_sb = &ctx->sb;
	ctx->inode.i_op = &dio_drain_test_iops;
	ctx->inode.i_private = ctx;
	ctx->sb.s_blocksize = 4096;
	test->priv = ctx;
	return 0;
}

static void dio_drain_test_exit(struct kunit *test)
{
	struct dio_drain_test *ctx = test->priv;

	if (!IS_ERR(ctx->drain))
		kfree(ctx->drain);
}

static void dio_drain_cohort_test(struct kunit *test)
{
	struct dio_drain_test *ctx = test->priv;
	bool old, newer, resumed;
	int error;

	/* Count a request admitted before the first drain allocation. */
	KUNIT_ASSERT_TRUE(test, inode_dio_try_begin(&ctx->inode, &ctx->drain,
			4096, 4096, &old));
	ctx->drain = inode_dio_drain_get(&ctx->drain);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx->drain);
	mutex_lock(&ctx->drain->lock);
	inode_lock_shared(&ctx->inode);
	error = inode_dio_drain_start(&ctx->inode, ctx->drain, 4096, 8191);
	KUNIT_EXPECT_EQ(test, error, 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->drain->pending), 1);
	KUNIT_EXPECT_FALSE(test, inode_dio_try_begin(&ctx->inode, &ctx->drain,
			4096, 4096, &resumed));
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->inode.i_dio_count) &
			INODE_DIO_COUNT_MASK, 1);
	KUNIT_EXPECT_TRUE(test, inode_dio_try_begin(&ctx->inode, &ctx->drain,
			8192, 4096, &newer));
	KUNIT_EXPECT_NE(test, newer, old);
	inode_dio_end_generation(&ctx->inode, old);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->drain->pending), 0);
	/* The newer request must not extend this wait. */
	inode_dio_drain_wait(&ctx->inode, ctx->drain);
	inode_dio_drain_finish(&ctx->inode, ctx->drain);
	KUNIT_EXPECT_TRUE(test, inode_dio_try_begin(&ctx->inode, &ctx->drain,
			4096, 4096, &resumed));
	inode_dio_end_generation(&ctx->inode, resumed);

	/* Start a second drain covering the in-flight request from the previous cohort. */
	error = inode_dio_drain_start(&ctx->inode, ctx->drain, 8192, 12287);
	KUNIT_EXPECT_EQ(test, error, 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->drain->pending), 1);
	inode_dio_end_generation(&ctx->inode, newer);
	inode_dio_drain_wait(&ctx->inode, ctx->drain);
	inode_dio_drain_finish(&ctx->inode, ctx->drain);
	KUNIT_EXPECT_FALSE(test, ctx->drain->range[0].active);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->inode.i_dio_count) &
			INODE_DIO_COUNT_MASK, 0);
	inode_unlock_shared(&ctx->inode);
	mutex_unlock(&ctx->drain->lock);
}

static void dio_drain_iomap_ownership_test(struct kunit *test)
{
	struct dio_drain_test *ctx = test->priv;
	struct file file = {
		.f_inode = &ctx->inode,
		.f_mapping = ctx->inode.i_mapping,
	};
	struct kiocb iocb = { .ki_filp = &file };
	struct kvec vec = { .iov_len = 8192 };
	struct iov_iter iter;
	unsigned int flags = IOMAP_DIO_ACCOUNTED;
	bool generation;
	ssize_t ret;

	KUNIT_ASSERT_TRUE(test, inode_dio_try_begin(&ctx->inode, &ctx->drain,
			0, vec.iov_len, &generation));
	iov_iter_kvec(&iter, ITER_DEST, &vec, 1, vec.iov_len);
	ret = iomap_dio_read_simple(&iocb, &iter, NULL, flags);
	KUNIT_EXPECT_EQ(test, ret, -ENOTBLK);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->inode.i_dio_count), 0);

	/* Generic fallback re-admits; its EOF early return consumes the token. */
	KUNIT_ASSERT_TRUE(test, inode_dio_try_begin(&ctx->inode, &ctx->drain,
			0, vec.iov_len, &generation));
	ret = iomap_dio_rw(&iocb, &iter, NULL, NULL, flags, NULL, 0);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->inode.i_dio_count), 0);

	/* Exercise an early failure carrying a nonzero old-generation token. */
	ctx->drain = inode_dio_drain_get(&ctx->drain);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx->drain);
	mutex_lock(&ctx->drain->lock);
	inode_lock_shared(&ctx->inode);
	KUNIT_EXPECT_EQ(test, inode_dio_drain_start(&ctx->inode, ctx->drain,
			4096, 8191), 0);
	inode_dio_drain_wait(&ctx->inode, ctx->drain);
	inode_dio_drain_finish(&ctx->inode, ctx->drain);
	KUNIT_EXPECT_TRUE(test, inode_dio_try_begin(&ctx->inode, &ctx->drain,
			4096, vec.iov_len, &generation));
	KUNIT_EXPECT_TRUE(test, generation);
	flags |= IOMAP_DIO_GENERATION;
	KUNIT_EXPECT_EQ(test, inode_dio_drain_start(&ctx->inode, ctx->drain,
			4096, 8191), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->drain->pending), 1);
	iov_iter_kvec(&iter, ITER_DEST, &vec, 1, vec.iov_len);
	ret = iomap_dio_read_simple(&iocb, &iter, NULL, flags);
	KUNIT_EXPECT_EQ(test, ret, -ENOTBLK);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->drain->pending), 0);
	inode_dio_drain_wait(&ctx->inode, ctx->drain);
	inode_dio_drain_finish(&ctx->inode, ctx->drain);
	inode_unlock_shared(&ctx->inode);
	mutex_unlock(&ctx->drain->lock);

	/* An empty request must also release a pre-acquired registration. */
	iov_iter_kvec(&iter, ITER_DEST, &vec, 1, 0);
	KUNIT_ASSERT_TRUE(test, inode_dio_try_begin(&ctx->inode, &ctx->drain,
			0, 0, &generation));
	flags = IOMAP_DIO_ACCOUNTED |
		(generation ? IOMAP_DIO_GENERATION : 0);
	ret = iomap_dio_rw(&iocb, &iter, NULL, NULL, flags, NULL, 0);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->inode.i_dio_count), 0);
}

struct dio_drain_race {
	struct dio_drain_test *ctx;
	struct kunit *test;
	struct completion checked;
	struct completion reader_done;
	struct completion started;
	struct completion finish;
	bool release;
	bool admitted;
	bool registered;
	bool generation;
	bool timed_out;
	int error;
};

static bool dio_drain_delayed_registration(struct inode *inode)
{
	struct dio_drain_test *ctx = inode->i_private;
	struct dio_drain_race *race = ctx->race;
	unsigned long deadline = jiffies + 5 * HZ;
	bool generation;

	/* Pause the real helper after registration, before its first pointer load. */
	generation = atomic_fetch_inc(&inode->i_dio_count) &
		INODE_DIO_GENERATION;

	race->registered = true;
	complete(&race->checked);
	while (!READ_ONCE(race->release) && time_before(jiffies, deadline))
		cpu_relax();
	race->timed_out = !READ_ONCE(race->release);
	return generation;
}

static int dio_drain_delayed_admission(void *data)
{
	struct dio_drain_race *race = data;
	struct dio_drain_test *ctx = race->ctx;

	/* Static stubs are scoped to the test associated with the current task. */
	current->kunit_test = race->test;
	race->admitted = inode_dio_try_begin(&ctx->inode, &ctx->drain,
			4096, 4096, &race->generation);
	current->kunit_test = NULL;
	complete(&race->reader_done);
	return 0;
}

static int dio_drain_race_publisher(void *data)
{
	struct dio_drain_race *race = data;
	struct dio_drain_test *ctx = race->ctx;

	mutex_lock(&ctx->drain->lock);
	inode_lock_shared(&ctx->inode);
	race->error = inode_dio_drain_start(&ctx->inode, ctx->drain, 4096, 8191);
	complete(&race->started);
	wait_for_completion(&race->finish);
	if (!race->error) {
		inode_dio_drain_wait(&ctx->inode, ctx->drain);
		inode_dio_drain_finish(&ctx->inode, ctx->drain);
	}
	inode_unlock_shared(&ctx->inode);
	mutex_unlock(&ctx->drain->lock);
	return 0;
}

static void dio_drain_delayed_admission_test(struct kunit *test)
{
	struct dio_drain_test *ctx = test->priv;
	struct dio_drain_race race = { .ctx = ctx, .test = test };
	struct task_struct *reader, *publisher = NULL;
	struct inode_dio_drain *drain;
	unsigned long deadline;
	bool checked, published = false;
	int cpu, pending = 0, error = 0;

	if (num_online_cpus() < 2) {
		kunit_skip(test, "requires two online CPUs");
		return;
	}
	init_completion(&race.checked);
	init_completion(&race.reader_done);
	init_completion(&race.started);
	init_completion(&race.finish);
	ctx->race = &race;
	kunit_activate_static_stub(test, inode_dio_begin_generation,
			dio_drain_delayed_registration);
	reader = kthread_create(dio_drain_delayed_admission, &race, "dio-admit-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, reader);
	get_task_struct(reader);
	cpu = cpumask_any_but(cpu_online_mask, raw_smp_processor_id());
	kthread_bind(reader, cpu);
	wake_up_process(reader);
	checked = wait_for_completion_timeout(&race.checked, HZ);
	if (!checked)
		goto out_reader;
	/* First publication occurs while a registered admission is paused. */
	drain = inode_dio_drain_get(&ctx->drain);
	if (IS_ERR(drain)) {
		error = PTR_ERR(drain);
		goto out_reader;
	}
	publisher = kthread_create(dio_drain_race_publisher, &race, "dio-drain-test");
	if (IS_ERR(publisher)) {
		error = PTR_ERR(publisher);
		publisher = NULL;
		goto out_reader;
	}
	get_task_struct(publisher);
	wake_up_process(publisher);
	deadline = jiffies + HZ;
	/* Cutover must complete while the old registration remains paused. */
	while (!completion_done(&race.started) &&
	       time_before(jiffies, deadline))
		usleep_range(1000, 2000);
	/* A timeout must not turn this into an admission before publication. */
	published = completion_done(&race.started);
out_reader:
	WRITE_ONCE(race.release, true);
	wait_for_completion(&race.reader_done);
	kthread_stop_put(reader);
	if (publisher) {
		wait_for_completion(&race.started);
		pending = atomic_read(&ctx->drain->pending);
	}
	if (race.admitted)
		inode_dio_end_generation(&ctx->inode, race.generation);
	if (publisher) {
		complete(&race.finish);
		kthread_stop_put(publisher);
	}
	kunit_deactivate_static_stub(test, inode_dio_begin_generation);
	ctx->race = NULL;

	/* Report failures only after releasing both tasks and their DIO count. */
	KUNIT_ASSERT_TRUE_MSG(test, checked, "reader did not reach registration");
	KUNIT_ASSERT_EQ_MSG(test, error, 0, "cannot start publisher");
	KUNIT_ASSERT_TRUE_MSG(test, published, "publisher did not publish exclusion");
	KUNIT_EXPECT_FALSE(test, race.admitted);
	KUNIT_EXPECT_TRUE(test, race.registered);
	KUNIT_EXPECT_FALSE(test, race.timed_out);
	KUNIT_EXPECT_FALSE(test, race.generation);
	KUNIT_EXPECT_EQ(test, race.error, 0);
	KUNIT_EXPECT_EQ(test, pending, 0);
}

/* Even when a publisher is suspended, the selected copy remains readable. */
static void dio_drain_latch_interrupted_writer_test(struct kunit *test)
{
	struct dio_drain_test *ctx = test->priv;
	struct inode_dio_drain *drain;

	drain = inode_dio_drain_get(&ctx->drain);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, drain);
	mutex_lock(&drain->lock);
	write_seqcount_latch_begin(&drain->range_seq);
	drain->range[0].active = true;
	drain->range[0].start = 4096;
	drain->range[0].last = 8191;
	/* Odd copy is still inactive while the even copy is being replaced. */
	KUNIT_EXPECT_FALSE(test, inode_dio_drain_overlap(&ctx->inode, drain,
			4096, 4096));
	write_seqcount_latch(&drain->range_seq);
	/* Even copy is now complete while the odd copy is being replaced. */
	KUNIT_EXPECT_TRUE(test, inode_dio_drain_overlap(&ctx->inode, drain,
			4096, 4096));
	KUNIT_EXPECT_FALSE(test, inode_dio_drain_overlap(&ctx->inode, drain,
			8192, 4096));
	drain->range[1] = drain->range[0];
	write_seqcount_latch_end(&drain->range_seq);
	mutex_unlock(&drain->lock);
}

static void dio_drain_repeated_cutover_test(struct kunit *test)
{
	struct dio_drain_test *ctx = test->priv;
	bool old, rejected;
	int i;

	ctx->drain = inode_dio_drain_get(&ctx->drain);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx->drain);
	mutex_lock(&ctx->drain->lock);
	inode_lock_shared(&ctx->inode);
	for (i = 0; i < 128; i++) {
		loff_t pos = (i & 1) ? 4096 : 8192;

		KUNIT_EXPECT_TRUE(test, inode_dio_try_begin(&ctx->inode,
				&ctx->drain, pos, 4096, &old));
		KUNIT_EXPECT_EQ(test, inode_dio_drain_start(&ctx->inode,
				ctx->drain, pos, pos + 4095), 0);
		KUNIT_EXPECT_FALSE(test, inode_dio_try_begin(&ctx->inode,
				&ctx->drain, pos, 4096, &rejected));
		KUNIT_EXPECT_EQ(test, atomic_read(&ctx->drain->pending), 1);
		inode_dio_end_generation(&ctx->inode, old);
		KUNIT_EXPECT_EQ(test, atomic_read(&ctx->drain->pending), 0);
		inode_dio_drain_wait(&ctx->inode, ctx->drain);
		inode_dio_drain_finish(&ctx->inode, ctx->drain);
		KUNIT_EXPECT_FALSE(test, inode_dio_drain_overlap(&ctx->inode,
				ctx->drain, pos, 4096));
	}
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->inode.i_dio_count) &
			INODE_DIO_COUNT_MASK, 0);
	inode_unlock_shared(&ctx->inode);
	mutex_unlock(&ctx->drain->lock);
}

static struct kunit_case dio_drain_test_cases[] = {
	KUNIT_CASE(dio_drain_cohort_test),
	KUNIT_CASE(dio_drain_iomap_ownership_test),
	KUNIT_CASE(dio_drain_delayed_admission_test),
	KUNIT_CASE(dio_drain_latch_interrupted_writer_test),
	KUNIT_CASE(dio_drain_repeated_cutover_test),
	{}
};

static struct kunit_suite dio_drain_test_suite = {
	.name = "inode-dio-drain",
	.init = dio_drain_test_init,
	.exit = dio_drain_test_exit,
	.test_cases = dio_drain_test_cases,
};

kunit_test_suite(dio_drain_test_suite);
MODULE_DESCRIPTION("KUnit tests for generation-based direct I/O draining");
MODULE_LICENSE("GPL");
