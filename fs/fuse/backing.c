// SPDX-License-Identifier: GPL-2.0
/*
 * FUSE passthrough to backing file.
 *
 * Copyright (c) 2023 CTERA Networks.
 */

#include "dev.h"
#include "fuse_i.h"

#include <linux/file.h>
#include <linux/dax.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/rhashtable.h>
#include <linux/wait.h>

struct fuse_backing *fuse_backing_get(struct fuse_backing *fb)
{
	if (fb && refcount_inc_not_zero(&fb->count))
		return fb;
	return NULL;
}

#if IS_ENABLED(CONFIG_FS_DAX)
static DEFINE_SPINLOCK(fuse_dax_free_lock);
static LIST_HEAD(fuse_dax_free_list);
static DECLARE_WAIT_QUEUE_HEAD(fuse_dax_free_waitq);
static atomic64_t fuse_dax_free_seq = ATOMIC64_INIT(0);
static atomic_t fuse_dax_free_count = ATOMIC_INIT(0);

static bool fuse_dax_free_pending(struct dax_device *daxdev)
{
	struct fuse_dax_backing *dax;

	guard(spinlock)(&fuse_dax_free_lock);
	list_for_each_entry(dax, &fuse_dax_free_list, free_entry) {
		if (dax->dax_dev == daxdev)
			return true;
	}
	return false;
}

static int fuse_dax_wait_free_pending(struct dax_device *daxdev)
{
	return wait_event_interruptible(fuse_dax_free_waitq,
					!fuse_dax_free_pending(daxdev));
}

static bool fuse_dax_free_id_pending(u64 free_id)
{
	struct fuse_dax_backing *dax;

	guard(spinlock)(&fuse_dax_free_lock);
	list_for_each_entry(dax, &fuse_dax_free_list, free_entry) {
		if (dax->free_id == free_id)
			return true;
	}
	return false;
}

static bool fuse_dax_conn_free_pending(u64 conn_id)
{
	struct fuse_dax_backing *dax;

	guard(spinlock)(&fuse_dax_free_lock);
	list_for_each_entry(dax, &fuse_dax_free_list, free_entry) {
		if (dax->conn_id == conn_id)
			return true;
	}
	return false;
}

void fuse_dax_flush_conn(u64 conn_id)
{
	if (!conn_id || !atomic_read(&fuse_dax_free_count))
		return;

	wait_event(fuse_dax_free_waitq, !fuse_dax_conn_free_pending(conn_id));
}

static void fuse_backing_dax_free_work(struct work_struct *work)
{
	struct fuse_dax_backing *dax = container_of(work,
						    struct fuse_dax_backing,
						    free_work);
	struct fuse_backing *fb = dax->fb;
	struct fuse_conn *fc = dax->revoke_fc;

	/*
	 * Revoke any remaining DAX entries left in closed-but-cached inodes
	 * before detaching as holder of @dax_dev so a later device unbind
	 * cannot free vmemmap under stale entries.
	 */
	if (fc)
		fuse_ext_map_dax_revoke(dax, fc);

	/*
	 * Detach holder and drain any in-flight fuse_dax_notify_failure()
	 * BEFORE dropping @fc and our module ref so neither @fc nor fuse.ko
	 * can be freed while a callback is executing.
	 */
	fs_put_dax(dax->dax_dev, fb);

	if (fc)
		fuse_conn_put(fc);

	spin_lock(&fuse_dax_free_lock);
	list_del_init(&dax->free_entry);
	atomic_dec(&fuse_dax_free_count);
	spin_unlock(&fuse_dax_free_lock);
	wake_up_all(&fuse_dax_free_waitq);

	WARN_ON_ONCE(!list_empty(&dax->inodes) ||
		     !list_empty(&dax->revoking_inodes) ||
		     !list_empty(&dax->evicting_inodes) ||
		     !list_empty(&dax->shared_refs) ||
		     !list_empty(&dax->shared_revoking) ||
		     !list_empty(&dax->shared_evicting));
	kfree(dax);
	kfree_rcu(fb, rcu);
	module_put(THIS_MODULE);
}

