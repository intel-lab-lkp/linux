// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/blkdev.h>
#include <linux/completion.h>
#include <linux/highmem.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/iomap.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/uio.h>

struct dio_drain_race;
struct dio_test_device;

struct dio_drain_test {
	struct inode inode;
	struct super_block sb;
	struct inode_dio_drain *drain;
	struct dio_drain_race *race;
	struct kunit *test;
	struct completion endio_entered;
	struct completion endio_release;
	struct iomap_dio *dio;
	ssize_t result;
	int endio_error;
	struct dio_test_device *device;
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
	ctx->test = test;
	init_completion(&ctx->endio_entered);
	init_completion(&ctx->endio_release);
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

/* Use real iomap submission/completion with a hole, without a block device. */
static int dio_drain_map(struct inode *inode, loff_t offset, loff_t length,
		unsigned int flags, struct iomap *iomap, struct iomap *srcmap)
{
	iomap->type = IOMAP_HOLE;
	iomap->addr = IOMAP_NULL_ADDR;
	iomap->offset = offset;
	iomap->length = length;
	return 0;
}

static int dio_drain_map_fail(struct inode *inode, loff_t offset, loff_t length,
		unsigned int flags, struct iomap *iomap, struct iomap *srcmap)
{
	return -EAGAIN;
}

static struct iomap_dio *dio_drain_alloc_fail(void)
{
	return NULL;
}

static const struct iomap_ops dio_drain_map_ops = {
	.iomap_begin = dio_drain_map,
};

static const struct iomap_ops dio_drain_map_fail_ops = {
	.iomap_begin = dio_drain_map_fail,
};

static void dio_drain_iomap_errors_test(struct kunit *test)
{
	struct dio_drain_test *ctx = test->priv;
	struct file file = { .f_inode = &ctx->inode,
		.f_mapping = ctx->inode.i_mapping };
	struct kiocb iocb = { .ki_filp = &file };
	struct kvec vec = { .iov_len = 4096 };
	struct iov_iter iter;
	unsigned int flags;
	bool generation;
	int pass;

	vec.iov_base = kunit_kzalloc(test, vec.iov_len, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, vec.iov_base);
	i_size_write(&ctx->inode, vec.iov_len);
	ctx->drain = inode_dio_drain_get(&ctx->drain);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx->drain);
	mutex_lock(&ctx->drain->lock);
	inode_lock_shared(&ctx->inode);
	/* Repeat with both saved generation values and an armed old cohort. */
	for (pass = 0; pass < 2; pass++) {
		KUNIT_EXPECT_TRUE(test, inode_dio_try_begin(&ctx->inode,
				&ctx->drain, 0, vec.iov_len, &generation));
		flags = IOMAP_DIO_ACCOUNTED |
			(generation ? IOMAP_DIO_GENERATION : 0);
		KUNIT_EXPECT_EQ(test, inode_dio_drain_start(&ctx->inode,
				ctx->drain, 0, vec.iov_len - 1), 0);
		iov_iter_kvec(&iter, ITER_DEST, &vec, 1, vec.iov_len);
		KUNIT_EXPECT_EQ(test, iomap_dio_rw(&iocb, &iter,
				&dio_drain_map_fail_ops, NULL, flags, NULL, 0),
				(ssize_t)-EAGAIN);
		KUNIT_EXPECT_EQ(test, atomic_read(&ctx->drain->pending), 0);
		inode_dio_drain_finish(&ctx->inode, ctx->drain);

		KUNIT_EXPECT_TRUE(test, inode_dio_try_begin(&ctx->inode,
				&ctx->drain, 0, vec.iov_len, &generation));
		flags = IOMAP_DIO_ACCOUNTED |
			(generation ? IOMAP_DIO_GENERATION : 0);
		KUNIT_EXPECT_EQ(test, inode_dio_drain_start(&ctx->inode,
				ctx->drain, 0, vec.iov_len - 1), 0);
		iov_iter_kvec(&iter, ITER_DEST, &vec, 1, vec.iov_len);
		KUNIT_EXPECT_EQ(test, iomap_dio_read_simple(&iocb, &iter,
				dio_drain_map_fail, flags), (ssize_t)-EAGAIN);
		KUNIT_EXPECT_EQ(test, atomic_read(&ctx->drain->pending), 0);
		inode_dio_drain_finish(&ctx->inode, ctx->drain);

		KUNIT_EXPECT_TRUE(test, inode_dio_try_begin(&ctx->inode,
				&ctx->drain, 0, vec.iov_len, &generation));
		flags = IOMAP_DIO_ACCOUNTED |
			(generation ? IOMAP_DIO_GENERATION : 0);
		KUNIT_EXPECT_EQ(test, inode_dio_drain_start(&ctx->inode,
				ctx->drain, 0, vec.iov_len - 1), 0);
		kunit_activate_static_stub(test, iomap_dio_alloc,
				dio_drain_alloc_fail);
		KUNIT_EXPECT_EQ(test, iomap_dio_rw(&iocb, &iter,
				&dio_drain_map_ops, NULL, flags, NULL, 0),
				(ssize_t)-ENOMEM);
		kunit_deactivate_static_stub(test, iomap_dio_alloc);
		KUNIT_EXPECT_EQ(test, atomic_read(&ctx->drain->pending), 0);
		inode_dio_drain_finish(&ctx->inode, ctx->drain);
	}
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->inode.i_dio_count) &
			INODE_DIO_COUNT_MASK, 0);
	inode_unlock_shared(&ctx->inode);
	mutex_unlock(&ctx->drain->lock);
}

