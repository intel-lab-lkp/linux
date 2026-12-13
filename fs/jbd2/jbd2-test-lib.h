/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Shared KUnit test fixture API for fs/jbd2.
 *
 * Included only by jbd2-test-lib.c and the jbd2 test source files; production
 * fs/jbd2 files must include jbd2-test.h instead.
 */
#ifndef _JBD2_TEST_LIB_H
#define _JBD2_TEST_LIB_H

#include <kunit/test.h>
#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/completion.h>
#include <linux/fs.h>
#include <linux/jbd2.h>
#include <linux/rbtree.h>
#include <linux/spinlock.h>
#include <linux/types.h>

/* Default single-disk layout: FS area [0, 64), SB at 64, log [65, 2048). */
#define JBD2_TEST_DEFAULT_BLKSIZE	1024U
#define JBD2_TEST_DEFAULT_DISK_BLOCKS	2048ULL
#define JBD2_TEST_SINGLE_FS_BLOCKS	64ULL
#define JBD2_TEST_SINGLE_SB_BLK		64ULL
#define JBD2_TEST_SINGLE_JFIRST		65U
#define JBD2_TEST_SINGLE_JMAXLEN	2048U

/* Default separate-journal disk layout: SB at 0, log [1, 2048). */
#define JBD2_TEST_SEP_SB_BLK		0ULL
#define JBD2_TEST_SEP_JFIRST		1U
#define JBD2_TEST_SEP_JMAXLEN		2048U

/* Sparse disk virtual capacity: 16 TiB (1ULL << 35 sectors = 1ULL << 34 1K blks). */
#define JBD2_TEST_SPARSE_SECTORS	(1ULL << 35)
#define JBD2_TEST_SPARSE_HIGH_BLK	0x10000002aULL

/* Disk creation flags. */
#define JBD2_TEST_DISK_SPARSE		BIT(0)
#define JBD2_TEST_DISK_DISCARD		BIT(1)
#define JBD2_TEST_DISK_DISCARD_POISON	BIT(2)
#define JBD2_TEST_DISK_SLASH_NAME	BIT(3)

#define JBD2_TEST_IO_LOG_CAP		2048U
#define JBD2_TEST_MAX_FAULTS		16U
#define JBD2_TEST_MAX_TRACKED_TASKS	16U
#define JBD2_TEST_MAX_WORKERS		8U
#define JBD2_TEST_MAX_ALLOCS		16U
#define JBD2_TEST_MAX_INODES		16U
#define JBD2_TEST_MAX_BMAP_LOG		256U
#define JBD2_TEST_MAX_BMAP_REMAPS	8U
#define JBD2_TEST_DISCARD_POISON_BYTE	0xdd

/*
 * Known-bug gating (§4.9): test cases for unfixed defects compile cleanly and
 * skip unless jbd2_test.run_known_bugs=1 is passed.
 */
extern bool jbd2_test_run_known_bugs;

#define jbd2_test_known_bug(test, desc) do {				\
	if (!jbd2_test_run_known_bugs)					\
		kunit_skip((test), "known unfixed jbd2 bug: %s", desc);	\
} while (0)

/*
 * Fixture-level I/O event categories.
 *
 * A bio-based driver never sees REQ_OP_FLUSH: blkdev_issue_flush() submits a
 * zero-length REQ_OP_WRITE | REQ_PREFLUSH bio, which is recorded as
 * JBD2_IO_FLUSH. Data-bearing writes carrying REQ_PREFLUSH/REQ_FUA are
 * recorded as JBD2_IO_WRITE with their flags in opf.
 */
enum jbd2_io_op {
	JBD2_IO_NONE = 0,
	JBD2_IO_READ,
	JBD2_IO_WRITE,
	JBD2_IO_FLUSH,
	JBD2_IO_DISCARD,
	JBD2_IO_WRITE_ZEROES,
};

struct jbd2_io_event {
	enum jbd2_io_op op;
	u64 blocknr;
	u32 nr_blocks;
	blk_opf_t opf;
	struct task_struct *task;
	blk_status_t status;
};

struct jbd2_fault_rule {
	bool active;
	enum jbd2_io_op op;
	bool match_range;
	u64 start_blk;
	u64 end_blk;		/* inclusive */
	bool match_any_task;
	int countdown;		/* write-side only: 0 = sticky, >0 = fail Nth */
	int hits;
	blk_status_t status;
};

