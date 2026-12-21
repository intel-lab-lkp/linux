// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for the reference count of a dentry.
 *
 * The tests use their own pseudo filesystem. Every test ends with the
 * unmount and expects all dentries and inodes to be gone afterwards no
 * matter what the test did to the counts.
 */
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/mount.h>
#include <linux/pseudo_fs.h>
#include <linux/prandom.h>

#define DCACHE_TEST_MAGIC	0x64636b75

/* Counts all dentries but the root which is allocated before ->d_op is set. */
static atomic_t dcache_test_dentries;
static atomic_t dcache_test_inodes;
static bool dcache_test_killed;

static int dcache_test_d_init(struct dentry *dentry)
{
	atomic_inc(&dcache_test_dentries);
	return 0;
}

static void dcache_test_d_release(struct dentry *dentry)
{
	atomic_dec(&dcache_test_dentries);
}

static const struct dentry_operations dcache_test_dops = {
	.d_init		= dcache_test_d_init,
	.d_release	= dcache_test_d_release,
};

static void dcache_test_evict_inode(struct inode *inode)
{
	truncate_inode_pages_final(&inode->i_data);
	clear_inode(inode);
	atomic_dec(&dcache_test_inodes);
}

static const struct super_operations dcache_test_sops = {
	.statfs		= simple_statfs,
	.evict_inode	= dcache_test_evict_inode,
};

static int dcache_test_init_fs_context(struct fs_context *fc)
{
	struct pseudo_fs_context *ctx;

	ctx = init_pseudo(fc, DCACHE_TEST_MAGIC);
	if (!ctx)
		return -ENOMEM;
	ctx->ops = &dcache_test_sops;
	ctx->dops = &dcache_test_dops;
	return 0;
}

static void dcache_test_kill_sb(struct super_block *sb)
{
	kill_anon_super(sb);
	dcache_test_killed = true;
}

static struct file_system_type dcache_test_fs_type = {
	.name			= "dcache_kunit",
	.init_fs_context	= dcache_test_init_fs_context,
	.kill_sb		= dcache_test_kill_sb,
};

/* The stress test calls this from threads that can't fail an assertion. */
static struct inode *dcache_test_alloc_inode(struct super_block *sb, umode_t mode)
{
	struct inode *inode;

	inode = new_inode(sb);
	if (!inode)
		return NULL;
	atomic_inc(&dcache_test_inodes);
	inode->i_ino = get_next_ino();
	inode->i_mode = mode;
	if (S_ISDIR(mode))
		inode->i_op = &simple_dir_inode_operations;
	simple_inode_init_ts(inode);
	return inode;
}

static struct inode *dcache_test_new_inode(struct kunit *test,
					   struct super_block *sb, umode_t mode)
{
	struct inode *inode;

	inode = dcache_test_alloc_inode(sb, mode);
	KUNIT_ASSERT_NOT_NULL(test, inode);
	return inode;
}

/* Create a hashed positive dentry with one reference. */
static struct dentry *dcache_test_create(struct kunit *test,
					 struct dentry *parent,
					 const char *name, umode_t mode)
{
	struct dentry *dentry;

	dentry = d_alloc_name(parent, name);
	KUNIT_ASSERT_NOT_NULL(test, dentry);
	d_add(dentry, dcache_test_new_inode(test, parent->d_sb, mode));
	return dentry;
}

/* Create a persistent dentry. It has one reference next to its pin. */
static struct dentry *dcache_test_create_persistent(struct kunit *test,
						    struct dentry *parent,
						    const char *name)
{
	struct dentry *dentry;

	dentry = d_alloc_name(parent, name);
	KUNIT_ASSERT_NOT_NULL(test, dentry);
	d_make_persistent(dentry, dcache_test_new_inode(test, parent->d_sb, S_IFREG | 0600));
	return dentry;
}

static struct dentry *dcache_test_lookup(struct dentry *parent, const char *name)
{
	struct qstr q = QSTR(name);

	q.hash = full_name_hash(parent, q.name, q.len);
	return d_lookup(parent, &q);
}

/* Take a reference like path lookup does when it leaves RCU mode. */
static bool dcache_test_get_rcu(struct dentry *dentry)
{
	guard(rcu)();
	return dget_not_dead(dentry);
}