static int dio_drain_endio(struct kiocb *iocb, ssize_t size, int error,
		unsigned int flags)
{
	struct dio_drain_test *ctx = file_inode(iocb->ki_filp)->i_private;

	/* Filesystem completion must still belong to the old cohort. */
	KUNIT_EXPECT_EQ(ctx->test, atomic_read(&ctx->drain->pending), 1);
	complete(&ctx->endio_entered);
	if (!wait_for_completion_timeout(&ctx->endio_release, 5 * HZ))
		KUNIT_FAIL(ctx->test, "filesystem completion was not released");
	return ctx->endio_error;
}

static const struct iomap_dio_ops dio_drain_endio_ops = {
	.end_io = dio_drain_endio,
};

static int dio_drain_finish_io(void *data)
{
	struct dio_drain_test *ctx = data;

	ctx->result = iomap_dio_complete(ctx->dio);
	return 0;
}

static void dio_drain_iomap_endio_check(struct kunit *test, int error)
{
	struct dio_drain_test *ctx = test->priv;
	struct file file = { .f_inode = &ctx->inode,
		.f_mapping = ctx->inode.i_mapping };
	struct kiocb iocb = { .ki_filp = &file };
	struct kvec vec = { .iov_len = 8192 };
	struct iov_iter iter;
	struct task_struct *task;
	unsigned int flags;
	bool generation, newer;
	bool entered;

	vec.iov_base = kunit_kmalloc(test, vec.iov_len, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, vec.iov_base);
	memset(vec.iov_base, 0x5a, vec.iov_len);
	/* Also check a short read and the iterator/position accounting. */
	i_size_write(&ctx->inode, 4096);
	KUNIT_ASSERT_TRUE(test, inode_dio_try_begin(&ctx->inode, &ctx->drain,
			0, vec.iov_len, &generation));
	flags = IOMAP_DIO_ACCOUNTED |
		(generation ? IOMAP_DIO_GENERATION : 0);
	iov_iter_kvec(&iter, ITER_DEST, &vec, 1, vec.iov_len);
	ctx->dio = __iomap_dio_rw(&iocb, &iter, &dio_drain_map_ops,
			&dio_drain_endio_ops, flags, NULL, 0);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx->dio);
	ctx->drain = inode_dio_drain_get(&ctx->drain);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx->drain);
	ctx->endio_error = error;
	mutex_lock(&ctx->drain->lock);
	inode_lock_shared(&ctx->inode);
	KUNIT_EXPECT_EQ(test, inode_dio_drain_start(&ctx->inode, ctx->drain,
			0, 4095), 0);
	task = kthread_create(dio_drain_finish_io, ctx, "dio-endio-test");
	if (IS_ERR(task)) {
		complete(&ctx->endio_release);
		ctx->result = iomap_dio_complete(ctx->dio);
		KUNIT_FAIL(test, "cannot start filesystem completion");
	} else {
		get_task_struct(task);
		wake_up_process(task);
		entered = wait_for_completion_timeout(&ctx->endio_entered, HZ);
		KUNIT_EXPECT_TRUE(test, entered);
		KUNIT_EXPECT_EQ(test, atomic_read(&ctx->drain->pending), 1);
		KUNIT_EXPECT_TRUE(test, inode_dio_try_begin(&ctx->inode,
				&ctx->drain, 8192, 4096, &newer));
		/* New disjoint I/O can finish while old end_io remains blocked. */
		inode_dio_end_generation(&ctx->inode, newer);
		KUNIT_EXPECT_EQ(test, atomic_read(&ctx->drain->pending), 1);
		complete(&ctx->endio_release);
		kthread_stop_put(task);
	}
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->drain->pending), 0);
	inode_dio_drain_wait(&ctx->inode, ctx->drain);
	inode_dio_drain_finish(&ctx->inode, ctx->drain);
	inode_unlock_shared(&ctx->inode);
	mutex_unlock(&ctx->drain->lock);
	KUNIT_EXPECT_EQ(test, ctx->result, error ? (ssize_t)error : (ssize_t)4096);
	KUNIT_EXPECT_EQ(test, iocb.ki_pos, error ? (loff_t)0 : (loff_t)4096);
	KUNIT_EXPECT_EQ(test, iov_iter_count(&iter), (size_t)4096);
	KUNIT_EXPECT_PTR_EQ(test, memchr_inv(vec.iov_base, 0, 4096), NULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->inode.i_dio_count) &
			INODE_DIO_COUNT_MASK, 0);
}