struct jbd2_pause_gate {
	bool armed;
	bool triggered;
	bool timed_out;
	enum jbd2_io_op op;
	bool match_blk;
	u64 blocknr;
	blk_opf_t req_flags_mask;
	bool match_any_task;
	struct completion hit;
	struct completion release;
};

struct jbd2_callback_gate {
	spinlock_t lock;
	bool armed;
	bool triggered;
	bool timed_out;
	struct completion hit;
	struct completion release;
};

struct jbd2_test_disk {
	struct gendisk *disk;
	struct file *bdev_file;
	struct block_device *bdev;
	int ida_id;
	char name[DISK_NAME_LEN];
	struct task_struct *owner;

	u32 blocksize;
	u32 blkbits;
	u64 nr_blocks;
	unsigned int flags;

	/* Dense backing store (flags & JBD2_TEST_DISK_SPARSE == 0). */
	u8 *data;

	/* Sparse backing store (flags & JBD2_TEST_DISK_SPARSE != 0). */
	struct rb_root sparse_root;
	spinlock_t sparse_lock;

	/* I/O log, fault rules, task filter, and bio pause gate. */
	spinlock_t io_lock;
	struct jbd2_io_event *io_log;
	unsigned int io_log_count;
	unsigned int io_log_overflow;
	struct jbd2_fault_rule faults[JBD2_TEST_MAX_FAULTS];
	struct jbd2_pause_gate gate;

	struct task_struct *journal_task;
	struct task_struct *tracked_tasks[JBD2_TEST_MAX_TRACKED_TASKS];
	unsigned int nr_tracked_tasks;

	/*
	 * Set by journal teardown if cleanup must skip destroy to avoid a UAF.
	 * Disk teardown then skips releasing the gendisk and backing memory.
	 */
	bool pinned;
};

struct jbd2_test_sb_params {
	u32 blocksize;
	u64 sb_blk;
	u32 s_first;
	u32 s_maxlen;
	u32 s_sequence;
	u32 s_start;
	u32 s_head;
	u32 s_errno;
	u32 s_feature_compat;
	u32 s_feature_incompat;
	u32 s_feature_ro_compat;
	u32 s_num_fc_blks;
	u32 h_blocktype;	/* JBD2_SUPERBLOCK_V1 or V2 (0 -> V2) */
	u8 s_checksum_type;	/* 0 -> auto (JBD2_CRC32C_CHKSUM if v2/v3) */
	u8 uuid[16];
	bool corrupt_csum;
};

struct jbd2_test_worker {
	struct kunit *test;
	struct jbd2_test_fx *fx;
	struct task_struct *task;
	int (*fn)(void *arg);
	void *arg;
	int ret;
	struct completion started;
	struct completion done;
	bool joined;
	bool active;
};

struct jbd2_test_anon_sb;
struct jbd2_test_bmap_remap;
struct vfsmount;

struct jbd2_test_fx {
	struct kunit *test;
	struct jbd2_test_disk *j_disk;
	struct jbd2_test_disk *fs_disk;
	journal_t *journal;
	struct task_struct *journal_task;
	bool journal_alive;
	bool pinned;
	bool skip_leak_check;

	u32 blocksize;
	u64 j_start;
	u64 j_len;

	struct jbd2_callback_gate submit_data_gate;
	struct jbd2_callback_gate commit_cb_gate;
	struct jbd2_test_bmap_remap *bmap_remap;
	struct jbd2_test_worker *workers[JBD2_TEST_MAX_WORKERS];
	unsigned int nr_workers;
	void *allocs[JBD2_TEST_MAX_ALLOCS];
	unsigned int nr_allocs;
	struct jbd2_test_anon_sb *anon_sb;
};

/* Disk lifecycle & direct backing-store access. */
struct jbd2_test_disk *jbd2_test_disk_create(struct kunit *test, u32 blocksize,
					     u64 nr_blocks, unsigned int flags);
u8 *jbd2_test_block(struct jbd2_test_disk *d, u64 blk);
void jbd2_test_block_read(struct jbd2_test_disk *d, u64 blk, void *buf);
void jbd2_test_block_write(struct jbd2_test_disk *d, u64 blk, const void *buf);
void jbd2_test_disk_track_task(struct jbd2_test_disk *d,
			       struct task_struct *task);