static bool dcache_test_on_lru(struct dentry *dentry)
{
	guard(spinlock)(&dentry->d_lock);
	return (dentry->d_flags & (DCACHE_LRU_LIST | DCACHE_SHRINK_LIST)) ==
	       DCACHE_LRU_LIST;
}

/*
 * Keep memory reclaim away from the dentries of the filesystem. The
 * shrinker skips a superblock if it can't get ->s_umount. A test that looks
 * at a dentry without holding a reference to it needs this so that the
 * dentry isn't freed under it.
 */
static void dcache_test_reclaim_off(struct super_block *sb)
{
	down_write(&sb->s_umount);
}

static void dcache_test_reclaim_on(struct super_block *sb)
{
	up_write(&sb->s_umount);
}

/* Run the shrinker over the LRU of the filesystem once. */
static void dcache_test_prune(struct super_block *sb)
{
	struct shrink_control sc = {
		.gfp_mask	= GFP_KERNEL,
	};
	int nid;

	for_each_node(nid) {
		sc.nid = nid;
		sc.nr_to_scan = 1024;
		prune_dcache_sb(sb, &sc);
	}
}

static int dcache_test_init(struct kunit *test)
{
	struct vfsmount *mnt;

	atomic_set(&dcache_test_dentries, 0);
	/* We don't allocate the root inode but we see its eviction. */
	atomic_set(&dcache_test_inodes, 1);
	dcache_test_killed = false;
	mnt = kern_mount(&dcache_test_fs_type);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mnt);
	test->priv = mnt;
	return 0;
}

static void dcache_test_exit(struct kunit *test)
{
	struct vfsmount *mnt = test->priv;

	if (IS_ERR_OR_NULL(mnt))
		return;
	kern_unmount(mnt);
	KUNIT_EXPECT_TRUE(test, dcache_test_killed);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcache_test_dentries), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcache_test_inodes), 0);
}

/*
 * Test that every way to take a reference increments the count by one and
 * that dput() decrements it by one.
 */
static void dcache_test_count(struct kunit *test)
{
	struct vfsmount *mnt = test->priv;
	struct dentry *dentry, *found;

	dentry = dcache_test_create(test, mnt->mnt_root, "count", S_IFREG | 0600);
	KUNIT_EXPECT_EQ(test, d_count(dentry), 1);
	KUNIT_EXPECT_FALSE(test, d_dead(dentry));

	KUNIT_EXPECT_PTR_EQ(test, dget(dentry), dentry);
	KUNIT_EXPECT_EQ(test, d_count(dentry), 2);

	KUNIT_EXPECT_TRUE(test, dcache_test_get_rcu(dentry));
	KUNIT_EXPECT_EQ(test, d_count(dentry), 3);

	spin_lock(&dentry->d_lock);
	dget_dlock(dentry);
	spin_unlock(&dentry->d_lock);
	KUNIT_EXPECT_EQ(test, d_count(dentry), 4);

	found = dcache_test_lookup(mnt->mnt_root, "count");
	KUNIT_EXPECT_PTR_EQ(test, found, dentry);
	KUNIT_EXPECT_EQ(test, d_count(dentry), 5);

	found = dget_parent(dentry);
	KUNIT_EXPECT_PTR_EQ(test, found, mnt->mnt_root);
	dput(found);

	found = d_find_any_alias(d_inode(dentry));
	KUNIT_EXPECT_PTR_EQ(test, found, dentry);
	KUNIT_EXPECT_EQ(test, d_count(dentry), 6);

	found = d_find_alias(d_inode(dentry));
	KUNIT_EXPECT_PTR_EQ(test, found, dentry);
	KUNIT_EXPECT_EQ(test, d_count(dentry), 7);

	for (int i = 6; i >= 0; i--) {
		dput(dentry);
		if (i)
			KUNIT_EXPECT_EQ(test, d_count(dentry), i);
	}
}

