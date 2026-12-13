// SPDX-License-Identifier: GPL-2.0
/*
 * Shared KUnit test fixture for fs/jbd2.
 *
 * Provides a memory-backed bio-based gendisk (dense and sparse rbtree modes),
 * I/O logging, fault injection, deterministic pause points, an independent
 * journal image builder, crash snapshot/restore, a second-thread worker
 * helper, an anonymous VFS superblock for inode journals and file-mapping
 * folios, and a private procfs reader.
 */

#include <kunit/resource.h>
#include <kunit/test.h>
#include <linux/backing-dev.h>
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/crc32.h>
#include <linux/crc32c.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/highmem.h>
#include <linux/idr.h>
#include <linux/jbd2.h>
#include <linux/kthread.h>
#include <linux/math64.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mount.h>
#include <linux/pagemap.h>
#include <linux/rbtree.h>
#include <linux/rcupdate.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uio.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>
#include <linux/writeback.h>

#include "jbd2-test-lib.h"

bool jbd2_test_run_known_bugs;
module_param_named(run_known_bugs, jbd2_test_run_known_bugs, bool, 0644);
MODULE_PARM_DESC(run_known_bugs,
		 "Run KUnit cases for known unfixed jbd2 bugs (default false)");

static DEFINE_IDA(jbd2_test_disk_ida);

/* -------------------------------------------------------------------------
 * Sparse rbtree backing store
 */

struct jbd2_sparse_blk {
	struct rb_node node;
	u64 blk;
	u8 *data;
};

static struct jbd2_sparse_blk *sparse_find_locked(struct jbd2_test_disk *d,
						  u64 blk)
{
	struct rb_node *n = d->sparse_root.rb_node;

	while (n) {
		struct jbd2_sparse_blk *entry;

		entry = rb_entry(n, struct jbd2_sparse_blk, node);
		if (blk < entry->blk)
			n = n->rb_left;
		else if (blk > entry->blk)
			n = n->rb_right;
		else
			return entry;
	}
	return NULL;
}

static struct jbd2_sparse_blk *sparse_insert_locked(struct jbd2_test_disk *d,
						    struct jbd2_sparse_blk *ins)
{
	struct rb_node **link = &d->sparse_root.rb_node;
	struct rb_node *parent = NULL;

	while (*link) {
		struct jbd2_sparse_blk *entry;

		parent = *link;
		entry = rb_entry(parent, struct jbd2_sparse_blk, node);
		if (ins->blk < entry->blk)
			link = &parent->rb_left;
		else if (ins->blk > entry->blk)
			link = &parent->rb_right;
		else
			return entry;
	}

	rb_link_node(&ins->node, parent, link);
	rb_insert_color(&ins->node, &d->sparse_root);
	return NULL;
}

static void sparse_free_all(struct jbd2_test_disk *d)
{
	struct jbd2_sparse_blk *pos, *tmp;

	rbtree_postorder_for_each_entry_safe(pos, tmp, &d->sparse_root, node) {
		kfree(pos->data);
		kfree(pos);
	}
	d->sparse_root = RB_ROOT;
}

static struct jbd2_sparse_blk *sparse_alloc_blk(u32 blocksize, u64 blk)
{
	struct jbd2_sparse_blk *sb;

	sb = kzalloc_obj(*sb, GFP_ATOMIC);
	if (!sb)
		return NULL;
	sb->data = kzalloc(blocksize, GFP_ATOMIC);
	if (!sb->data) {
		kfree(sb);
		return NULL;
	}
	sb->blk = blk;
	return sb;
}

static void sparse_read_bytes(struct jbd2_test_disk *d, u64 pos, void *dst,
			      size_t len)
{
	u8 *out = dst;
	u32 bsz = d->blocksize;
	u32 mask = bsz - 1;
	unsigned long flags;

	while (len) {
		u64 blk = pos >> d->blkbits;
		u32 off = pos & mask;
		size_t chunk = min_t(size_t, len, bsz - off);
		struct jbd2_sparse_blk *sb;

		spin_lock_irqsave(&d->sparse_lock, flags);
		sb = sparse_find_locked(d, blk);
		if (sb)
			memcpy(out, sb->data + off, chunk);
		else
			memset(out, 0, chunk);
		spin_unlock_irqrestore(&d->sparse_lock, flags);

		pos += chunk;
		out += chunk;
		len -= chunk;
	}
}

static int sparse_write_bytes(struct jbd2_test_disk *d, u64 pos,
			      const void *src, size_t len, bool fill_mode,
			      u8 fill_byte)
{
	const u8 *in = src;
	u32 bsz = d->blocksize;
	u32 mask = bsz - 1;
	unsigned long flags;

	while (len) {
		u64 blk = pos >> d->blkbits;
		u32 off = pos & mask;
		size_t chunk = min_t(size_t, len, bsz - off);
		struct jbd2_sparse_blk *sb, *fresh = NULL;

		spin_lock_irqsave(&d->sparse_lock, flags);
		sb = sparse_find_locked(d, blk);
		if (!sb) {
			if (fill_mode && fill_byte == 0) {
				spin_unlock_irqrestore(&d->sparse_lock, flags);
				goto next;
			}
			spin_unlock_irqrestore(&d->sparse_lock, flags);

			fresh = sparse_alloc_blk(bsz, blk);
			if (!fresh)
				return -ENOMEM;

			spin_lock_irqsave(&d->sparse_lock, flags);
			sb = sparse_insert_locked(d, fresh);
			if (sb) {
				/* Lost concurrent insert race. */
				kfree(fresh->data);
				kfree(fresh);
			} else {
				sb = fresh;
			}
		}

		if (fill_mode)
			memset(sb->data + off, fill_byte, chunk);
		else
			memcpy(sb->data + off, in, chunk);
		spin_unlock_irqrestore(&d->sparse_lock, flags);

next:
		pos += chunk;
		if (!fill_mode)
			in += chunk;
		len -= chunk;
	}
	return 0;
}

/* -------------------------------------------------------------------------
 * Task tracking, I/O logging, fault matching, and bio pause gate
 */

static bool disk_is_tracked_task_locked(struct jbd2_test_disk *d,
					struct task_struct *task)
{
	unsigned int i;

	if (task == d->owner)
		return true;
	if (d->journal_task && d->journal_task == task)
		return true;
	for (i = 0; i < d->nr_tracked_tasks; i++) {
		if (d->tracked_tasks[i] == task)
			return true;
	}
	return false;
}

static void disk_set_journal_task(struct jbd2_test_disk *d,
				  struct task_struct *task)
{
	unsigned long flags;

	spin_lock_irqsave(&d->io_lock, flags);
	d->journal_task = task;
	spin_unlock_irqrestore(&d->io_lock, flags);
}

static void disk_clear_journal_task(struct jbd2_test_disk *d,
				    struct task_struct *expected)
{
	unsigned long flags;

	if (!expected)
		return;
	spin_lock_irqsave(&d->io_lock, flags);
	if (d->journal_task == expected)
		d->journal_task = NULL;
	spin_unlock_irqrestore(&d->io_lock, flags);
}

void jbd2_test_disk_track_task(struct jbd2_test_disk *d,
			       struct task_struct *task)
{
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&d->io_lock, flags);
	for (i = 0; i < d->nr_tracked_tasks; i++) {
		if (d->tracked_tasks[i] == task)
			goto out;
	}
	if (d->nr_tracked_tasks < JBD2_TEST_MAX_TRACKED_TASKS)
		d->tracked_tasks[d->nr_tracked_tasks++] = task;
out:
	spin_unlock_irqrestore(&d->io_lock, flags);
}

static enum jbd2_io_op classify_bio(struct bio *bio)
{
	switch (bio_op(bio)) {
	case REQ_OP_READ:
		return JBD2_IO_READ;
	case REQ_OP_WRITE:
		if (bio_sectors(bio) == 0 && (bio->bi_opf & REQ_PREFLUSH))
			return JBD2_IO_FLUSH;
		return JBD2_IO_WRITE;
	case REQ_OP_DISCARD:
		return JBD2_IO_DISCARD;
	case REQ_OP_WRITE_ZEROES:
		return JBD2_IO_WRITE_ZEROES;
	default:
		return JBD2_IO_NONE;
	}
}

static bool blk_range_overlaps(u64 a_start, u64 a_end, u64 b_start, u64 b_end)
{
	return a_start <= b_end && b_start <= a_end;
}

static blk_status_t check_faults_locked(struct jbd2_test_disk *d,
					enum jbd2_io_op op, u64 blk,
					u32 nr_blks, bool is_tracked)
{
	u64 last_blk = nr_blks ? (blk + nr_blks - 1) : blk;
	unsigned int i;

	for (i = 0; i < JBD2_TEST_MAX_FAULTS; i++) {
		struct jbd2_fault_rule *r = &d->faults[i];

		if (!r->active || r->op != op)
			continue;
		if (!r->match_any_task && !is_tracked)
			continue;
		if (r->match_range &&
		    !blk_range_overlaps(blk, last_blk, r->start_blk,
					r->end_blk))
			continue;

		r->hits++;
		if (r->countdown == 0)
			return r->status;
		if (r->hits == r->countdown) {
			r->active = false;
			return r->status;
		}
	}
	return BLK_STS_OK;
}