static void fuse_backing_queue_dax_free(struct fuse_backing *fb,
					bool revoke_dax)
{
	struct fuse_dax_backing *dax = fb->dax;

	lockdep_assert_held(&fuse_dax_free_lock);

	WRITE_ONCE(fb->dax_error, true);
	if (revoke_dax && refcount_inc_not_zero(&dax->fc->count)) {
		dax->revoke_fc = dax->fc;
	} else {
		dax->revoke_fc = NULL;
		/*
		 * fc->count is already 0 (e.g. fuse_backing_files_free()
		 * prior to call_rcu(&fc->rcu, delayed_release)); clear
		 * dax->fc before returning so a concurrent
		 * fuse_dax_notify_failure() under rcu_read_lock() never
		 * dereferences a freed fuse_conn.
		 */
		WRITE_ONCE(dax->fc, NULL);
	}

	INIT_WORK(&dax->free_work, fuse_backing_dax_free_work);
	list_add_tail(&dax->free_entry, &fuse_dax_free_list);
	atomic_inc(&fuse_dax_free_count);
	spin_unlock(&fuse_dax_free_lock);
	fuse_ext_map_dax_queue_work(&dax->free_work);
}
#endif /* CONFIG_FS_DAX */

static void __fuse_backing_free(struct fuse_backing *fb, bool revoke_dax)
{
	pr_debug("%s: fb=0x%p\n", __func__, fb);

	switch (fb->type) {
	case FUSE_BACKING_PATH:
		path_put(&fb->path);
		put_cred(fb->cred);
		break;

	case FUSE_BACKING_DAXDEV:
		WRITE_ONCE(fb->dax_error, true);
#if IS_ENABLED(CONFIG_FS_DAX)
		/*
		 * Defer published DAX revocation and fs_put_dax() off the
		 * caller's context so fuse_backing_put() from
		 * fuse_evict_inode(), dispose_list(), close(), or
		 * fuse_dax_notify_failure()->fuse_conn_put() cannot deadlock
		 * on holder_notify_active, sibling evicting inodes, or caller
		 * GUP pins.
		 */
		if (revoke_dax) {
			spin_lock(&fuse_dax_free_lock);
			fuse_backing_queue_dax_free(fb, true);
			return;
		}
		fs_put_dax(fb->dax_dev, fb);
		kfree(fb->dax);
		module_put(THIS_MODULE);
#else
		fs_put_dax(fb->dax_dev, fb);
#endif
		break;

	case FUSE_BACKING_EXTMAP:
		fuse_ext_map_destroy(fb);
		break;
	}
	kfree_rcu(fb, rcu);
}

static void fuse_backing_free(struct fuse_backing *fb)
{
	__fuse_backing_free(fb, true);
}

void fuse_backing_put(struct fuse_backing *fb)
{
	if (!fb)
		return;

#if IS_ENABLED(CONFIG_FS_DAX)
	if (fb->type == FUSE_BACKING_DAXDEV) {
		if (refcount_dec_and_lock(&fb->count, &fuse_dax_free_lock))
			fuse_backing_queue_dax_free(fb, true);
		return;
	}
#endif

	if (refcount_dec_and_test(&fb->count))
		__fuse_backing_free(fb, true);
}

void fuse_backing_files_init(struct fuse_conn *fc)
{
	idr_init(&fc->backing_files_map);
}

static int fuse_backing_id_alloc(struct fuse_conn *fc, struct fuse_backing *fb)
{
	int id;

	idr_preload(GFP_KERNEL);
	spin_lock(&fc->lock);
	/* FIXME: xarray might be space inefficient */
	id = idr_alloc_cyclic(&fc->backing_files_map, fb, 1, 0, GFP_ATOMIC);
	if (id > 0)
		fb->backing_id = id;
	spin_unlock(&fc->lock);
	idr_preload_end();

	WARN_ON_ONCE(id == 0);
	return id;
}