/* I/O log & fault injection. */
void jbd2_test_io_log_reset(struct jbd2_test_disk *d);
unsigned int jbd2_test_io_log_count(struct jbd2_test_disk *d,
				    enum jbd2_io_op op, bool tracked_only);
bool jbd2_test_io_log_has(struct jbd2_test_disk *d, enum jbd2_io_op op,
			  bool match_blk, u64 blk, blk_opf_t req_flags_mask,
			  bool tracked_only);
void jbd2_test_fault_clear(struct jbd2_test_disk *d);
int jbd2_test_fault_add_read(struct jbd2_test_disk *d, u64 start_blk,
			     u64 end_blk, blk_status_t status);
int jbd2_test_fault_add_write(struct jbd2_test_disk *d, enum jbd2_io_op op,
			      bool match_range, u64 start_blk, u64 end_blk,
			      int countdown, blk_status_t status);

/* Pause points: bio gate and native callbacks. */
void jbd2_test_gate_arm(struct jbd2_test_disk *d, enum jbd2_io_op op,
			bool match_blk, u64 blk, blk_opf_t req_flags_mask);
bool jbd2_test_gate_wait_hit(struct jbd2_test_disk *d, unsigned long timeout);
void jbd2_test_gate_release(struct jbd2_test_disk *d);

void jbd2_test_cb_gate_init(struct jbd2_callback_gate *g);
void jbd2_test_cb_gate_arm(struct jbd2_callback_gate *g);
bool jbd2_test_cb_gate_wait_hit(struct jbd2_callback_gate *g,
				unsigned long timeout);
void jbd2_test_cb_gate_release(struct jbd2_callback_gate *g);

/* Superblock formatting & journal fixture lifecycle. */
void jbd2_test_sb_params_default(struct jbd2_test_sb_params *p,
				 u32 blocksize, bool separate_disk);
void jbd2_test_format(struct jbd2_test_disk *d,
		      const struct jbd2_test_sb_params *p);

struct jbd2_test_fx *jbd2_test_fx_create(struct kunit *test, u32 blocksize,
					 bool separate_disk,
					 unsigned int j_disk_flags,
					 unsigned int fs_disk_flags);
struct jbd2_test_fx *jbd2_test_fx_create_with_disks(struct kunit *test,
						    struct jbd2_test_disk *j_disk,
						    struct jbd2_test_disk *fs_disk,
						    u64 j_start, u64 j_len);
int jbd2_test_open(struct jbd2_test_fx *fx);
int jbd2_test_open_inode(struct jbd2_test_fx *fx, struct inode *inode);
int jbd2_test_load(struct jbd2_test_fx *fx);
int jbd2_test_close(struct jbd2_test_fx *fx);
int jbd2_test_default_submit_inode_data(struct jbd2_inode *jinode);
bool jbd2_test_wait_commit_idle(journal_t *j, unsigned long timeout);
void *jbd2_test_fx_zalloc(struct jbd2_test_fx *fx, size_t size);

/* High-level handle helper & crash snapshot/restore (dense disks only). */
int jbd2_test_journal_block(struct jbd2_test_fx *fx, u64 blk, u8 fill);
u8 *jbd2_test_snapshot(struct kunit *test, struct jbd2_test_disk *d);
void jbd2_test_restore(struct kunit *test, struct jbd2_test_disk *d,
		       const u8 *snap);
int jbd2_test_crash_and_reopen(struct jbd2_test_fx *fx,
			       const u8 *j_snap, const u8 *fs_snap);

/* Independent on-disk checksum & journal image builder (§4.3). */
size_t jbd2_test_tag_bytes(u32 incompat_features);
u32 jbd2_test_csum_seed(const u8 uuid[16]);
__be32 jbd2_test_sb_csum(const journal_superblock_t *sb);
__be32 jbd2_test_block_tail_csum(const u8 uuid[16], const void *blk,
				 u32 blocksize);
u32 jbd2_test_tag_csum(const u8 uuid[16], u32 tid, const void *data,
		       u32 blocksize);
__be32 jbd2_test_commit_csum(const u8 uuid[16], const void *blk, u32 blocksize);

struct jbd2_img_tag {
	u64 blocknr;
	u32 flags;
	const void *data;	/* blocksize bytes (after escape if ESCAPE set) */
};