static bool check_gate_locked(struct jbd2_test_disk *d, enum jbd2_io_op op,
			      u64 blk, u32 nr_blks, blk_opf_t opf,
			      bool is_tracked)
{
	struct jbd2_pause_gate *g = &d->gate;
	u64 last_blk = nr_blks ? (blk + nr_blks - 1) : blk;

	if (!g->armed || g->op != op)
		return false;
	if (!g->match_any_task && !is_tracked)
		return false;
	if (g->match_blk && !blk_range_overlaps(blk, last_blk, g->blocknr,
						g->blocknr))
		return false;
	if (g->req_flags_mask && (opf & g->req_flags_mask) != g->req_flags_mask)
		return false;

	g->armed = false;
	g->triggered = true;
	return true;
}

static void jbd2_test_submit_bio(struct bio *bio)
{
	struct jbd2_test_disk *d = bio->bi_bdev->bd_disk->private_data;
	enum jbd2_io_op op = classify_bio(bio);
	u64 pos = (u64)bio->bi_iter.bi_sector << SECTOR_SHIFT;
	u64 len_bytes = (u64)bio_sectors(bio) << SECTOR_SHIFT;
	u64 blk = pos >> d->blkbits;
	u32 nr_blks = len_bytes >> d->blkbits;
	u64 disk_bytes = d->nr_blocks << d->blkbits;
	blk_status_t status = BLK_STS_OK;
	unsigned long flags;
	bool is_tracked;
	bool hit_gate;

	if (len_bytes && (pos > disk_bytes || len_bytes > disk_bytes - pos)) {
		bio->bi_status = BLK_STS_IOERR;
		bio_endio(bio);
		return;
	}

	spin_lock_irqsave(&d->io_lock, flags);
	is_tracked = disk_is_tracked_task_locked(d, current);
	hit_gate = check_gate_locked(d, op, blk, nr_blks, bio->bi_opf,
				     is_tracked);
	spin_unlock_irqrestore(&d->io_lock, flags);

	if (hit_gate) {
		complete(&d->gate.hit);
		if (!wait_for_completion_timeout(&d->gate.release, 5 * HZ)) {
			spin_lock_irqsave(&d->io_lock, flags);
			d->gate.timed_out = true;
			spin_unlock_irqrestore(&d->io_lock, flags);
		}
	}

	spin_lock_irqsave(&d->io_lock, flags);
	status = check_faults_locked(d, op, blk, nr_blks, is_tracked);
	if (d->io_log) {
		if (d->io_log_count < JBD2_TEST_IO_LOG_CAP) {
			struct jbd2_io_event *ev = &d->io_log[d->io_log_count++];

			ev->op = op;
			ev->blocknr = blk;
			ev->nr_blocks = nr_blks;
			ev->opf = bio->bi_opf;
			ev->task = current;
			ev->status = status;
		} else {
			d->io_log_overflow++;
		}
	}
	spin_unlock_irqrestore(&d->io_lock, flags);

	if (status != BLK_STS_OK) {
		bio->bi_status = status;
		bio_endio(bio);
		return;
	}

	switch (op) {
	case JBD2_IO_FLUSH:
		break;
	case JBD2_IO_DISCARD: {
		u8 fill = (d->flags & JBD2_TEST_DISK_DISCARD_POISON) ?
			  JBD2_TEST_DISCARD_POISON_BYTE : 0;

		if (d->flags & JBD2_TEST_DISK_SPARSE) {
			if (sparse_write_bytes(d, pos, NULL, len_bytes, true,
					       fill))
				status = BLK_STS_RESOURCE;
		} else {
			memset(d->data + pos, fill, len_bytes);
		}
		break;
	}
	case JBD2_IO_WRITE_ZEROES:
		if (d->flags & JBD2_TEST_DISK_SPARSE) {
			if (sparse_write_bytes(d, pos, NULL, len_bytes, true, 0))
				status = BLK_STS_RESOURCE;
		} else {
			memset(d->data + pos, 0, len_bytes);
		}
		break;
	case JBD2_IO_READ:
	case JBD2_IO_WRITE: {
		struct bio_vec bvec;
		struct bvec_iter iter;
		u64 cur = pos;

		bio_for_each_segment(bvec, bio, iter) {
			void *addr = bvec_kmap_local(&bvec);

			if (op == JBD2_IO_READ) {
				if (d->flags & JBD2_TEST_DISK_SPARSE)
					sparse_read_bytes(d, cur, addr,
							  bvec.bv_len);
				else
					memcpy(addr, d->data + cur,
					       bvec.bv_len);
			} else {
				if (d->flags & JBD2_TEST_DISK_SPARSE) {
					if (sparse_write_bytes(d, cur, addr,
							       bvec.bv_len,
							       false, 0))
						status = BLK_STS_RESOURCE;
				} else {
					memcpy(d->data + cur, addr,
					       bvec.bv_len);
				}
			}
			kunmap_local(addr);
			if (status != BLK_STS_OK)
				break;
			cur += bvec.bv_len;
		}
		break;
	}
	default:
		status = BLK_STS_NOTSUPP;
		break;
	}

	bio->bi_status = status;
	bio_endio(bio);
}

static int jbd2_test_bdev_open(struct gendisk *disk, blk_mode_t mode)
{
	struct jbd2_test_disk *d = disk->private_data;

	/*
	 * Allow only the owning test thread's fixture open; reject udev/blkid
	 * probes with -EBUSY.
	 */
	if (current != READ_ONCE(d->owner))
		return -EBUSY;
	return 0;
}

static const struct block_device_operations jbd2_test_bdev_ops = {
	.owner		= THIS_MODULE,
	.open		= jbd2_test_bdev_open,
	.submit_bio	= jbd2_test_submit_bio,
};

static void jbd2_test_disk_destroy(struct jbd2_test_disk *d)
{
	if (!d)
		return;

	complete_all(&d->gate.release);

	/*
	 * If a test left a live journal thread or worker referencing this
	 * disk, intentionally leak it rather than causing a UAF.
	 */
	if (d->pinned)
		return;

	if (!IS_ERR_OR_NULL(d->bdev_file)) {
		bdev_fput(d->bdev_file);
		flush_delayed_fput();
		d->bdev_file = NULL;
		d->bdev = NULL;
	}
	if (d->disk) {
		del_gendisk(d->disk);
		put_disk(d->disk);
		d->disk = NULL;
	}
	if (d->ida_id >= 0) {
		ida_free(&jbd2_test_disk_ida, d->ida_id);
		d->ida_id = -1;
	}
	if (d->flags & JBD2_TEST_DISK_SPARSE)
		sparse_free_all(d);
	else
		vfree(d->data);
	vfree(d->io_log);
	kfree(d);
}

KUNIT_DEFINE_ACTION_WRAPPER(jbd2_test_disk_destroy_action,
			    jbd2_test_disk_destroy, struct jbd2_test_disk *);

struct jbd2_test_disk *jbd2_test_disk_create(struct kunit *test, u32 blocksize,
					     u64 nr_blocks, unsigned int flags)
{
	struct queue_limits lim = {
		.logical_block_size	= 512,
		.physical_block_size	= blocksize,
		.features		= BLK_FEAT_SYNCHRONOUS |
					  BLK_FEAT_WRITE_CACHE |
					  BLK_FEAT_FUA,
	};
	struct jbd2_test_disk *d;
	struct gendisk *disk;
	struct file *bdev_file;
	sector_t sectors;
	int ret;

	KUNIT_ASSERT_TRUE(test, is_power_of_2(blocksize) &&
			  blocksize >= 1024 && blocksize <= 4096);
	if (flags & JBD2_TEST_DISK_SPARSE)
		KUNIT_ASSERT_EQ_MSG(test, blocksize, 1024U,
				    "sparse 64-bit disk requires 1 KiB blocks");

	if (flags & JBD2_TEST_DISK_DISCARD) {
		lim.max_hw_discard_sectors = UINT_MAX;
		lim.discard_granularity = blocksize;
		lim.max_write_zeroes_sectors = UINT_MAX;
	}

	/*
	 * Allocate with raw kzalloc (not kunit_kzalloc) so leak-safe disk
	 * pinning keeps this struct alive if teardown skips del_gendisk().
	 */
	d = kzalloc_obj(*d);
	KUNIT_ASSERT_NOT_NULL(test, d);
	d->ida_id = -1;
	d->blocksize = blocksize;
	d->blkbits = ilog2(blocksize);
	d->flags = flags;
	d->owner = current;
	d->sparse_root = RB_ROOT;
	spin_lock_init(&d->sparse_lock);
	spin_lock_init(&d->io_lock);
	init_completion(&d->gate.hit);
	init_completion(&d->gate.release);

	d->io_log = vzalloc(sizeof(*d->io_log) * JBD2_TEST_IO_LOG_CAP);
	if (!d->io_log) {
		kfree(d);
		KUNIT_FAIL_AND_ABORT(test, "failed to allocate io_log");
	}

	if (flags & JBD2_TEST_DISK_SPARSE) {
		sectors = JBD2_TEST_SPARSE_SECTORS;
		d->nr_blocks = (u64)sectors >> (d->blkbits - SECTOR_SHIFT);
	} else {
		d->nr_blocks = nr_blocks;
		sectors = (sector_t)(nr_blocks << (d->blkbits - SECTOR_SHIFT));
		d->data = vzalloc(nr_blocks * blocksize);
		if (!d->data) {
			vfree(d->io_log);
			kfree(d);
			KUNIT_FAIL_AND_ABORT(test,
					     "failed to allocate dense disk");
		}
	}

	d->ida_id = ida_alloc(&jbd2_test_disk_ida, GFP_KERNEL);
	if (d->ida_id < 0) {
		jbd2_test_disk_destroy(d);
		KUNIT_FAIL_AND_ABORT(test, "ida_alloc failed");
	}
	snprintf(d->name, sizeof(d->name),
		 (flags & JBD2_TEST_DISK_SLASH_NAME) ? "jbd2/kunit%d" :
		 "jbd2kunit%d", d->ida_id);

	disk = blk_alloc_disk(&lim, NUMA_NO_NODE);
	if (IS_ERR(disk)) {
		jbd2_test_disk_destroy(d);
		KUNIT_FAIL_AND_ABORT(test, "blk_alloc_disk failed: %ld",
				     PTR_ERR(disk));
	}
	strscpy(disk->disk_name, d->name, sizeof(disk->disk_name));
	disk->flags |= GENHD_FL_NO_PART;
	disk->fops = &jbd2_test_bdev_ops;
	disk->private_data = d;
	set_capacity(disk, sectors);

	ret = add_disk(disk);
	if (ret) {
		put_disk(disk);
		jbd2_test_disk_destroy(d);
		KUNIT_FAIL_AND_ABORT(test, "add_disk failed: %d", ret);
	}
	d->disk = disk;

	/* Register cleanup immediately once disk is live. */
	ret = kunit_add_action_or_reset(test, jbd2_test_disk_destroy_action, d);
	KUNIT_ASSERT_EQ(test, ret, 0);

	bdev_file = bdev_file_open_by_dev(disk_devt(disk),
					  BLK_OPEN_READ | BLK_OPEN_WRITE |
					  BLK_OPEN_EXCL, d, NULL);
	KUNIT_ASSERT_FALSE(test, IS_ERR(bdev_file));
	d->bdev_file = bdev_file;
	d->bdev = file_bdev(bdev_file);

	ret = set_blocksize(d->bdev_file, blocksize);
	KUNIT_ASSERT_EQ(test, ret, 0);

	return d;
}