/* Test that a directory holds one reference as long as it has children. */
static void dcache_test_children(struct kunit *test)
{
	struct vfsmount *mnt = test->priv;
	struct dentry *dir, *a, *b;

	dir = dcache_test_create(test, mnt->mnt_root, "dir", S_IFDIR | 0700);
	KUNIT_EXPECT_EQ(test, d_count(dir), 1);
	a = dcache_test_create(test, dir, "a", S_IFREG | 0600);
	KUNIT_EXPECT_EQ(test, d_count(dir), 2);
	b = dcache_test_create(test, dir, "b", S_IFREG | 0600);
	KUNIT_EXPECT_EQ(test, d_count(dir), 2);

	/* An unhashed dentry isn't retained. */
	d_drop(a);
	dput(a);
	KUNIT_EXPECT_EQ(test, d_count(dir), 2);
	d_drop(b);
	dput(b);
	KUNIT_EXPECT_EQ(test, d_count(dir), 1);

	/* Killing the last child will kill an unused parent as well. */
	a = dcache_test_create(test, dir, "a", S_IFREG | 0600);
	d_drop(dir);
	dput(dir);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcache_test_dentries), 2);
	d_drop(a);
	dput(a);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcache_test_dentries), 0);
}

/*
 * Test that a dentry without references stays on the LRU, that a lookup
 * takes a reference to it again and that the shrinker only kills unused
 * dentries.
 */
static void dcache_test_lru(struct kunit *test)
{
	struct vfsmount *mnt = test->priv;
	struct super_block *sb = mnt->mnt_sb;
	struct dentry *dentry, *found;

	dentry = dcache_test_create(test, mnt->mnt_root, "lru", S_IFREG | 0600);
	KUNIT_EXPECT_FALSE(test, dcache_test_on_lru(dentry));
	dcache_test_reclaim_off(sb);
	dput(dentry);
	KUNIT_EXPECT_EQ(test, d_count(dentry), 0);
	KUNIT_EXPECT_FALSE(test, d_dead(dentry));
	KUNIT_EXPECT_TRUE(test, dcache_test_on_lru(dentry));

	/* Go from zero references to one without ->d_lock and with it. */
	KUNIT_EXPECT_TRUE(test, dcache_test_get_rcu(dentry));
	KUNIT_EXPECT_EQ(test, d_count(dentry), 1);
	dput(dentry);
	KUNIT_EXPECT_EQ(test, d_count(dentry), 0);
	found = dcache_test_lookup(mnt->mnt_root, "lru");
	KUNIT_EXPECT_PTR_EQ(test, found, dentry);
	KUNIT_EXPECT_EQ(test, d_count(dentry), 1);

	/*
	 * The shrinker takes a dentry that is in use off the LRU but
	 * doesn't kill it.
	 */
	KUNIT_EXPECT_TRUE(test, dcache_test_on_lru(dentry));
	dcache_test_prune(sb);
	KUNIT_EXPECT_FALSE(test, dcache_test_on_lru(dentry));
	KUNIT_EXPECT_EQ(test, d_count(dentry), 1);
	KUNIT_EXPECT_FALSE(test, d_dead(dentry));

	/* The last dput() puts it back on the LRU. */
	dput(dentry);
	KUNIT_EXPECT_TRUE(test, dcache_test_on_lru(dentry));
	KUNIT_EXPECT_EQ(test, atomic_read(&dcache_test_dentries), 1);

	/*
	 * An unused dentry needs two passes because the first pass only
	 * clears DCACHE_REFERENCED.
	 */
	dput(dcache_test_lookup(mnt->mnt_root, "lru"));
	dcache_test_prune(sb);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcache_test_dentries), 1);
	dcache_test_prune(sb);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcache_test_dentries), 0);
	KUNIT_EXPECT_NULL(test, dcache_test_lookup(mnt->mnt_root, "lru"));
	dcache_test_reclaim_on(sb);
}