void jbd2_img_write_descriptor(struct jbd2_test_disk *d, u64 blk, u32 tid,
			       u32 incompat_features, const u8 uuid[16],
			       const struct jbd2_img_tag *tags,
			       unsigned int nr_tags, bool corrupt_csum);
void jbd2_img_write_data(struct jbd2_test_disk *d, u64 blk, const void *data,
			 size_t len);
void jbd2_img_write_revoke(struct jbd2_test_disk *d, u64 blk, u32 tid,
			   u32 incompat_features, const u8 uuid[16],
			   const u64 *blks, unsigned int nr_blks,
			   int rcount_override, bool corrupt_csum);
void jbd2_img_write_commit(struct jbd2_test_disk *d, u64 blk, u32 tid,
			   u32 compat_features, u32 incompat_features,
			   const u8 uuid[16], u64 sec, u32 nsec, u32 v1_crc32,
			   bool partial_tail_garbage, bool corrupt_csum);
void jbd2_img_write_fc_block(struct jbd2_test_disk *d, u64 blk,
			     const void *data, size_t len);

/* Per-pass recovery j_bmap remap/counting hook (§4.3). */
struct jbd2_test_bmap_rule {
	bool active;
	u64 logical_blk;
	unsigned int occurrence;	/* 1-based lookup count for logical_blk */
	u64 target_blk;			/* mapped physical block if err == 0 */
	int err;			/* negative errno to return instead */
};

struct jbd2_test_bmap_remap {
	spinlock_t lock;
	unsigned int total_calls;
	unsigned int max_calls;		/* 0 = unlimited; fail with -EIO past */
	u64 log[JBD2_TEST_MAX_BMAP_LOG];
	unsigned int log_count;
	struct jbd2_test_bmap_rule rules[JBD2_TEST_MAX_BMAP_REMAPS];
	unsigned int nr_rules;
};

void jbd2_test_bmap_remap_init(struct jbd2_test_bmap_remap *r,
			       unsigned int max_calls);
void jbd2_test_bmap_remap_add(struct jbd2_test_bmap_remap *r, u64 logical_blk,
			      unsigned int occurrence, u64 target_blk, int err);
void jbd2_test_bmap_remap_install(struct jbd2_test_fx *fx,
				  struct jbd2_test_bmap_remap *r);

/* Second-thread worker helper (§4.6). */
struct jbd2_test_worker *jbd2_test_worker_start(struct kunit *test,
						struct jbd2_test_fx *fx,
						int (*fn)(void *arg),
						void *arg);
bool jbd2_test_worker_wait_wq(struct jbd2_test_worker *w,
			      wait_queue_head_t *wq, unsigned long timeout);
bool jbd2_test_worker_join(struct jbd2_test_worker *w, unsigned long timeout);

/* Anonymous superblock fixture for inode journals & file-mapping folios (§4.7). */
struct jbd2_test_inode_map {
	u64 phys_base;
	u64 hole_lblk;		/* ~0ULL = no hole */
	bool split_extents;
	u64 split_at;
	u64 second_phys_base;
};

struct jbd2_test_writepages_rec {
	spinlock_t lock;
	unsigned int calls;
	loff_t last_start;
	loff_t last_end;
	int inject_err;
};

struct jbd2_test_anon_sb {
	struct vfsmount *mnt;
	struct super_block *sb;
	struct inode *inodes[JBD2_TEST_MAX_INODES];
	unsigned int nr_inodes;
	struct jbd2_test_inode_map bmap_cfg;
	struct jbd2_test_writepages_rec wp_rec;
	bool pinned;
};

struct jbd2_test_anon_sb *jbd2_test_anon_sb_create(struct kunit *test,
						   struct jbd2_test_disk *d);
struct inode *jbd2_test_create_journal_inode(struct kunit *test,
					     struct jbd2_test_anon_sb *asb,
					     u64 nr_blocks, bool has_bmap);
struct inode *jbd2_test_create_data_inode(struct kunit *test,
					  struct jbd2_test_anon_sb *asb,
					  loff_t size);
struct folio *jbd2_test_folio_create(struct kunit *test, struct inode *inode,
				     pgoff_t index, u64 base_blk, u32 blocksize,
				     struct block_device *bdev);

/* Private procfs reader (§5). */
ssize_t jbd2_test_read_proc_info(struct kunit *test, const char *devname,
				 char *buf, size_t len);

#endif /* _JBD2_TEST_LIB_H */