u8 *jbd2_test_block(struct jbd2_test_disk *d, u64 blk)
{
	if (WARN_ON_ONCE(d->flags & JBD2_TEST_DISK_SPARSE))
		return NULL;
	if (WARN_ON_ONCE(blk >= d->nr_blocks))
		return NULL;
	return d->data + (blk << d->blkbits);
}

void jbd2_test_block_read(struct jbd2_test_disk *d, u64 blk, void *buf)
{
	if (d->flags & JBD2_TEST_DISK_SPARSE)
		sparse_read_bytes(d, blk << d->blkbits, buf, d->blocksize);
	else
		memcpy(buf, jbd2_test_block(d, blk), d->blocksize);
}

void jbd2_test_block_write(struct jbd2_test_disk *d, u64 blk, const void *buf)
{
	if (d->flags & JBD2_TEST_DISK_SPARSE)
		WARN_ON_ONCE(sparse_write_bytes(d, blk << d->blkbits, buf,
						d->blocksize, false, 0));
	else
		memcpy(jbd2_test_block(d, blk), buf, d->blocksize);
}

/* -------------------------------------------------------------------------
 * I/O log & fault injection helpers
 */

void jbd2_test_io_log_reset(struct jbd2_test_disk *d)
{
	unsigned long flags;

	spin_lock_irqsave(&d->io_lock, flags);
	d->io_log_count = 0;
	d->io_log_overflow = 0;
	spin_unlock_irqrestore(&d->io_lock, flags);
}

unsigned int jbd2_test_io_log_count(struct jbd2_test_disk *d,
				    enum jbd2_io_op op, bool tracked_only)
{
	unsigned long flags;
	unsigned int i, count = 0;

	spin_lock_irqsave(&d->io_lock, flags);
	for (i = 0; i < d->io_log_count; i++) {
		const struct jbd2_io_event *ev = &d->io_log[i];

		if (op != JBD2_IO_NONE && ev->op != op)
			continue;
		if (tracked_only && !disk_is_tracked_task_locked(d, ev->task))
			continue;
		count++;
	}
	spin_unlock_irqrestore(&d->io_lock, flags);
	return count;
}

bool jbd2_test_io_log_has(struct jbd2_test_disk *d, enum jbd2_io_op op,
			  bool match_blk, u64 blk, blk_opf_t req_flags_mask,
			  bool tracked_only)
{
	unsigned long flags;
	unsigned int i;
	bool found = false;

	spin_lock_irqsave(&d->io_lock, flags);
	for (i = 0; i < d->io_log_count; i++) {
		const struct jbd2_io_event *ev = &d->io_log[i];
		u64 last_blk;

		if (op != JBD2_IO_NONE && ev->op != op)
			continue;
		if (tracked_only && !disk_is_tracked_task_locked(d, ev->task))
			continue;
		last_blk = ev->nr_blocks ? (ev->blocknr + ev->nr_blocks - 1) :
			   ev->blocknr;
		if (match_blk && !blk_range_overlaps(ev->blocknr, last_blk, blk,
						     blk))
			continue;
		if (req_flags_mask &&
		    (ev->opf & req_flags_mask) != req_flags_mask)
			continue;
		found = true;
		break;
	}
	spin_unlock_irqrestore(&d->io_lock, flags);
	return found;
}

void jbd2_test_fault_clear(struct jbd2_test_disk *d)
{
	unsigned long flags;

	spin_lock_irqsave(&d->io_lock, flags);
	memset(d->faults, 0, sizeof(d->faults));
	spin_unlock_irqrestore(&d->io_lock, flags);
}

static int fault_add(struct jbd2_test_disk *d, enum jbd2_io_op op,
		     bool match_range, u64 start_blk, u64 end_blk,
		     int countdown, blk_status_t status)
{
	unsigned long flags;
	unsigned int i;
	int slot = -ENOSPC;

	spin_lock_irqsave(&d->io_lock, flags);
	for (i = 0; i < JBD2_TEST_MAX_FAULTS; i++) {
		if (!d->faults[i].active) {
			struct jbd2_fault_rule *r = &d->faults[i];

			r->active = true;
			r->op = op;
			r->match_range = match_range;
			r->start_blk = start_blk;
			r->end_blk = end_blk;
			r->match_any_task = (op == JBD2_IO_READ);
			r->countdown = countdown;
			r->hits = 0;
			r->status = status;
			slot = i;
			break;
		}
	}
	spin_unlock_irqrestore(&d->io_lock, flags);
	return slot;
}

int jbd2_test_fault_add_read(struct jbd2_test_disk *d, u64 start_blk,
			     u64 end_blk, blk_status_t status)
{
	/* READ rules are always sticky and keyed by block range (§3 item 11). */
	return fault_add(d, JBD2_IO_READ, true, start_blk, end_blk, 0, status);
}

int jbd2_test_fault_add_write(struct jbd2_test_disk *d, enum jbd2_io_op op,
			      bool match_range, u64 start_blk, u64 end_blk,
			      int countdown, blk_status_t status)
{
	if (WARN_ON_ONCE(op == JBD2_IO_READ))
		return -EINVAL;
	return fault_add(d, op, match_range, start_blk, end_blk, countdown,
			 status);
}

/* -------------------------------------------------------------------------
 * Pause points: bio gate & callback gate
 */

void jbd2_test_gate_arm(struct jbd2_test_disk *d, enum jbd2_io_op op,
			bool match_blk, u64 blk, blk_opf_t req_flags_mask)
{
	unsigned long flags;

	spin_lock_irqsave(&d->io_lock, flags);
	reinit_completion(&d->gate.hit);
	reinit_completion(&d->gate.release);
	d->gate.op = op;
	d->gate.match_blk = match_blk;
	d->gate.blocknr = blk;
	d->gate.req_flags_mask = req_flags_mask;
	d->gate.match_any_task = false;
	d->gate.triggered = false;
	d->gate.timed_out = false;
	d->gate.armed = true;
	spin_unlock_irqrestore(&d->io_lock, flags);
}

bool jbd2_test_gate_wait_hit(struct jbd2_test_disk *d, unsigned long timeout)
{
	return wait_for_completion_timeout(&d->gate.hit, timeout) != 0;
}

void jbd2_test_gate_release(struct jbd2_test_disk *d)
{
	unsigned long flags;

	spin_lock_irqsave(&d->io_lock, flags);
	d->gate.armed = false;
	spin_unlock_irqrestore(&d->io_lock, flags);
	complete_all(&d->gate.release);
}

void jbd2_test_cb_gate_init(struct jbd2_callback_gate *g)
{
	spin_lock_init(&g->lock);
	init_completion(&g->hit);
	init_completion(&g->release);
	g->armed = false;
	g->triggered = false;
	g->timed_out = false;
}

void jbd2_test_cb_gate_arm(struct jbd2_callback_gate *g)
{
	unsigned long flags;

	spin_lock_irqsave(&g->lock, flags);
	reinit_completion(&g->hit);
	reinit_completion(&g->release);
	g->triggered = false;
	g->timed_out = false;
	g->armed = true;
	spin_unlock_irqrestore(&g->lock, flags);
}

bool jbd2_test_cb_gate_wait_hit(struct jbd2_callback_gate *g,
				unsigned long timeout)
{
	return wait_for_completion_timeout(&g->hit, timeout) != 0;
}

void jbd2_test_cb_gate_release(struct jbd2_callback_gate *g)
{
	unsigned long flags;

	spin_lock_irqsave(&g->lock, flags);
	g->armed = false;
	spin_unlock_irqrestore(&g->lock, flags);
	complete_all(&g->release);
}