static struct fuse_backing *fuse_backing_id_remove(struct fuse_conn *fc,
						   int id)
{
	struct fuse_backing *fb;

	spin_lock(&fc->lock);
	fb = idr_remove(&fc->backing_files_map, id);
	spin_unlock(&fc->lock);

	return fb;
}

static const struct rhashtable_params fuse_backing_prm = {
	.head_offset = offsetof(struct fuse_backing, hash_node),
	.key_offset = offsetof(struct fuse_backing, backing_id),
	.key_len = sizeof_field(struct fuse_backing, backing_id),
};

int fuse_backing_add_64(struct fuse_conn *fc, struct fuse_backing *fb)
{
	return rhashtable_lookup_insert_fast(&fc->backing_64_ht, &fb->hash_node, fuse_backing_prm);
}

int fuse_backing_close_64(struct fuse_conn *fc, u64 backing_id)
{
	struct fuse_backing *fb;
#if IS_ENABLED(CONFIG_FS_DAX)
	u64 dax_free_id = 0;
#endif
	int err;

	if (!fc->backing_id_64)
		return -EINVAL;

	scoped_guard(spinlock, &fc->lock) {
		fb = rhashtable_lookup_fast(&fc->backing_64_ht, &backing_id, fuse_backing_prm);
		if (!fb)
			return -ENOENT;

		err = rhashtable_remove_fast(&fc->backing_64_ht, &fb->hash_node, fuse_backing_prm);
		WARN_ON(err);
#if IS_ENABLED(CONFIG_FS_DAX)
		if (fb->type == FUSE_BACKING_DAXDEV && fb->dax)
			dax_free_id = fb->dax->free_id;
#endif
	}
	fuse_backing_put(fb);
#if IS_ENABLED(CONFIG_FS_DAX)
	if (dax_free_id)
		wait_event_interruptible(fuse_dax_free_waitq,
					 !fuse_dax_free_id_pending(dax_free_id));
#endif

	return 0;
}

#if IS_ENABLED(CONFIG_FS_DAX)
static int fuse_dax_notify_failure(struct dax_device *daxdev, u64 offset, u64 len, int mf_flags)
{
	struct fuse_backing *fb = dax_holder(daxdev);
	struct fuse_conn *fc = NULL;

	if (!fb)
		return 0;

	WRITE_ONCE(fb->dax_error, true);
	if (!(mf_flags & MF_MEM_PRE_REMOVE) || !fb->dax)
		return 0;

	scoped_guard(rcu) {
		struct fuse_conn *tmp = READ_ONCE(fb->dax->fc);

		if (tmp && refcount_inc_not_zero(&tmp->count))
			fc = tmp;
	}

	if (fc) {
		fuse_ext_map_dax_revoke(fb->dax, fc);
		fuse_conn_put(fc);
	}

	return 0;
}

static const struct dax_holder_operations fuse_dax_holder_ops = {
	.notify_failure		= fuse_dax_notify_failure,
};
#endif /* CONFIG_FS_DAX */