/* Test that no one can get a reference to a dead dentry. */
static void dcache_test_dead(struct kunit *test)
{
	struct vfsmount *mnt = test->priv;
	struct dentry *dir, *dentry;
	bool moved, idle;
	LIST_HEAD(list);

	dir = dcache_test_create(test, mnt->mnt_root, "dir", S_IFDIR | 0700);
	dentry = dcache_test_create(test, dir, "dead", S_IFREG | 0600);

	/*
	 * A dentry that is on a shrink list when it is killed is left for
	 * the owner of the list to free. So put it on our list and have it
	 * killed.
	 */
	dcache_test_reclaim_off(mnt->mnt_sb);
	dput(dentry);
	spin_lock(&dentry->d_lock);
	moved = __move_to_shrink_list(dentry, &list);
	spin_unlock(&dentry->d_lock);
	dcache_test_reclaim_on(mnt->mnt_sb);
	KUNIT_EXPECT_TRUE(test, moved);
	shrink_dcache_parent(dir);

	KUNIT_EXPECT_TRUE(test, d_dead(dentry));
	KUNIT_EXPECT_EQ(test, d_count(dentry), 0);
	KUNIT_EXPECT_FALSE(test, dcache_test_get_rcu(dentry));
	KUNIT_EXPECT_FALSE(test, dcache_test_get_rcu(dentry));
	KUNIT_EXPECT_TRUE(test, d_dead(dentry));
	spin_lock(&dentry->d_lock);
	moved = __move_to_shrink_list(dentry, &list);
	idle = d_idle(dentry);
	spin_unlock(&dentry->d_lock);
	KUNIT_EXPECT_FALSE(test, moved);
	KUNIT_EXPECT_FALSE(test, idle);
	/* Freezing and unfreezing must not change a dead count. */
	KUNIT_EXPECT_EQ(test, d_lock_frozen(dentry), 0);
	d_unlock_frozen(dentry);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&dentry->__d_count), D_COUNT_DEAD);
	KUNIT_EXPECT_NULL(test, dcache_test_lookup(dir, "dead"));

	shrink_dentry_list(&list);
	KUNIT_EXPECT_EQ(test, d_count(dir), 1);
	dput(dir);
}

/*
 * Test that d_delete() only turns a dentry negative if no one else holds a
 * reference to it.
 */
static void dcache_test_delete(struct kunit *test)
{
	struct vfsmount *mnt = test->priv;
	struct dentry *dentry, *other;

	dentry = dcache_test_create(test, mnt->mnt_root, "only", S_IFREG | 0600);
	d_delete(dentry);
	KUNIT_EXPECT_TRUE(test, d_really_is_negative(dentry));
	KUNIT_EXPECT_EQ(test, atomic_read(&dcache_test_inodes), 1);
	KUNIT_EXPECT_EQ(test, d_count(dentry), 1);
	/* Make sure that the count isn't left frozen. */
	KUNIT_EXPECT_TRUE(test, dcache_test_get_rcu(dentry));
	KUNIT_EXPECT_EQ(test, atomic_long_read(&dentry->__d_count), 2);
	dput(dentry);
	d_drop(dentry);
	dput(dentry);

	dentry = dcache_test_create(test, mnt->mnt_root, "busy", S_IFREG | 0600);
	other = dget(dentry);
	d_delete(dentry);
	KUNIT_EXPECT_TRUE(test, d_really_is_positive(dentry));
	KUNIT_EXPECT_TRUE(test, d_unhashed(dentry));
	KUNIT_EXPECT_EQ(test, atomic_read(&dcache_test_inodes), 2);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&dentry->__d_count), 2);
	dput(other);
	dput(dentry);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcache_test_inodes), 1);
}

#define DCACHE_TEST_FREEZE_START_MS	200
#define DCACHE_TEST_FREEZE_HOLD_MS	20

struct dcache_test_thread {
	struct dentry *dentry;
	struct completion done;
	bool running;
	bool ret;
};

static int dcache_test_get_fn(void *data)
{
	struct dcache_test_thread *t = data;

	WRITE_ONCE(t->running, true);
	t->ret = dcache_test_get_rcu(t->dentry);
	complete(&t->done);
	return 0;
}

static int dcache_test_put_fn(void *data)
{
	struct dcache_test_thread *t = data;

	WRITE_ONCE(t->running, true);
	dput(t->dentry);
	complete(&t->done);
	return 0;
}

/* The thread doesn't run before it is woken up. */
static struct task_struct *
dcache_test_thread_create(struct dcache_test_thread *t, int (*fn)(void *),
			  struct dentry *dentry)
{
	t->dentry = dentry;
	t->running = false;
	t->ret = false;
	init_completion(&t->done);
	return kthread_create(fn, t, "dcache_kunit");
}