static void cb_gate_maybe_pause(struct jbd2_callback_gate *g)
{
	unsigned long flags;
	bool hit = false;

	spin_lock_irqsave(&g->lock, flags);
	if (g->armed) {
		g->armed = false;
		g->triggered = true;
		hit = true;
	}
	spin_unlock_irqrestore(&g->lock, flags);

	if (hit) {
		complete(&g->hit);
		if (!wait_for_completion_timeout(&g->release, 5 * HZ)) {
			spin_lock_irqsave(&g->lock, flags);
			g->timed_out = true;
			spin_unlock_irqrestore(&g->lock, flags);
		}
	}
}

/* -------------------------------------------------------------------------
 * Independent on-disk checksum helpers & journal superblock formatting
 */

size_t jbd2_test_tag_bytes(u32 incompat_features)
{
	size_t sz;

	if (incompat_features & JBD2_FEATURE_INCOMPAT_CSUM_V3)
		return sizeof(journal_block_tag3_t);

	sz = sizeof(journal_block_tag_t);
	if (incompat_features & JBD2_FEATURE_INCOMPAT_CSUM_V2)
		sz += sizeof(__u16);
	if (!(incompat_features & JBD2_FEATURE_INCOMPAT_64BIT))
		sz -= sizeof(__u32);
	return sz;
}

u32 jbd2_test_csum_seed(const u8 uuid[16])
{
	return crc32c(~0U, uuid, 16);
}

__be32 jbd2_test_sb_csum(const journal_superblock_t *sb)
{
	journal_superblock_t *tmp;
	u32 csum;

	tmp = kmemdup(sb, sizeof(*tmp), GFP_KERNEL);
	if (!tmp)
		return 0;
	tmp->s_checksum = 0;
	csum = crc32c(~0U, tmp, sizeof(*tmp));
	kfree(tmp);
	return cpu_to_be32(csum);
}

__be32 jbd2_test_block_tail_csum(const u8 uuid[16], const void *blk,
				 u32 blocksize)
{
	u32 seed = jbd2_test_csum_seed(uuid);
	u8 *tmp;
	struct jbd2_journal_block_tail *tail;
	u32 csum;

	tmp = kmemdup(blk, blocksize, GFP_KERNEL);
	if (!tmp)
		return 0;
	tail = (struct jbd2_journal_block_tail *)(tmp + blocksize -
						  sizeof(*tail));
	tail->t_checksum = 0;
	csum = crc32c(seed, tmp, blocksize);
	kfree(tmp);
	return cpu_to_be32(csum);
}

u32 jbd2_test_tag_csum(const u8 uuid[16], u32 tid, const void *data,
		       u32 blocksize)
{
	u32 seed = jbd2_test_csum_seed(uuid);
	__be32 seq = cpu_to_be32(tid);
	u32 csum;

	csum = crc32c(seed, &seq, sizeof(seq));
	return crc32c(csum, data, blocksize);
}

__be32 jbd2_test_commit_csum(const u8 uuid[16], const void *blk, u32 blocksize)
{
	u32 seed = jbd2_test_csum_seed(uuid);
	u8 *tmp;
	struct commit_header *h;
	u32 csum;

	tmp = kmemdup(blk, blocksize, GFP_KERNEL);
	if (!tmp)
		return 0;
	h = (struct commit_header *)tmp;
	h->h_chksum_type = 0;
	h->h_chksum_size = 0;
	h->h_chksum[0] = 0;
	csum = crc32c(seed, tmp, blocksize);
	kfree(tmp);
	return cpu_to_be32(csum);
}

static const u8 jbd2_test_default_uuid[16] = {
	0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87,
	0x98, 0xa9, 0xba, 0xcb, 0xdc, 0xed, 0xfe, 0x0f,
};

void jbd2_test_sb_params_default(struct jbd2_test_sb_params *p,
				 u32 blocksize, bool separate_disk)
{
	memset(p, 0, sizeof(*p));
	p->blocksize = blocksize;
	p->sb_blk = separate_disk ? JBD2_TEST_SEP_SB_BLK :
				    JBD2_TEST_SINGLE_SB_BLK;
	p->s_first = separate_disk ? JBD2_TEST_SEP_JFIRST :
				     JBD2_TEST_SINGLE_JFIRST;
	p->s_maxlen = separate_disk ? JBD2_TEST_SEP_JMAXLEN :
				      JBD2_TEST_SINGLE_JMAXLEN;
	p->s_sequence = 1;
	p->s_start = 0;
	p->s_head = p->s_first;
	p->h_blocktype = JBD2_SUPERBLOCK_V2;
	p->s_feature_incompat = JBD2_FEATURE_INCOMPAT_CSUM_V3;
	memcpy(p->uuid, jbd2_test_default_uuid, sizeof(p->uuid));
}

void jbd2_test_format(struct jbd2_test_disk *d,
		      const struct jbd2_test_sb_params *p)
{
	u8 *blk;
	journal_superblock_t *sb;
	u32 blocktype = p->h_blocktype ? p->h_blocktype : JBD2_SUPERBLOCK_V2;
	bool has_v2v3 = (blocktype == JBD2_SUPERBLOCK_V2) &&
			(p->s_feature_incompat &
			 (JBD2_FEATURE_INCOMPAT_CSUM_V2 |
			  JBD2_FEATURE_INCOMPAT_CSUM_V3));

	blk = kzalloc(d->blocksize, GFP_KERNEL);
	if (WARN_ON_ONCE(!blk))
		return;

	sb = (journal_superblock_t *)blk;
	sb->s_header.h_magic = cpu_to_be32(JBD2_MAGIC_NUMBER);
	sb->s_header.h_blocktype = cpu_to_be32(blocktype);
	sb->s_header.h_sequence = 0;

	sb->s_blocksize = cpu_to_be32(p->blocksize);
	sb->s_maxlen = cpu_to_be32(p->s_maxlen);
	sb->s_first = cpu_to_be32(p->s_first);
	sb->s_sequence = cpu_to_be32(p->s_sequence);
	sb->s_start = cpu_to_be32(p->s_start);
	sb->s_errno = cpu_to_be32(p->s_errno);

	if (blocktype == JBD2_SUPERBLOCK_V2) {
		sb->s_feature_compat = cpu_to_be32(p->s_feature_compat);
		sb->s_feature_incompat = cpu_to_be32(p->s_feature_incompat);
		sb->s_feature_ro_compat = cpu_to_be32(p->s_feature_ro_compat);
		memcpy(sb->s_uuid, p->uuid, sizeof(sb->s_uuid));
		sb->s_nr_users = cpu_to_be32(1);
		sb->s_num_fc_blks = cpu_to_be32(p->s_num_fc_blks);
		sb->s_head = cpu_to_be32(p->s_head);
		if (p->s_checksum_type)
			sb->s_checksum_type = p->s_checksum_type;
		else if (has_v2v3)
			sb->s_checksum_type = JBD2_CRC32C_CHKSUM;

		if (has_v2v3) {
			sb->s_checksum = jbd2_test_sb_csum(sb);
			if (p->corrupt_csum)
				sb->s_checksum ^= cpu_to_be32(0x1);
		}
	}

	jbd2_test_block_write(d, p->sb_blk, blk);
	kfree(blk);
}

/* -------------------------------------------------------------------------
 * Journal fixture lifecycle & leak-safe teardown (§4.4)
 */

int jbd2_test_default_submit_inode_data(struct jbd2_inode *jinode)
{
	loff_t start, end;

	if (jinode->i_transaction && jinode->i_transaction->t_journal &&
	    jinode->i_transaction->t_journal->j_private) {
		struct jbd2_test_fx *fx =
			jinode->i_transaction->t_journal->j_private;

		cb_gate_maybe_pause(&fx->submit_data_gate);
	}

	if (!jinode->i_vfs_inode || !jinode->i_vfs_inode->i_mapping)
		return 0;
	if (!jbd2_jinode_get_dirty_range(jinode, &start, &end))
		return 0;
	return filemap_fdatawrite_range(jinode->i_vfs_inode->i_mapping,
					start, end);
}

static void jbd2_test_default_commit_cb(journal_t *journal,
					transaction_t *txn)
{
	struct jbd2_test_fx *fx = journal->j_private;

	if (fx)
		cb_gate_maybe_pause(&fx->commit_cb_gate);
}

static bool fx_any_worker_running(struct jbd2_test_fx *fx)
{
	unsigned int i;

	for (i = 0; i < fx->nr_workers; i++) {
		if (fx->workers[i] && fx->workers[i]->active &&
		    !fx->workers[i]->joined)
			return true;
	}
	return false;
}

static void fx_try_join_workers(struct jbd2_test_fx *fx, unsigned long timeout)
{
	unsigned int i;

	for (i = 0; i < fx->nr_workers; i++) {
		struct jbd2_test_worker *w = fx->workers[i];

		if (w && w->active && !w->joined)
			jbd2_test_worker_join(w, timeout);
	}
}