static int fuse_backing_open_file(struct fuse_conn *fc, struct fuse_backing *fb, struct file *file)
{
	struct inode *inode = file_inode(file);
	struct dax_device *daxdev;
	int err;

	if (inode->i_sb->s_flags & SB_KERNMOUNT)
		return -EINVAL;

	switch (inode->i_mode & S_IFMT) {
	case S_IFREG:
		/* TODO: relax CAP_SYS_ADMIN once backing files are visible to lsof */
		if (!fc->passthrough || !capable(CAP_SYS_ADMIN))
			return -EPERM;

		if (inode->i_sb->s_stack_depth >= fc->max_stack_depth)
			return -ELOOP;

		fb->type = FUSE_BACKING_PATH;
		fb->path = file->f_path;
		path_get(&fb->path);
		fb->cred = get_current_cred();
		return 0;

	case S_IFCHR:
		if (!fc->passthrough || !fc->backing_id_64)
			return -EINVAL;

		if (!IS_ENABLED(CONFIG_FS_DAX) ||
		    !IS_REACHABLE(CONFIG_DEV_DAX_FSDEV))
			return -EINVAL;

		daxdev = fsdev_dax_from_file(file);
		if (!daxdev)
			return -EINVAL;

		err = -EPERM;
#if IS_ENABLED(CONFIG_FS_DAX)
		if (capable(CAP_SYS_RAWIO)) {
			struct fuse_dax_backing *dax;

			dax = kzalloc_obj(*dax);
			if (!dax) {
				put_dax(daxdev);
				return -ENOMEM;
			}
			dax->fb = fb;
			dax->fc = fc;
			dax->dax_dev = daxdev;
			dax->free_id = atomic64_inc_return(&fuse_dax_free_seq);
			dax->conn_id = fc->dax_conn_id;
			INIT_LIST_HEAD(&dax->free_entry);
			INIT_LIST_HEAD(&dax->inodes);
			INIT_LIST_HEAD(&dax->revoking_inodes);
			INIT_LIST_HEAD(&dax->evicting_inodes);
			INIT_LIST_HEAD(&dax->shared_refs);
			INIT_LIST_HEAD(&dax->shared_revoking);
			INIT_LIST_HEAD(&dax->shared_evicting);

			/*
			 * Initialize fb fields before fs_dax_get() publishes
			 * @fb as the dax_device holder so a concurrent
			 * fuse_dax_notify_failure() observes a valid fb->dax.
			 */
			fb->type = FUSE_BACKING_DAXDEV;
			fb->dax_dev = daxdev;
			fb->dax = dax;
			err = fs_dax_get(daxdev, fb, &fuse_dax_holder_ops);
			if (err == -EBUSY) {
				do {
					err = fuse_dax_wait_free_pending(daxdev);
					if (err)
						break;
					err = fs_dax_get(daxdev, fb,
							 &fuse_dax_holder_ops);
				} while (err == -EBUSY &&
					 fuse_dax_free_pending(daxdev));
			}
			if (err) {
				fb->dax = NULL;
				kfree(dax);
			} else {
				/*
				 * Pin fuse.ko until after fs_put_dax() drains
				 * any in-flight fuse_dax_notify_failure() and
				 * fuse_conn_put() completes.
				 */
				__module_get(THIS_MODULE);
			}
		}
#endif
		put_dax(daxdev);
		return err;

	case S_IFDIR:
		return -EISDIR;

	default:
		return -EINVAL;
	}
}

static struct fuse_backing *fuse_backing_new(struct fuse_conn *fc, int fd)
{
	struct fuse_backing *fb __free(kfree) = kzalloc_obj(*fb);
	int err;

	if (!fb)
		return ERR_PTR(-ENOMEM);

	CLASS(fd_raw, f)(fd);
	if (fd_empty(f))
		return ERR_PTR(-EBADF);

	err = fuse_backing_open_file(fc, fb, fd_file(f));
	if (err)
		return ERR_PTR(err);

	refcount_set(&fb->count, 1);

	return_ptr(fb);
}

int fuse_backing_open_64(struct fuse_conn *fc, struct fuse_backing_create_in *map)
{
	struct fuse_backing *fb;
	int res;

	if (map->padding || map->spare[0] || map->spare[1] || !map->backing_id)
		return -EINVAL;

	if (!fc->backing_id_64)
		return -EINVAL;

	fb = fuse_backing_new(fc, map->fd);
	if (IS_ERR(fb))
		return PTR_ERR(fb);

	fb->backing_id = map->backing_id;
	res = fuse_backing_add_64(fc, fb);
	if (res < 0)
		__fuse_backing_free(fb, false);

	return res;
}