/*
 * Test that no one can get a reference without ->d_lock while the count is
 * frozen and that a thread that drops a reference waits for ->d_lock.
 */
static void dcache_test_freeze(struct kunit *test)
{
	struct vfsmount *mnt = test->priv;
	unsigned long frozen, held, cloned, waiting;
	struct task_struct *get_task, *put_task;
	bool dead, get_done, put_done, ran = false;
	struct dcache_test_thread get, put;
	long raw, raw_waiting, raw_after;
	struct dentry *dentry;

	/* The two threads have to run while this one holds a spinlock. */
	if (num_online_cpus() < 2)
		kunit_skip(test, "needs two CPUs");

	dentry = dcache_test_create(test, mnt->mnt_root, "frozen", S_IFREG | 0600);
	get_task = dcache_test_thread_create(&get, dcache_test_get_fn, dentry);
	put_task = dcache_test_thread_create(&put, dcache_test_put_fn, dentry);
	if (IS_ERR(get_task) || IS_ERR(put_task)) {
		if (!IS_ERR(get_task))
			kthread_stop(get_task);
		if (!IS_ERR(put_task))
			kthread_stop(put_task);
		dput(dentry);
		KUNIT_FAIL(test, "couldn't create the threads");
		return;
	}
	dget(dentry);
	dget(dentry);

	spin_lock(&dentry->d_lock);
	frozen = d_count_freeze(dentry);
	raw = atomic_long_read(&dentry->__d_count);
	held = d_count(dentry);
	dead = d_dead(dentry);
	/* A holder can still clone its reference. */
	dget(dentry);
	cloned = d_count(dentry);

	/* Wake up both threads and give them time to reach ->d_lock. */
	wake_up_process(get_task);
	wake_up_process(put_task);
	for (int i = 0; i < DCACHE_TEST_FREEZE_START_MS && !ran; i++) {
		mdelay(1);
		ran = READ_ONCE(get.running) && READ_ONCE(put.running);
	}
	mdelay(DCACHE_TEST_FREEZE_HOLD_MS);
	get_done = completion_done(&get.done);
	put_done = completion_done(&put.done);
	waiting = d_count(dentry);
	raw_waiting = atomic_long_read(&dentry->__d_count);
	d_count_unfreeze(dentry);
	spin_unlock(&dentry->d_lock);

	wait_for_completion(&get.done);
	wait_for_completion(&put.done);
	raw_after = atomic_long_read(&dentry->__d_count);
	dput(dentry);
	dput(dentry);
	dput(dentry);
	dput(dentry);

	/* If the threads didn't reach ->d_lock nothing was tested. */
	if (!ran)
		kunit_skip(test, "the threads didn't get to run");

	KUNIT_EXPECT_EQ(test, frozen, 3);
	KUNIT_EXPECT_LT(test, raw, 0);
	KUNIT_EXPECT_EQ(test, held, 3);
	KUNIT_EXPECT_FALSE(test, dead);
	KUNIT_EXPECT_EQ(test, cloned, 4);
	KUNIT_EXPECT_FALSE(test, get_done);
	KUNIT_EXPECT_FALSE(test, put_done);
	/*
	 * The reference that is dropped may already be gone and the
	 * reference that is waited for may already be counted.
	 */
	KUNIT_EXPECT_TRUE(test, waiting >= 3 && waiting <= 5);
	KUNIT_EXPECT_LT(test, raw_waiting, 0);
	KUNIT_EXPECT_TRUE(test, get.ret);
	KUNIT_EXPECT_EQ(test, raw_after, 4);
}

/* Test that d_make_discardable() drops the pin of d_make_persistent(). */
static void dcache_test_persistent(struct kunit *test)
{
	struct vfsmount *mnt = test->priv;
	struct dentry *dentry;

	dentry = dcache_test_create_persistent(test, mnt->mnt_root, "pinned");
	KUNIT_EXPECT_EQ(test, d_count(dentry), 2);
	dput(dentry);
	KUNIT_EXPECT_EQ(test, d_count(dentry), 1);
	dcache_test_prune(mnt->mnt_sb);
	dcache_test_prune(mnt->mnt_sb);
	KUNIT_EXPECT_EQ(test, d_count(dentry), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcache_test_dentries), 1);

	dget(dentry);
	d_make_discardable(dentry);
	KUNIT_EXPECT_EQ(test, d_count(dentry), 1);
	KUNIT_EXPECT_FALSE(test, d_dead(dentry));
	d_drop(dentry);
	dput(dentry);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcache_test_dentries), 0);

	/* Without another reference the dentry is killed immediately. */
	dentry = dcache_test_create_persistent(test, mnt->mnt_root, "pinned2");
	dput(dentry);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcache_test_dentries), 1);
	d_make_discardable(dentry);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcache_test_dentries), 0);

	/* A dentry that is still pinned at unmount is killed by the unmount. */
	dentry = dcache_test_create_persistent(test, mnt->mnt_root, "pinned3");
	dput(dentry);
}