static void dio_drain_iomap_endio_test(struct kunit *test)
{
	dio_drain_iomap_endio_check(test, 0);
}

static void dio_drain_iomap_endio_error_test(struct kunit *test)
{
	dio_drain_iomap_endio_check(test, -EIO);
}

/*
 * A real bio-based block device: iomap allocates and submits the bio through
 * the block layer.  Keeping the bio in the driver gives the test control over
 * device completion without replacing iomap's submit or end_io callbacks.
 */
struct dio_test_device {
	struct dio_drain_test *ctx;
	struct gendisk *disk;
	struct bio *bio;
	struct completion submitted;
	struct completion done;
	struct kiocb iocb;
	struct file file;
	struct iov_iter iter;
	struct kvec vec;
	u8 *data;
	unsigned int dio_flags;
	unsigned int submissions;
	unsigned int maps;
	unsigned int endios;
	ssize_t result;
	ssize_t endio_size;
	int endio_error;
	int pending_at_endio;
	bool partial;
	bool beyond_end;
};

static void dio_test_submit_bio(struct bio *bio)
{
	struct dio_test_device *dev = bio->bi_bdev->bd_disk->private_data;

	dev->submissions++;
	dev->bio = bio;
	complete(&dev->submitted);
}

static const struct block_device_operations dio_test_bdev_ops = {
	.owner = THIS_MODULE,
	.submit_bio = dio_test_submit_bio,
};

static void dio_test_free_disk(void *data)
{
	struct gendisk *disk = data;

	del_gendisk(disk);
	put_disk(disk);
}

static struct dio_test_device *dio_test_alloc_device(struct kunit *test)
{
	struct dio_drain_test *ctx = test->priv;
	struct queue_limits lim = { .logical_block_size = 512 };
	struct dio_test_device *dev;
	struct gendisk *disk;
	int error;

	dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev);
	dev->ctx = ctx;
	dev->data = kunit_kmalloc(test, 2 * PAGE_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev->data);
	dev->vec.iov_base = kunit_kmalloc(test, 2 * PAGE_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev->vec.iov_base);
	init_completion(&dev->submitted);
	init_completion(&dev->done);
	disk = blk_alloc_disk(&lim, NUMA_NO_NODE);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, disk);
	disk->fops = &dio_test_bdev_ops;
	disk->private_data = dev;
	disk->flags |= GENHD_FL_HIDDEN | GENHD_FL_NO_PART;
	strscpy(disk->disk_name, "dio-kunit", DISK_NAME_LEN);
	set_capacity(disk, 2 * PAGE_SIZE >> SECTOR_SHIFT);
	error = add_disk(disk);
	if (error) {
		put_disk(disk);
		KUNIT_FAIL(test, "cannot add block device: %d", error);
		return NULL;
	}
	error = kunit_add_action_or_reset(test, dio_test_free_disk, disk);
	KUNIT_ASSERT_EQ(test, error, 0);
	dev->disk = disk;
	ctx->device = dev;
	dev->file.f_inode = &ctx->inode;
	dev->file.f_mapping = ctx->inode.i_mapping;
	dev->iocb.ki_filp = &dev->file;
	return dev;
}