int fuse_backing_open(struct fuse_conn *fc, struct fuse_backing_map *map)
{
	struct fuse_backing *fb = NULL;
	int res;

	pr_debug("%s: fd=%d flags=0x%x\n", __func__, map->fd, map->flags);

	res = -EINVAL;
	if (map->flags || map->padding)
		goto out;

	if (fc->backing_id_64)
		goto out;

	fb = fuse_backing_new(fc, map->fd);
	res = PTR_ERR(fb);
	if (!IS_ERR(fb)) {
		res = fuse_backing_id_alloc(fc, fb);
		if (res < 0) {
			__fuse_backing_free(fb, false);
			fb = NULL;
		}
	}
out:
	pr_debug("%s: fb=0x%p, ret=%i\n", __func__, fb, res);

	return res;
}

int fuse_backing_close(struct fuse_conn *fc, int backing_id)
{
	struct fuse_backing *fb = NULL;
	int err;

	pr_debug("%s: backing_id=%d\n", __func__, backing_id);

	if (fc->backing_id_64)
		return -EINVAL;

	/* TODO: relax CAP_SYS_ADMIN once backing files are visible to lsof */
	err = -EPERM;
	if (!fc->passthrough || !capable(CAP_SYS_ADMIN))
		goto out;

	err = -EINVAL;
	if (backing_id <= 0)
		goto out;

	err = -ENOENT;
	fb = fuse_backing_id_remove(fc, backing_id);
	if (!fb)
		goto out;

	fuse_backing_put(fb);
	err = 0;
out:
	pr_debug("%s: fb=0x%p, err=%i\n", __func__, fb, err);

	return err;
}

bool fuse_backing_is_dax(struct fuse_backing *fb)
{
	switch (fb->type) {
	case FUSE_BACKING_PATH:
		return false;
	case FUSE_BACKING_DAXDEV:
		return true;
	case FUSE_BACKING_EXTMAP:
		return fuse_ext_map_is_dax(fb);
	default:
		WARN_ON(1);
		return false;
	}
}

struct fuse_backing *fuse_backing_lookup(struct fuse_conn *fc, u64 backing_id)
{
	struct fuse_backing *fb;

	guard(rcu)();
	if (!fc->backing_id_64)
		fb = idr_find(&fc->backing_files_map, backing_id);
	else
		fb = rhashtable_lookup(&fc->backing_64_ht, &backing_id, fuse_backing_prm);

	return fuse_backing_get(fb);
}

static void fuse_backing_check_free(struct fuse_backing *fb)
{
	WARN_ON_ONCE(refcount_read(&fb->count) != 1);
	fuse_backing_free(fb);
}

static int fuse_backing_idr_free(int id, void *p, void *data)
{
	fuse_backing_check_free(p);
	return 0;
}

static void fuse_backing_rht_free(void *p, void *data)
{
	fuse_backing_check_free(p);
}

void fuse_backing_files_free(struct fuse_conn *fc)
{
	struct rhashtable_iter iter;
	struct fuse_backing *fb;

	if (!fc->backing_id_64) {
		idr_for_each(&fc->backing_files_map, fuse_backing_idr_free, NULL);
		idr_destroy(&fc->backing_files_map);
		return;
	}

	/*
	 * extents are referencing other backings, put these refs before
	 * destroying the backings themselves
	 */
	rhashtable_walk_enter(&fc->backing_64_ht, &iter);
	rhashtable_walk_start(&iter);
	while ((fb = rhashtable_walk_next(&iter))) {
		if (IS_ERR(fb)) {
			if (PTR_ERR(fb) == -EAGAIN)
				continue;
			break;
		}
		if (fb->type == FUSE_BACKING_EXTMAP && fb->extents) {
			rhashtable_walk_stop(&iter);
			fuse_ext_map_destroy(fb);
			rhashtable_walk_start(&iter);
		}
	}
	rhashtable_walk_stop(&iter);
	rhashtable_walk_exit(&iter);

	rhashtable_free_and_destroy(&fc->backing_64_ht, fuse_backing_rht_free, NULL);
}

void fuse_backing_files_init_64(struct fuse_conn *fc)
{
	rhashtable_init(&fc->backing_64_ht, &fuse_backing_prm);
}