/*
 * Test that the count doesn't wrap with more than 2^32 references. Taking
 * them one by one takes minutes on a debug kernel. So most of them are
 * added to the count directly and only the last ones are taken with dget().
 */
static void dcache_test_wrap(struct kunit *test)
{
	struct vfsmount *mnt = test->priv;
	/* This is zero on 32-bit where the test is skipped. */
	const unsigned long many = (unsigned long)U32_MAX + 1;
	const unsigned long added = many - 16;
	struct dentry *dentry;
	unsigned long i;

	if (BITS_PER_LONG < 64)
		kunit_skip(test, "needs a 64-bit count");

	dentry = dcache_test_create(test, mnt->mnt_root, "wrap", S_IFREG | 0600);
	atomic_long_add(added, &dentry->__d_count);
	for (i = added; i < many; i++)
		dget(dentry);
	KUNIT_EXPECT_EQ(test, d_count(dentry), many + 1);
	KUNIT_EXPECT_FALSE(test, d_dead(dentry));

	/* Make sure that the dentry is still treated as in use. */
	d_delete(dentry);
	KUNIT_EXPECT_TRUE(test, d_really_is_positive(dentry));
	shrink_dcache_parent(mnt->mnt_root);
	dcache_test_prune(mnt->mnt_sb);
	KUNIT_EXPECT_EQ(test, d_count(dentry), many + 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcache_test_dentries), 1);

	for (i = added; i < many; i++)
		dput(dentry);
	atomic_long_sub(added, &dentry->__d_count);
	KUNIT_EXPECT_EQ(test, d_count(dentry), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcache_test_dentries), 1);
	dput(dentry);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcache_test_dentries), 0);
}

#define DCACHE_TEST_NAMES	4
#define DCACHE_TEST_THREADS	8
#define DCACHE_TEST_STRESS_MS	5000

struct dcache_test_stress {
	struct vfsmount *mnt;
	struct dentry *dir;
	atomic_t stop;
	atomic_t started;
	unsigned long ops[DCACHE_TEST_THREADS];
	struct completion done[DCACHE_TEST_THREADS];
	int nr;
};

static const char * const dcache_test_names[DCACHE_TEST_NAMES] = {
	"a", "b", "c", "a-name-that-does-not-fit-into-the-dentry-itself",
};

/*
 * Create or delete a name. Take the inode lock of the directory like the
 * vfs does for a create or an unlink.
 */
static void dcache_test_stress_toggle(struct dcache_test_stress *s, const char *name)
{
	struct inode *dir = d_inode(s->dir);
	struct dentry *dentry;
	struct inode *inode;

	inode_lock(dir);
	dentry = dcache_test_lookup(s->dir, name);
	if (dentry && d_really_is_positive(dentry)) {
		d_delete(dentry);
	} else {
		if (!dentry)
			dentry = d_alloc_name(s->dir, name);
		inode = dentry ? dcache_test_alloc_inode(s->dir->d_sb, S_IFREG | 0600) : NULL;
		if (inode) {
			if (d_unhashed(dentry))
				d_add(dentry, inode);
			else
				d_instantiate(dentry, inode);
		}
	}
	inode_unlock(dir);
	dput(dentry);
}