static bool fx_check_pin_conditions(struct jbd2_test_fx *fx,
				    const char **reason)
{
	journal_t *j = fx->journal;
	unsigned long flags;
	bool timed_out = false;

	if (fx_any_worker_running(fx)) {
		*reason = "worker thread did not exit";
		return true;
	}

	spin_lock_irqsave(&fx->j_disk->io_lock, flags);
	timed_out |= fx->j_disk->gate.timed_out;
	spin_unlock_irqrestore(&fx->j_disk->io_lock, flags);
	if (fx->fs_disk != fx->j_disk) {
		spin_lock_irqsave(&fx->fs_disk->io_lock, flags);
		timed_out |= fx->fs_disk->gate.timed_out;
		spin_unlock_irqrestore(&fx->fs_disk->io_lock, flags);
	}
	spin_lock_irqsave(&fx->submit_data_gate.lock, flags);
	timed_out |= fx->submit_data_gate.timed_out;
	spin_unlock_irqrestore(&fx->submit_data_gate.lock, flags);
	spin_lock_irqsave(&fx->commit_cb_gate.lock, flags);
	timed_out |= fx->commit_cb_gate.timed_out;
	spin_unlock_irqrestore(&fx->commit_cb_gate.lock, flags);

	if (timed_out) {
		*reason = "pause gate timed out";
		return true;
	}

	if (!fx->journal_alive || !j)
		return false;

	read_lock(&j->j_state_lock);
	if (j->j_running_transaction &&
	    atomic_read(&j->j_running_transaction->t_updates) != 0) {
		read_unlock(&j->j_state_lock);
		*reason = "running transaction has open handles (t_updates != 0)";
		return true;
	}
	if (j->j_barrier_count != 0) {
		read_unlock(&j->j_state_lock);
		*reason = "journal updates still locked (j_barrier_count != 0)";
		return true;
	}
	read_unlock(&j->j_state_lock);

	if (mutex_is_locked(&j->j_checkpoint_mutex)) {
		*reason = "j_checkpoint_mutex still locked";
		return true;
	}

	return false;
}

static void fx_verify_no_leaks(struct jbd2_test_fx *fx)
{
	struct jbd2_test_disk *disks[2] = { fx->j_disk, fx->fs_disk };
	int i, n = (fx->fs_disk == fx->j_disk) ? 1 : 2;

	for (i = 0; i < n; i++) {
		struct jbd2_test_disk *d = disks[i];

		jbd2_test_fault_clear(d);
		sync_blockdev(d->bdev);
		invalidate_bdev(d->bdev);
		KUNIT_EXPECT_EQ_MSG(fx->test, d->bdev->bd_mapping->nrpages, 0UL,
				    "leaked cached pages/buffers on %s",
				    d->name);
	}
}

static void jbd2_test_fx_cleanup(struct jbd2_test_fx *fx)
{
	const char *pin_reason = NULL;
	unsigned int i;

	if (!fx)
		return;

	/* Step 1: release all pause points before touching the journal. */
	jbd2_test_gate_release(fx->j_disk);
	if (fx->fs_disk != fx->j_disk)
		jbd2_test_gate_release(fx->fs_disk);
	jbd2_test_cb_gate_release(&fx->submit_data_gate);
	jbd2_test_cb_gate_release(&fx->commit_cb_gate);

	/* Step 2: join workers with a bounded wait. */
	fx_try_join_workers(fx, 2 * HZ);

	/* Step 3 & 4: check pin conditions; abort (if safe) and retry once. */
	if (fx_check_pin_conditions(fx, &pin_reason)) {
		KUNIT_FAIL(fx->test, "jbd2 teardown pin condition: %s",
			   pin_reason);
		if (fx->journal_alive && fx->journal &&
		    fx->journal->j_sb_buffer)
			jbd2_journal_abort(fx->journal, -EIO);
		fx_try_join_workers(fx, 2 * HZ);
		if (fx_check_pin_conditions(fx, &pin_reason)) {
			fx->pinned = true;
			fx->j_disk->pinned = true;
			fx->fs_disk->pinned = true;
			if (fx->anon_sb)
				fx->anon_sb->pinned = true;
			__module_get(THIS_MODULE);
			return;
		}
	}

	/* Free joined worker structs (workers have already exited). */
	for (i = 0; i < fx->nr_workers; i++) {
		kfree(fx->workers[i]);
		fx->workers[i] = NULL;
	}
	fx->nr_workers = 0;

	/* Step 5: destroy live journal cleanly. */
	if (fx->journal_alive && fx->journal) {
		jbd2_journal_destroy(fx->journal);
		fx->journal_alive = false;
		fx->journal = NULL;
	}
	disk_clear_journal_task(fx->j_disk, fx->journal_task);
	if (fx->fs_disk != fx->j_disk)
		disk_clear_journal_task(fx->fs_disk, fx->journal_task);
	fx->journal_task = NULL;

	/*
	 * Free fixture-owned allocations (worker args, jbd2_inode, triggers,
	 * callback state) only after jbd2_journal_destroy() finishes committing
	 * and stops kjournald2.
	 */
	for (i = 0; i < fx->nr_allocs; i++) {
		kfree(fx->allocs[i]);
		fx->allocs[i] = NULL;
	}
	fx->nr_allocs = 0;

	/* Leak post-condition on clean teardown (§4.4). */
	if (!fx->skip_leak_check)
		fx_verify_no_leaks(fx);

	kfree(fx);
}

KUNIT_DEFINE_ACTION_WRAPPER(jbd2_test_fx_cleanup_action,
			    jbd2_test_fx_cleanup, struct jbd2_test_fx *);

struct jbd2_test_fx *jbd2_test_fx_create_with_disks(struct kunit *test,
						    struct jbd2_test_disk *j_disk,
						    struct jbd2_test_disk *fs_disk,
						    u64 j_start, u64 j_len)
{
	struct jbd2_test_fx *fx;
	int ret;

	/* Raw kzalloc so leak-safe pinning preserves fx if teardown skips. */
	fx = kzalloc_obj(*fx);
	KUNIT_ASSERT_NOT_NULL(test, fx);
	fx->test = test;
	fx->j_disk = j_disk;
	fx->fs_disk = fs_disk;
	fx->blocksize = j_disk->blocksize;
	fx->j_start = j_start;
	fx->j_len = j_len;
	jbd2_test_cb_gate_init(&fx->submit_data_gate);
	jbd2_test_cb_gate_init(&fx->commit_cb_gate);

	ret = kunit_add_action_or_reset(test, jbd2_test_fx_cleanup_action, fx);
	KUNIT_ASSERT_EQ(test, ret, 0);
	return fx;
}

struct jbd2_test_fx *jbd2_test_fx_create(struct kunit *test, u32 blocksize,
					 bool separate_disk,
					 unsigned int j_disk_flags,
					 unsigned int fs_disk_flags)
{
	struct jbd2_test_disk *j_disk, *fs_disk;
	u64 j_start, j_len;

	if (separate_disk) {
		fs_disk = jbd2_test_disk_create(test, blocksize,
						JBD2_TEST_DEFAULT_DISK_BLOCKS,
						fs_disk_flags);
		j_disk = jbd2_test_disk_create(test, blocksize,
					       JBD2_TEST_DEFAULT_DISK_BLOCKS,
					       j_disk_flags);
		j_start = JBD2_TEST_SEP_SB_BLK;
		j_len = JBD2_TEST_SEP_JMAXLEN;
	} else {
		j_disk = jbd2_test_disk_create(test, blocksize,
					       JBD2_TEST_DEFAULT_DISK_BLOCKS,
					       j_disk_flags | fs_disk_flags);
		fs_disk = j_disk;
		j_start = JBD2_TEST_SINGLE_SB_BLK;
		j_len = JBD2_TEST_SINGLE_JMAXLEN;
	}

	return jbd2_test_fx_create_with_disks(test, j_disk, fs_disk,
					      j_start, j_len);
}

static void fx_attach_journal(struct jbd2_test_fx *fx, journal_t *j)
{
	fx->journal = j;
	fx->journal_alive = true;
	j->j_private = fx;
	j->j_commit_interval = 3600 * HZ;
	j->j_submit_inode_data_buffers = jbd2_test_default_submit_inode_data;
	j->j_finish_inode_data_buffers = jbd2_journal_finish_inode_data_buffers;
	j->j_commit_callback = jbd2_test_default_commit_cb;
}

int jbd2_test_open(struct jbd2_test_fx *fx)
{
	journal_t *j;

	j = jbd2_journal_init_dev(fx->j_disk->bdev, fx->fs_disk->bdev,
				  fx->j_start, fx->j_len, fx->blocksize);
	if (IS_ERR(j))
		return PTR_ERR(j);

	fx_attach_journal(fx, j);
	return 0;
}

int jbd2_test_open_inode(struct jbd2_test_fx *fx, struct inode *inode)
{
	journal_t *j;

	j = jbd2_journal_init_inode(inode);
	if (IS_ERR(j))
		return PTR_ERR(j);

	/* Balance jbd2_journal_destroy()'s iput(journal->j_inode). */
	ihold(inode);
	fx_attach_journal(fx, j);
	return 0;
}

int jbd2_test_load(struct jbd2_test_fx *fx)
{
	int err = jbd2_journal_load(fx->journal);

	if (!err) {
		struct task_struct *t = READ_ONCE(fx->journal->j_task);

		fx->journal_task = t;
		disk_set_journal_task(fx->j_disk, t);
		if (fx->fs_disk != fx->j_disk)
			disk_set_journal_task(fx->fs_disk, t);
	}
	return err;
}

int jbd2_test_close(struct jbd2_test_fx *fx)
{
	int err;

	if (!fx->journal_alive || !fx->journal)
		return 0;

	err = jbd2_journal_destroy(fx->journal);
	fx->journal_alive = false;
	fx->journal = NULL;
	disk_clear_journal_task(fx->j_disk, fx->journal_task);
	if (fx->fs_disk != fx->j_disk)
		disk_clear_journal_task(fx->fs_disk, fx->journal_task);
	fx->journal_task = NULL;
	return err;
}