static int dio_test_map(struct inode *inode, loff_t offset, loff_t length,
		unsigned int flags, struct iomap *iomap, struct iomap *srcmap)
{
	struct dio_drain_test *ctx = inode->i_private;
	struct dio_test_device *dev = ctx->device;

	dev->maps++;
	/* A second-extent fault after the first page has really been issued. */
	if (dev->partial && offset >= PAGE_SIZE)
		return -EFAULT;
	iomap->type = IOMAP_MAPPED;
	iomap->offset = offset;
	iomap->length = PAGE_SIZE;
	iomap->addr = dev->beyond_end ? 2 * PAGE_SIZE : offset;
	iomap->bdev = dev->disk->part0;
	return 0;
}

static int dio_test_endio(struct kiocb *iocb, ssize_t size, int error,
		unsigned int flags)
{
	struct dio_drain_test *ctx = file_inode(iocb->ki_filp)->i_private;
	struct dio_test_device *dev = ctx->device;

	dev->endios++;
	dev->endio_size = size;
	dev->endio_error = error;
	dev->pending_at_endio = atomic_read(&ctx->drain->pending);
	return error;
}

static const struct iomap_ops dio_test_map_ops = {
	.iomap_begin = dio_test_map,
};

static const struct iomap_dio_ops dio_test_endio_ops = {
	.end_io = dio_test_endio,
};

static int dio_test_write(void *data)
{
	struct dio_test_device *dev = data;

	inode_lock_shared(&dev->ctx->inode);
	dev->result = iomap_dio_rw(&dev->iocb, &dev->iter,
			&dio_test_map_ops, &dio_test_endio_ops,
			dev->dio_flags, NULL, 0);
	inode_unlock_shared(&dev->ctx->inode);
	complete(&dev->done);
	return 0;
}

static void dio_test_complete_bio(struct dio_test_device *dev, bool error)
{
	struct bio *bio = dev->bio;
	struct bio_vec bvec;
	struct bvec_iter iter;
	size_t offset = bio->bi_iter.bi_sector << SECTOR_SHIFT;

	if (!error) {
		bio_for_each_segment(bvec, bio, iter) {
			void *source = bvec_kmap_local(&bvec);

			memcpy(dev->data + offset, source, bvec.bv_len);
			kunmap_local(source);
			offset += bvec.bv_len;
		}
	}
	dev->bio = NULL;
	bio_endio_status(bio, error ? BLK_STS_IOERR : BLK_STS_OK);
}