static int dcache_test_stress_fn(void *data)
{
	struct dcache_test_stress *s = data;
	int me = atomic_inc_return(&s->started) - 1;
	struct rnd_state rnd;
	unsigned long ops = 0;

	prandom_seed_state(&rnd, 0x9e3779b97f4a7c15ULL * (me + 1));
	while (!atomic_read(&s->stop)) {
		const char *name = dcache_test_names[prandom_u32_state(&rnd) % DCACHE_TEST_NAMES];
		struct dentry *dentry, *parent;
		struct inode *inode;

		switch (prandom_u32_state(&rnd) % 12) {
		case 0 ... 3:
			/* Ref walk. */
			dentry = dcache_test_lookup(s->dir, name);
			dput(dentry);
			break;
		case 4 ... 6:
			/* Do what RCU walk does without the ->d_seq check. */
			dentry = NULL;
			scoped_guard(rcu) {
				struct qstr q = QSTR(name);
				unsigned int seq;

				q.hash = full_name_hash(s->dir, q.name, q.len);
				dentry = __d_lookup_rcu(s->dir, &q, &seq);
				if (dentry && !dget_not_dead(dentry))
					dentry = NULL;
			}
			if (dentry) {
				parent = dget_parent(dentry);
				dput(parent);
			}
			dput(dentry);
			break;
		case 7:
			dcache_test_stress_toggle(s, name);
			break;
		case 8:
			/* Find the dentry through its inode. */
			dentry = dcache_test_lookup(s->dir, name);
			inode = dentry ? d_inode_rcu(dentry) : NULL;
			if (inode && igrab(inode)) {
				dput(d_find_any_alias(inode));
				d_prune_aliases(inode);
				iput(inode);
			}
			dput(dentry);
			break;
		case 9:
			dcache_test_prune(s->mnt->mnt_sb);
			break;
		case 10:
			shrink_dcache_parent(s->dir);
			break;
		case 11:
			dentry = dcache_test_lookup(s->dir, name);
			if (dentry) {
				d_invalidate(dentry);
				dput(dentry);
			}
			break;
		}
		if (!(++ops & 0x3ff))
			cond_resched();
	}
	s->ops[me] = ops;
	complete(&s->done[me]);
	return 0;
}

/*
 * Let a few threads look up, create, delete, invalidate and shrink the same
 * names for a while. The test relies on KASAN and on the checks at unmount
 * to catch bugs.
 */
static void dcache_test_stress(struct kunit *test)
{
	struct vfsmount *mnt = test->priv;
	struct dcache_test_stress *s;
	unsigned long total = 0;
	int i;

	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	s->mnt = mnt;
	s->dir = dcache_test_create(test, mnt->mnt_root, "stress", S_IFDIR | 0700);
	for (i = 0; i < DCACHE_TEST_THREADS; i++) {
		struct task_struct *task;

		init_completion(&s->done[i]);
		task = kthread_run(dcache_test_stress_fn, s, "dcache_kunit/%d", i);
		if (IS_ERR(task))
			break;
		s->nr++;
	}
	/* Stop all threads that were started before the test may fail. */
	if (s->nr == DCACHE_TEST_THREADS)
		msleep(DCACHE_TEST_STRESS_MS);
	atomic_set(&s->stop, 1);
	for (i = 0; i < s->nr; i++) {
		wait_for_completion(&s->done[i]);
		total += s->ops[i];
	}
	kunit_info(test, "%lu operations\n", total);
	KUNIT_EXPECT_EQ(test, s->nr, DCACHE_TEST_THREADS);
	KUNIT_EXPECT_GT(test, total, 0);
	KUNIT_EXPECT_GT(test, d_count(s->dir), 0);
	dput(s->dir);
}

static struct kunit_case dcache_test_cases[] = {
	KUNIT_CASE(dcache_test_count),
	KUNIT_CASE(dcache_test_children),
	KUNIT_CASE(dcache_test_lru),
	KUNIT_CASE(dcache_test_dead),
	KUNIT_CASE(dcache_test_delete),
	KUNIT_CASE(dcache_test_freeze),
	KUNIT_CASE(dcache_test_persistent),
	KUNIT_CASE_SLOW(dcache_test_stress),
	KUNIT_CASE(dcache_test_wrap),
	{}
};

static struct kunit_suite dcache_test_suite = {
	.name		= "dcache",
	.init		= dcache_test_init,
	.exit		= dcache_test_exit,
	.test_cases	= dcache_test_cases,
};

kunit_test_suite(dcache_test_suite);