static bool journal_commit_idle(journal_t *j)
{
	bool idle;

	read_lock(&j->j_state_lock);
	idle = !(j->j_flags & JBD2_FULL_COMMIT_ONGOING);
	read_unlock(&j->j_state_lock);
	return idle;
}

bool jbd2_test_wait_commit_idle(journal_t *j, unsigned long timeout)
{
	return wait_event_timeout(j->j_fc_wait, journal_commit_idle(j),
				  timeout) > 0;
}

void *jbd2_test_fx_zalloc(struct jbd2_test_fx *fx, size_t size)
{
	void *p;

	KUNIT_ASSERT_LT(fx->test, fx->nr_allocs, JBD2_TEST_MAX_ALLOCS);
	/* Raw kzalloc: freed by fx cleanup on clean path only (leak-safe on pin). */
	p = kzalloc(size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(fx->test, p);
	fx->allocs[fx->nr_allocs++] = p;
	return p;
}

int jbd2_test_journal_block(struct jbd2_test_fx *fx, u64 blk, u8 fill)
{
	handle_t *handle;
	struct buffer_head *bh;
	int err, stop_err;

	handle = jbd2_journal_start(fx->journal, 1);
	if (IS_ERR(handle))
		return PTR_ERR(handle);

	bh = __getblk(fx->fs_disk->bdev, blk, fx->blocksize);
	if (!bh) {
		jbd2_journal_stop(handle);
		return -ENOMEM;
	}

	err = jbd2_journal_get_write_access(handle, bh);
	if (err) {
		brelse(bh);
		jbd2_journal_stop(handle);
		return err;
	}

	memset(bh->b_data, fill, fx->blocksize);
	set_buffer_uptodate(bh);
	err = jbd2_journal_dirty_metadata(handle, bh);
	brelse(bh);
	stop_err = jbd2_journal_stop(handle);
	return err ? err : stop_err;
}

/* -------------------------------------------------------------------------
 * Crash simulation: snapshot/restore (dense disks only, §4.5)
 */

static void jbd2_test_vfree(void *ptr)
{
	vfree(ptr);
}

u8 *jbd2_test_snapshot(struct kunit *test, struct jbd2_test_disk *d)
{
	size_t sz = d->nr_blocks << d->blkbits;
	u8 *snap;
	int ret;

	KUNIT_ASSERT_FALSE_MSG(test, !!(d->flags & JBD2_TEST_DISK_SPARSE),
			       "snapshot is supported for dense disks only");
	snap = vmalloc(sz);
	KUNIT_ASSERT_NOT_NULL(test, snap);
	ret = kunit_add_action_or_reset(test, jbd2_test_vfree, snap);
	KUNIT_ASSERT_EQ(test, ret, 0);
	memcpy(snap, d->data, sz);
	return snap;
}

void jbd2_test_restore(struct kunit *test, struct jbd2_test_disk *d,
		       const u8 *snap)
{
	size_t sz = d->nr_blocks << d->blkbits;

	KUNIT_ASSERT_FALSE_MSG(test, !!(d->flags & JBD2_TEST_DISK_SPARSE),
			       "restore is supported for dense disks only");
	sync_blockdev(d->bdev);
	invalidate_bdev(d->bdev);
	KUNIT_ASSERT_EQ_MSG(test, d->bdev->bd_mapping->nrpages, 0UL,
			    "page cache not empty before restoring %s",
			    d->name);
	memcpy(d->data, snap, sz);
}

int jbd2_test_crash_and_reopen(struct jbd2_test_fx *fx,
			       const u8 *j_snap, const u8 *fs_snap)
{
	int err;

	err = jbd2_test_close(fx);
	if (err)
		return err;

	jbd2_test_fault_clear(fx->j_disk);
	jbd2_test_restore(fx->test, fx->j_disk, j_snap);
	if (fx->fs_disk != fx->j_disk && fs_snap) {
		jbd2_test_fault_clear(fx->fs_disk);
		jbd2_test_restore(fx->test, fx->fs_disk, fs_snap);
	}

	err = jbd2_test_open(fx);
	if (err)
		return err;
	return jbd2_test_load(fx);
}

/* -------------------------------------------------------------------------
 * Journal Image Builder (§4.3)
 */

void jbd2_img_write_descriptor(struct jbd2_test_disk *d, u64 blk, u32 tid,
			       u32 incompat_features, const u8 uuid[16],
			       const struct jbd2_img_tag *tags,
			       unsigned int nr_tags, bool corrupt_csum)
{
	u8 *buf;
	journal_header_t *hdr;
	size_t tag_bytes = jbd2_test_tag_bytes(incompat_features);
	bool csum_v3 = !!(incompat_features & JBD2_FEATURE_INCOMPAT_CSUM_V3);
	bool csum_v2 = !!(incompat_features & JBD2_FEATURE_INCOMPAT_CSUM_V2);
	bool is_64bit = !!(incompat_features & JBD2_FEATURE_INCOMPAT_64BIT);
	u8 *p;
	unsigned int i;

	buf = kzalloc(d->blocksize, GFP_KERNEL);
	if (WARN_ON_ONCE(!buf))
		return;

	hdr = (journal_header_t *)buf;
	hdr->h_magic = cpu_to_be32(JBD2_MAGIC_NUMBER);
	hdr->h_blocktype = cpu_to_be32(JBD2_DESCRIPTOR_BLOCK);
	hdr->h_sequence = cpu_to_be32(tid);

	p = buf + sizeof(*hdr);
	for (i = 0; i < nr_tags; i++) {
		u32 tflags = tags[i].flags;
		u32 tcsum = 0;

		if (i > 0 && !(tflags & JBD2_FLAG_SAME_UUID))
			tflags |= JBD2_FLAG_SAME_UUID;
		if (i == nr_tags - 1)
			tflags |= JBD2_FLAG_LAST_TAG;

		if ((csum_v2 || csum_v3) && tags[i].data)
			tcsum = jbd2_test_tag_csum(uuid, tid, tags[i].data,
						   d->blocksize);

		if (csum_v3) {
			journal_block_tag3_t *t3 = (journal_block_tag3_t *)p;

			t3->t_blocknr = cpu_to_be32(lower_32_bits(tags[i].blocknr));
			t3->t_flags = cpu_to_be32(tflags);
			t3->t_blocknr_high = cpu_to_be32(upper_32_bits(tags[i].blocknr));
			t3->t_checksum = cpu_to_be32(tcsum);
		} else {
			journal_block_tag_t *t = (journal_block_tag_t *)p;

			t->t_blocknr = cpu_to_be32(lower_32_bits(tags[i].blocknr));
			t->t_checksum = cpu_to_be16((u16)tcsum);
			t->t_flags = cpu_to_be16((u16)tflags);
			if (is_64bit)
				t->t_blocknr_high =
					cpu_to_be32(upper_32_bits(tags[i].blocknr));
		}

		p += tag_bytes;
		if (!(tflags & JBD2_FLAG_SAME_UUID)) {
			memcpy(p, uuid, 16);
			p += 16;
		}
	}

	if (csum_v2 || csum_v3) {
		struct jbd2_journal_block_tail *tail;

		tail = (struct jbd2_journal_block_tail *)(buf + d->blocksize -
							  sizeof(*tail));
		tail->t_checksum = jbd2_test_block_tail_csum(uuid, buf,
							     d->blocksize);
		if (corrupt_csum)
			tail->t_checksum ^= cpu_to_be32(0x1);
	}

	jbd2_test_block_write(d, blk, buf);
	kfree(buf);
}

void jbd2_img_write_data(struct jbd2_test_disk *d, u64 blk, const void *data,
			 size_t len)
{
	u8 *buf;

	buf = kzalloc(d->blocksize, GFP_KERNEL);
	if (WARN_ON_ONCE(!buf))
		return;
	memcpy(buf, data, min_t(size_t, len, d->blocksize));
	jbd2_test_block_write(d, blk, buf);
	kfree(buf);
}

void jbd2_img_write_revoke(struct jbd2_test_disk *d, u64 blk, u32 tid,
			   u32 incompat_features, const u8 uuid[16],
			   const u64 *blks, unsigned int nr_blks,
			   int rcount_override, bool corrupt_csum)
{
	u8 *buf;
	jbd2_journal_revoke_header_t *rh;
	bool is_64bit = !!(incompat_features & JBD2_FEATURE_INCOMPAT_64BIT);
	bool has_csum = !!(incompat_features &
			   (JBD2_FEATURE_INCOMPAT_CSUM_V2 |
			    JBD2_FEATURE_INCOMPAT_CSUM_V3));
	size_t rec_sz = is_64bit ? 8 : 4;
	size_t off = sizeof(*rh);
	unsigned int i;

	buf = kzalloc(d->blocksize, GFP_KERNEL);
	if (WARN_ON_ONCE(!buf))
		return;

	rh = (jbd2_journal_revoke_header_t *)buf;
	rh->r_header.h_magic = cpu_to_be32(JBD2_MAGIC_NUMBER);
	rh->r_header.h_blocktype = cpu_to_be32(JBD2_REVOKE_BLOCK);
	rh->r_header.h_sequence = cpu_to_be32(tid);

	for (i = 0; i < nr_blks && off + rec_sz <= d->blocksize; i++) {
		if (is_64bit) {
			__be64 val = cpu_to_be64(blks[i]);

			memcpy(buf + off, &val, sizeof(val));
		} else {
			__be32 val = cpu_to_be32(lower_32_bits(blks[i]));

			memcpy(buf + off, &val, sizeof(val));
		}
		off += rec_sz;
	}

	rh->r_count = cpu_to_be32(rcount_override >= 0 ? (u32)rcount_override :
				  (u32)off);

	if (has_csum) {
		struct jbd2_journal_block_tail *tail;

		tail = (struct jbd2_journal_block_tail *)(buf + d->blocksize -
							  sizeof(*tail));
		tail->t_checksum = jbd2_test_block_tail_csum(uuid, buf,
							     d->blocksize);
		if (corrupt_csum)
			tail->t_checksum ^= cpu_to_be32(0x1);
	}

	jbd2_test_block_write(d, blk, buf);
	kfree(buf);
}

void jbd2_img_write_commit(struct jbd2_test_disk *d, u64 blk, u32 tid,
			   u32 compat_features, u32 incompat_features,
			   const u8 uuid[16], u64 sec, u32 nsec, u32 v1_crc32,
			   bool partial_tail_garbage, bool corrupt_csum)
{
	u8 *buf;
	struct commit_header *h;
	bool has_v2v3 = !!(incompat_features &
			   (JBD2_FEATURE_INCOMPAT_CSUM_V2 |
			    JBD2_FEATURE_INCOMPAT_CSUM_V3));
	bool has_v1 = !!(compat_features & JBD2_FEATURE_COMPAT_CHECKSUM);

	buf = kzalloc(d->blocksize, GFP_KERNEL);
	if (WARN_ON_ONCE(!buf))
		return;

	h = (struct commit_header *)buf;
	h->h_magic = cpu_to_be32(JBD2_MAGIC_NUMBER);
	h->h_blocktype = cpu_to_be32(JBD2_COMMIT_BLOCK);
	h->h_sequence = cpu_to_be32(tid);
	h->h_commit_sec = cpu_to_be64(sec);
	h->h_commit_nsec = cpu_to_be32(nsec);

	if (has_v2v3) {
		h->h_chksum[0] = jbd2_test_commit_csum(uuid, buf, d->blocksize);
		if (corrupt_csum)
			h->h_chksum[0] ^= cpu_to_be32(0x1);
		if (partial_tail_garbage && d->blocksize > sizeof(*h))
			memset(buf + sizeof(*h), 0xa5,
			       d->blocksize - sizeof(*h));
	} else if (has_v1) {
		h->h_chksum_type = JBD2_CRC32_CHKSUM;
		h->h_chksum_size = JBD2_CRC32_CHKSUM_SIZE;
		h->h_chksum[0] = cpu_to_be32(corrupt_csum ?
					     (v1_crc32 ^ 0x1) : v1_crc32);
	}

	jbd2_test_block_write(d, blk, buf);
	kfree(buf);
}

void jbd2_img_write_fc_block(struct jbd2_test_disk *d, u64 blk,
			     const void *data, size_t len)
{
	jbd2_img_write_data(d, blk, data, len);
}

/* -------------------------------------------------------------------------
 * Per-pass recovery j_bmap remap/counting hook (§4.3)
 */

static int jbd2_test_bmap_remap_cb(journal_t *journal, sector_t *block)
{
	struct jbd2_test_fx *fx = journal->j_private;
	struct jbd2_test_bmap_remap *r;
	unsigned long flags;
	u64 logical = *block;
	unsigned int occ = 0;
	unsigned int i;
	int err = 0;

	if (!fx || !fx->bmap_remap)
		return 0;
	r = fx->bmap_remap;

	spin_lock_irqsave(&r->lock, flags);
	r->total_calls++;
	if (r->max_calls && r->total_calls > r->max_calls) {
		spin_unlock_irqrestore(&r->lock, flags);
		return -EIO;
	}
	for (i = 0; i < r->log_count; i++) {
		if (r->log[i] == logical)
			occ++;
	}
	occ++;
	if (r->log_count < JBD2_TEST_MAX_BMAP_LOG)
		r->log[r->log_count++] = logical;

	for (i = 0; i < r->nr_rules; i++) {
		struct jbd2_test_bmap_rule *rule = &r->rules[i];

		if (rule->active && rule->logical_blk == logical &&
		    rule->occurrence == occ) {
			if (rule->err)
				err = rule->err;
			else
				*block = rule->target_blk;
			break;
		}
	}
	spin_unlock_irqrestore(&r->lock, flags);
	return err;
}

void jbd2_test_bmap_remap_init(struct jbd2_test_bmap_remap *r,
			       unsigned int max_calls)
{
	memset(r, 0, sizeof(*r));
	spin_lock_init(&r->lock);
	r->max_calls = max_calls;
}

void jbd2_test_bmap_remap_add(struct jbd2_test_bmap_remap *r, u64 logical_blk,
			      unsigned int occurrence, u64 target_blk, int err)
{
	unsigned long flags;

	spin_lock_irqsave(&r->lock, flags);
	if (r->nr_rules < JBD2_TEST_MAX_BMAP_REMAPS) {
		struct jbd2_test_bmap_rule *rule = &r->rules[r->nr_rules++];

		rule->active = true;
		rule->logical_blk = logical_blk;
		rule->occurrence = occurrence;
		rule->target_blk = target_blk;
		rule->err = err;
	}
	spin_unlock_irqrestore(&r->lock, flags);
}

void jbd2_test_bmap_remap_install(struct jbd2_test_fx *fx,
				  struct jbd2_test_bmap_remap *r)
{
	fx->bmap_remap = r;
	fx->journal->j_bmap = jbd2_test_bmap_remap_cb;
}

/* -------------------------------------------------------------------------
 * Second-thread worker helper (§4.6)
 */

static int jbd2_test_worker_main(void *data)
{
	struct jbd2_test_worker *w = data;

	complete(&w->started);
	w->ret = w->fn(w->arg);
	kthread_complete_and_exit(&w->done, 0);
}

struct jbd2_test_worker *jbd2_test_worker_start(struct kunit *test,
						struct jbd2_test_fx *fx,
						int (*fn)(void *arg),
						void *arg)
{
	struct jbd2_test_worker *w;
	struct task_struct *t;

	KUNIT_ASSERT_LT(test, fx->nr_workers, JBD2_TEST_MAX_WORKERS);

	/* Raw kzalloc: freed by fx cleanup only once joined (leak-safe). */
	w = kzalloc_obj(*w);
	KUNIT_ASSERT_NOT_NULL(test, w);
	w->test = test;
	w->fx = fx;
	w->fn = fn;
	w->arg = arg;
	init_completion(&w->started);
	init_completion(&w->done);

	t = kthread_create(jbd2_test_worker_main, w, "jbd2_kunit_w%u",
			   fx->nr_workers);
	if (IS_ERR(t)) {
		kfree(w);
		KUNIT_FAIL_AND_ABORT(test, "kthread_create failed: %ld",
				     PTR_ERR(t));
	}
	w->task = t;
	w->active = true;
	fx->workers[fx->nr_workers++] = w;

	jbd2_test_disk_track_task(fx->j_disk, t);
	if (fx->fs_disk != fx->j_disk)
		jbd2_test_disk_track_task(fx->fs_disk, t);

	wake_up_process(t);
	KUNIT_ASSERT_NE_MSG(test,
			    wait_for_completion_timeout(&w->started, 2 * HZ),
			    0UL, "worker thread did not start");
	return w;
}

bool jbd2_test_worker_wait_wq(struct jbd2_test_worker *w,
			      wait_queue_head_t *wq, unsigned long timeout)
{
	unsigned long deadline = jiffies + timeout;

	while (time_before(jiffies, deadline)) {
		if (wq_has_sleeper(wq))
			return !completion_done(&w->done);
		if (completion_done(&w->done))
			return false;
		cond_resched();
		schedule_timeout_uninterruptible(1);
	}
	return wq_has_sleeper(wq) && !completion_done(&w->done);
}

bool jbd2_test_worker_join(struct jbd2_test_worker *w, unsigned long timeout)
{
	if (!w || !w->active)
		return true;
	if (w->joined)
		return true;
	if (!wait_for_completion_timeout(&w->done, timeout))
		return false;
	complete_all(&w->done);
	w->joined = true;
	return true;
}

/* -------------------------------------------------------------------------
 * Anonymous superblock fixture for inode journals & file-mapping folios (§4.7)
 */

static void jbd2_test_evict_inode(struct inode *inode)
{
	truncate_inode_pages_final(&inode->i_data);
	clear_inode(inode);
}

static const struct super_operations jbd2_test_sops = {
	.evict_inode	= jbd2_test_evict_inode,
};

struct jbd2_test_sb_init {
	struct jbd2_test_anon_sb *asb;
	struct jbd2_test_disk *disk;
};

static int jbd2_test_fill_super(struct super_block *sb, struct fs_context *fc)
{
	struct jbd2_test_sb_init *init = fc->fs_private;
	struct backing_dev_info *bdi;
	struct inode *root;

	bdi = bdi_alloc(NUMA_NO_NODE);
	if (!bdi)
		return -ENOMEM;

	/*
	 * Use an unregistered writeback-capable BDI so filemap_fdatawrite_range()
	 * invokes a_ops->writepages synchronously while background flushers
	 * remain disabled; generic_shutdown_super() calls bdi_put().
	 */
	sb->s_maxbytes = MAX_LFS_FILESIZE;
	sb->s_bdi = bdi;
	sb->s_bdev = init->disk->bdev;
	sb->s_blocksize = init->disk->blocksize;
	sb->s_blocksize_bits = init->disk->blkbits;
	sb->s_op = &jbd2_test_sops;
	sb->s_fs_info = init->asb;

	root = new_inode(sb);
	if (!root)
		return -ENOMEM;
	root->i_ino = 1;
	root->i_mode = S_IFDIR | 0755;
	simple_inode_init_ts(root);
	sb->s_root = d_make_root(root);
	if (!sb->s_root)
		return -ENOMEM;

	return 0;
}

static int jbd2_test_get_tree(struct fs_context *fc)
{
	return get_tree_nodev(fc, jbd2_test_fill_super);
}

static const struct fs_context_operations jbd2_test_fc_ops = {
	.get_tree	= jbd2_test_get_tree,
};

static int jbd2_test_init_fs_context(struct fs_context *fc)
{
	fc->ops = &jbd2_test_fc_ops;
	fc->sb_flags |= SB_NOUSER;
	fc->s_iflags |= SB_I_NOEXEC | SB_I_NODEV;
	return 0;
}

static struct file_system_type jbd2_test_fs_type = {
	.owner			= THIS_MODULE,
	.name			= "jbd2_kunit_test",
	.init_fs_context	= jbd2_test_init_fs_context,
	.kill_sb		= kill_anon_super,
};

static sector_t jbd2_test_inode_bmap(struct address_space *mapping,
				     sector_t block)
{
	struct jbd2_test_anon_sb *asb = mapping->host->i_sb->s_fs_info;
	const struct jbd2_test_inode_map *m = &asb->bmap_cfg;

	if (block == m->hole_lblk)
		return 0;
	if (m->split_extents && block >= m->split_at)
		return m->second_phys_base + (block - m->split_at);
	return m->phys_base + block;
}

static const struct address_space_operations jbd2_test_journal_aops = {
	.bmap	= jbd2_test_inode_bmap,
};

static const struct address_space_operations jbd2_test_nobmap_aops = {
};

static int jbd2_test_data_writepages(struct address_space *mapping,
				     struct writeback_control *wbc)
{
	struct jbd2_test_anon_sb *asb = mapping->host->i_sb->s_fs_info;
	unsigned long flags;
	int err;

	spin_lock_irqsave(&asb->wp_rec.lock, flags);
	asb->wp_rec.calls++;
	asb->wp_rec.last_start = wbc->range_start;
	asb->wp_rec.last_end = wbc->range_end;
	err = asb->wp_rec.inject_err;
	spin_unlock_irqrestore(&asb->wp_rec.lock, flags);

	if (err)
		mapping_set_error(mapping, err);
	return err;
}

static const struct address_space_operations jbd2_test_data_aops = {
	.dirty_folio	= block_dirty_folio,
	.writepages	= jbd2_test_data_writepages,
};

static void jbd2_test_anon_sb_destroy(struct jbd2_test_anon_sb *asb)
{
	unsigned int i;

	if (!asb || asb->pinned)
		return;

	for (i = 0; i < asb->nr_inodes; i++) {
		if (asb->inodes[i]) {
			iput(asb->inodes[i]);
			asb->inodes[i] = NULL;
		}
	}
	if (asb->mnt) {
		kern_unmount(asb->mnt);
		asb->mnt = NULL;
		asb->sb = NULL;
	}
	rcu_barrier();
	kfree(asb);
}

KUNIT_DEFINE_ACTION_WRAPPER(jbd2_test_anon_sb_destroy_action,
			    jbd2_test_anon_sb_destroy,
			    struct jbd2_test_anon_sb *);

struct jbd2_test_anon_sb *jbd2_test_anon_sb_create(struct kunit *test,
						   struct jbd2_test_disk *d)
{
	struct jbd2_test_anon_sb *asb;
	struct jbd2_test_sb_init init;
	struct fs_context *fc;
	struct vfsmount *mnt;
	int ret;

	asb = kzalloc_obj(*asb);
	KUNIT_ASSERT_NOT_NULL(test, asb);
	asb->bmap_cfg.phys_base = JBD2_TEST_SINGLE_SB_BLK;
	asb->bmap_cfg.hole_lblk = ~0ULL;
	spin_lock_init(&asb->wp_rec.lock);

	init.asb = asb;
	init.disk = d;

	/*
	 * SB_KERNMOUNT sets MNT_INTERNAL so kern_unmount() from KUnit's
	 * kthread tears the superblock down synchronously.
	 */
	fc = fs_context_for_mount(&jbd2_test_fs_type, SB_KERNMOUNT);
	if (IS_ERR(fc)) {
		kfree(asb);
		KUNIT_FAIL_AND_ABORT(test, "fs_context_for_mount failed: %ld",
				     PTR_ERR(fc));
	}
	fc->fs_private = &init;
	mnt = fc_mount_longterm(fc);
	fc->fs_private = NULL;
	put_fs_context(fc);
	if (IS_ERR(mnt)) {
		kfree(asb);
		KUNIT_FAIL_AND_ABORT(test, "fc_mount_longterm failed: %ld",
				     PTR_ERR(mnt));
	}

	asb->mnt = mnt;
	asb->sb = mnt->mnt_sb;

	ret = kunit_add_action_or_reset(test, jbd2_test_anon_sb_destroy_action,
					asb);
	KUNIT_ASSERT_EQ(test, ret, 0);
	return asb;
}

static struct inode *anon_sb_new_inode(struct kunit *test,
				       struct jbd2_test_anon_sb *asb,
				       loff_t size,
				       const struct address_space_operations *aops)
{
	struct inode *inode;

	KUNIT_ASSERT_LT(test, asb->nr_inodes, JBD2_TEST_MAX_INODES);
	inode = new_inode(asb->sb);
	KUNIT_ASSERT_NOT_NULL(test, inode);
	inode->i_ino = 100 + asb->nr_inodes;
	inode->i_mode = S_IFREG | 0600;
	inode->i_size = size;
	inode->i_mapping->a_ops = aops;
	asb->inodes[asb->nr_inodes++] = inode;
	return inode;
}

struct inode *jbd2_test_create_journal_inode(struct kunit *test,
					     struct jbd2_test_anon_sb *asb,
					     u64 nr_blocks, bool has_bmap)
{
	loff_t size = (loff_t)nr_blocks << asb->sb->s_blocksize_bits;

	return anon_sb_new_inode(test, asb, size,
				 has_bmap ? &jbd2_test_journal_aops :
					    &jbd2_test_nobmap_aops);
}

struct inode *jbd2_test_create_data_inode(struct kunit *test,
					  struct jbd2_test_anon_sb *asb,
					  loff_t size)
{
	return anon_sb_new_inode(test, asb, size, &jbd2_test_data_aops);
}

struct folio *jbd2_test_folio_create(struct kunit *test, struct inode *inode,
				     pgoff_t index, u64 base_blk, u32 blocksize,
				     struct block_device *bdev)
{
	struct folio *folio;
	struct buffer_head *head, *bh;
	u64 blk = base_blk;

	folio = __filemap_get_folio(inode->i_mapping, index,
				    FGP_CREAT | FGP_LOCK, GFP_KERNEL);
	KUNIT_ASSERT_FALSE(test, IS_ERR(folio));

	head = folio_buffers(folio);
	if (!head) {
		create_empty_buffers(folio, blocksize, 0);
		head = folio_buffers(folio);
	}
	if (!head) {
		folio_unlock(folio);
		folio_put(folio);
		KUNIT_FAIL_AND_ABORT(test, "create_empty_buffers failed");
	}

	bh = head;
	do {
		bh->b_bdev = bdev;
		bh->b_blocknr = blk++;
		set_buffer_mapped(bh);
		set_buffer_uptodate(bh);
		bh = bh->b_this_page;
	} while (bh != head);

	folio_mark_uptodate(folio);
	return folio;
}

/* -------------------------------------------------------------------------
 * Private procfs reader (§5)
 */

ssize_t jbd2_test_read_proc_info(struct kunit *test, const char *devname,
				 char *buf, size_t len)
{
#if IS_ENABLED(CONFIG_PROC_FS)
	struct file_system_type *fs_type;
	struct vfsmount *mnt;
	struct file *filp;
	struct kiocb kiocb;
	struct kvec kvec;
	struct iov_iter iter;
	char relpath[128];
	ssize_t n;

	fs_type = get_fs_type("proc");
	KUNIT_ASSERT_NOT_NULL(test, fs_type);

	mnt = kern_mount(fs_type);
	module_put(fs_type->owner);
	KUNIT_ASSERT_FALSE(test, IS_ERR(mnt));

	snprintf(relpath, sizeof(relpath), "fs/jbd2/%s/info", devname);
	filp = file_open_root_mnt(mnt, relpath, O_RDONLY, 0);
	if (IS_ERR(filp)) {
		kern_unmount(mnt);
		return PTR_ERR(filp);
	}

	/*
	 * jbd2_info_proc_ops uses .proc_read = seq_read (no .proc_read_iter),
	 * so kernel_read() returns -EINVAL. Drive seq_read_iter() directly on
	 * the opened proc seq_file instead.
	 */
	init_sync_kiocb(&kiocb, filp);
	kvec.iov_base = buf;
	kvec.iov_len = len - 1;
	iov_iter_kvec(&iter, ITER_DEST, &kvec, 1, len - 1);
	n = seq_read_iter(&kiocb, &iter);
	if (n >= 0)
		buf[n] = '\0';

	fput(filp);
	flush_delayed_fput();
	kern_unmount(mnt);
	return n;
#else
	kunit_skip(test, "CONFIG_PROC_FS is disabled");
	return 0;
#endif
}