static void dio_drain_bio_write_check(struct kunit *test, bool partial,
		bool beyond_end)
{
	struct dio_drain_test *ctx = test->priv;
	struct dio_test_device *dev = dio_test_alloc_device(test);
	struct task_struct *task;
	bool generation, newer, admitted;
	unsigned long waited;
	int pass;

	KUNIT_ASSERT_NOT_NULL(test, dev);
	ctx->drain = inode_dio_drain_get(&ctx->drain);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx->drain);
	i_size_write(&ctx->inode, 2 * PAGE_SIZE);
	dev->partial = partial;
	dev->beyond_end = beyond_end;
	/* Both generation tokens must survive successful and failed writes. */
	for (pass = 0; pass < 2; pass++) {
		dev->vec.iov_len = partial ? 2 * PAGE_SIZE : PAGE_SIZE;
		memset(dev->vec.iov_base, 0x5a, dev->vec.iov_len);
		memset(dev->data, 0xa5, 2 * PAGE_SIZE);
		dev->iocb.ki_pos = 0;
		dev->submissions = dev->maps = dev->endios = 0;
		reinit_completion(&dev->submitted);
		reinit_completion(&dev->done);
		iov_iter_kvec(&dev->iter, ITER_SOURCE, &dev->vec, 1,
				dev->vec.iov_len);
		KUNIT_ASSERT_TRUE(test, inode_dio_try_begin(&ctx->inode,
				&ctx->drain, 0, dev->vec.iov_len, &generation));
		KUNIT_EXPECT_EQ(test, generation, (bool)pass);
		dev->dio_flags = IOMAP_DIO_ACCOUNTED |
			(generation ? IOMAP_DIO_GENERATION : 0) |
			(partial ? IOMAP_DIO_PARTIAL : 0);
		mutex_lock(&ctx->drain->lock);
		inode_lock_shared(&ctx->inode);
		KUNIT_EXPECT_EQ(test, inode_dio_drain_start(&ctx->inode,
				ctx->drain, 0, 2 * PAGE_SIZE - 1), 0);
		task = kthread_create(dio_test_write, dev, "dio-bio-test");
		if (IS_ERR(task)) {
			inode_dio_end_generation(&ctx->inode, generation);
			inode_dio_drain_finish(&ctx->inode, ctx->drain);
			inode_unlock_shared(&ctx->inode);
			mutex_unlock(&ctx->drain->lock);
			KUNIT_FAIL(test, "cannot start direct write");
			break;
		}
		get_task_struct(task);
		wake_up_process(task);
		if (!beyond_end) {
			waited = wait_for_completion_timeout(&dev->submitted,
					5 * HZ);
			KUNIT_EXPECT_NE(test, waited, 0UL);
			KUNIT_EXPECT_EQ(test, dev->submissions, 1U);
			KUNIT_EXPECT_FALSE(test, completion_done(&dev->done));
			KUNIT_EXPECT_EQ(test,
					atomic_read(&ctx->drain->pending), 1);
			admitted = inode_dio_try_begin(&ctx->inode,
					&ctx->drain, 2 * PAGE_SIZE, PAGE_SIZE,
					&newer);
			KUNIT_EXPECT_TRUE(test, admitted);
			if (admitted)
				inode_dio_end_generation(&ctx->inode, newer);
			KUNIT_EXPECT_EQ(test,
					atomic_read(&ctx->drain->pending), 1);
			if (dev->bio) {
				KUNIT_EXPECT_EQ(test, bio_op(dev->bio),
						REQ_OP_WRITE);
				KUNIT_EXPECT_EQ(test, dev->bio->bi_iter.bi_size,
						(unsigned int)PAGE_SIZE);
				dio_test_complete_bio(dev, !partial);
			}
		}
		waited = wait_for_completion_timeout(&dev->done, 5 * HZ);
		KUNIT_EXPECT_NE(test, waited, 0UL);
		kthread_stop_put(task);
		KUNIT_EXPECT_EQ(test, dev->submissions, beyond_end ? 0U : 1U);
		KUNIT_EXPECT_EQ(test, dev->maps, partial ? 2U : 1U);
		KUNIT_EXPECT_EQ(test, dev->endios, 1U);
		KUNIT_EXPECT_EQ(test, dev->endio_size, (ssize_t)PAGE_SIZE);
		KUNIT_EXPECT_EQ(test, dev->endio_error, partial ? 0 : -EIO);
		KUNIT_EXPECT_EQ(test, dev->pending_at_endio, 1);
		KUNIT_EXPECT_EQ(test, dev->result,
				partial ? (ssize_t)PAGE_SIZE : (ssize_t)-EIO);
		KUNIT_EXPECT_EQ(test, dev->iocb.ki_pos,
				partial ? (loff_t)PAGE_SIZE : (loff_t)0);
		KUNIT_EXPECT_EQ(test, iov_iter_count(&dev->iter),
				partial ? (size_t)PAGE_SIZE : (size_t)0);
		KUNIT_EXPECT_PTR_EQ(test, memchr_inv(dev->data,
				partial ? 0x5a : 0xa5, PAGE_SIZE), NULL);
		KUNIT_EXPECT_PTR_EQ(test, memchr_inv(dev->data + PAGE_SIZE,
				0xa5, PAGE_SIZE), NULL);
		KUNIT_EXPECT_EQ(test, atomic_read(&ctx->drain->pending), 0);
		/* No I/O remains; let accounting regressions fail without hanging. */
		if (atomic_read(&ctx->drain->pending)) {
			atomic_set(&ctx->drain->pending, 0);
			wake_up_var(&ctx->inode.i_dio_count);
		}
		inode_dio_drain_wait(&ctx->inode, ctx->drain);
		inode_dio_drain_finish(&ctx->inode, ctx->drain);
		KUNIT_EXPECT_EQ(test, atomic_read(&ctx->inode.i_dio_count) &
				INODE_DIO_COUNT_MASK, 0);
		inode_unlock_shared(&ctx->inode);
		mutex_unlock(&ctx->drain->lock);
	}
}

static void dio_drain_partial_write_test(struct kunit *test)
{
	dio_drain_bio_write_check(test, true, false);
}

static void dio_drain_bio_completion_error_test(struct kunit *test)
{
	dio_drain_bio_write_check(test, false, false);
}

static void dio_drain_bio_submission_error_test(struct kunit *test)
{
	/* The block layer rejects this before the device can see the bio. */
	dio_drain_bio_write_check(test, false, true);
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
	KUNIT_CASE(dio_drain_iomap_errors_test),
	KUNIT_CASE(dio_drain_iomap_endio_test),
	KUNIT_CASE(dio_drain_iomap_endio_error_test),
	KUNIT_CASE(dio_drain_partial_write_test),
	KUNIT_CASE(dio_drain_bio_completion_error_test),
	KUNIT_CASE(dio_drain_bio_submission_error_test),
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
