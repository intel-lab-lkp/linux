// SPDX-License-Identifier: GPL-2.0-only

#include "fuse_i.h"
#include <linux/pagemap.h>
#include <linux/iomap.h>
#include <linux/dax.h>
#include <linux/sort.h>
#include <linux/log2.h>
#include <linux/math64.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/wait.h>

struct fuse_iext {
	u64 start;
	u64 end; /* exclusive */
	struct fuse_backing *backing;
	u64 backing_offset;
};

void fuse_ext_map_destroy(struct fuse_backing *fb)
{
	unsigned int i;

	for (i = 0; i < fb->nr_extents; i++)
		fuse_backing_put(fb->extents[i].backing);

	kvfree(fb->dax_devs);
	fb->dax_devs = NULL;
	fb->nr_dax_devs = 0;
	kvfree(fb->extents);
	fb->extents = NULL;
	fb->nr_extents = 0;
}

/*
 * Resolve @offset to an extent.
 *
 * A uniform map (all extents the same length, contiguous from offset zero) is
 * resolved with a single array index.  A cyclic map is uniform by construction;
 * the index wraps and *ncycle is the number of complete cycles before @offset.
 * Only an irregular map needs a search: a binary search of the sorted array.
 */
static struct fuse_iext *fuse_find_extent(struct fuse_backing *fb, u64 offset,
					  u64 *ncycle)
{
	struct fuse_iext *ext = fb->extents;
	unsigned int lo, hi;
	u64 idx;

	*ncycle = 0;

	/* If the extents are uniform... */
	if (fb->ext_len) {
		idx = div64_u64(offset, fb->ext_len);

		if (fb->cycle_length) {
			u32 rem;

			*ncycle = div_u64_rem(idx, fb->nr_extents, &rem);
			idx = rem;
		} else if (idx >= fb->nr_extents) {
			return NULL;
		}
		return &ext[idx];
	}

	/* Extents are not uniform: binary search the extents array */
	lo = 0;
	hi = fb->nr_extents;
	while (lo < hi) {
		unsigned int mid = lo + (hi - lo) / 2;

		if (offset < ext[mid].start)
			hi = mid;
		else if (offset >= ext[mid].end)
			lo = mid + 1;
		else
			return &ext[mid];
	}

	return NULL;
}

static int fuse_add_extent(struct fuse_conn *fc, struct fuse_iext *new_fie,
			   struct fuse_extent *ext)
{
	loff_t end;
	u64 tmp;

	if (ext->reserved[0] || ext->reserved[1])
		return fuse_EIO("reserved fields set");

	if (!PAGE_ALIGNED(ext->offset) || !PAGE_ALIGNED(ext->length) || !PAGE_ALIGNED(ext->addr))
		return fuse_EIO("not page aligned");

	if (!ext->length)
		return fuse_EIO("zero sized extent");

	if (overflows_type(ext->offset, loff_t) ||
	    check_add_overflow(ext->offset, ext->length, &end) ||
	    check_add_overflow(ext->addr, ext->length, &tmp))
		return fuse_EIO("offset overflow");

	new_fie->backing = fuse_backing_lookup(fc, ext->backing_id);
	if (!new_fie->backing)
		return fuse_EIO("backing not found");

	if (new_fie->backing->type != FUSE_BACKING_DAXDEV) {
		fuse_backing_put(new_fie->backing);
		new_fie->backing = NULL;
		return fuse_EIO("backing is not dax device");
	}

	new_fie->start = ext->offset;
	new_fie->end = end;
	new_fie->backing_offset = ext->addr;

	return 0;
}

static int fuse_iext_cmp(const void *a, const void *b)
{
	const struct fuse_iext *x = a, *y = b;

	if (x->start < y->start)
		return -1;
	return x->start > y->start;
}

/*
 * fb has an array of extents;
 * - Sort it to guarantee they are in file offset order
 * - Check whether it is uniform (starts at ofs=0, all same size, no gaps)
 * - Validate if cyclic
 *
 * Array-based extent lists have better cache locality than a tree
 * (packed into cache lines). Uniform simple extent lists and all currently
 * valid cyclic extent lists can be indexed in O(1) at fault time. And
 * when search is needed, arrays can be bisected for balanced O(log2 n).
 */
#if IS_ENABLED(CONFIG_FS_DAX)
static int fuse_dax_ptr_cmp(const void *a, const void *b)
{
	const struct fuse_dax_backing *x =
		*(const struct fuse_dax_backing * const *)a;
	const struct fuse_dax_backing *y =
		*(const struct fuse_dax_backing * const *)b;

	if (x < y)
		return -1;
	return x > y;
}

static int fuse_ext_map_collect_dax_devs(struct fuse_backing *fb)
{
	struct fuse_dax_backing *first = fb->extents[0].backing->dax;
	struct fuse_dax_backing **tmp, **devs;
	unsigned int i, count = 0, unique = 0;
	bool uniform = true;

	for (i = 1; i < fb->nr_extents; i++) {
		if (fb->extents[i].backing->dax != first) {
			uniform = false;
			break;
		}
	}

	if (uniform) {
		fb->nr_dax_devs = first ? 1 : 0;
		return 0;
	}

	tmp = kvmalloc_array(fb->nr_extents, sizeof(*tmp), GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;

	for (i = 0; i < fb->nr_extents; i++) {
		struct fuse_dax_backing *dax = fb->extents[i].backing->dax;

		if (dax)
			tmp[count++] = dax;
	}

	if (!count) {
		kvfree(tmp);
		return 0;
	}

	sort(tmp, count, sizeof(*tmp), fuse_dax_ptr_cmp, NULL);
	for (i = 0; i < count; i++) {
		if (!unique || tmp[i] != tmp[unique - 1])
			tmp[unique++] = tmp[i];
	}

	if (unique == 1) {
		/*
		 * Only reached if some extents lacked dax metadata; keep a
		 * 1-element array so callers do not assume extents[0] holds it.
		 */
		devs = kvmalloc_array(1, sizeof(*devs), GFP_KERNEL);
		if (!devs) {
			kvfree(tmp);
			return -ENOMEM;
		}
		devs[0] = tmp[0];
		fb->dax_devs = devs;
		fb->nr_dax_devs = 1;
		kvfree(tmp);
		return 0;
	}

	devs = kvmalloc_array(unique, sizeof(*devs), GFP_KERNEL);
	if (!devs) {
		kvfree(tmp);
		return -ENOMEM;
	}

	memcpy(devs, tmp, unique * sizeof(*devs));
	kvfree(tmp);
	fb->dax_devs = devs;
	fb->nr_dax_devs = unique;
	return 0;
}
#else
static inline int fuse_ext_map_collect_dax_devs(struct fuse_backing *fb)
{
	return 0;
}
#endif

static int fuse_ext_map_finish(struct fuse_backing *fb, bool cyclic)
{
	struct fuse_iext *ext = fb->extents;
	unsigned int n = fb->nr_extents;
	unsigned int i;
	bool uniform;
	u64 len;

	sort(ext, n, sizeof(*ext), fuse_iext_cmp, NULL);

	len = ext[0].end - ext[0].start;
	uniform = ext[0].start == 0;

	/* Check for uniformity */
	for (i = 1; i < n; i++) {
		if (ext[i].start < ext[i - 1].end)
			return fuse_EIO("overlap");

		if (ext[i].start != ext[i - 1].end ||
		    ext[i].end - ext[i].start != len)
			uniform = false;
	}

	if (cyclic) {
		if (!uniform ||
		    check_mul_overflow(len, (u64)n, &fb->cycle_length))
			return -EINVAL;
	}

	if (uniform)
		fb->ext_len = len;

	return fuse_ext_map_collect_dax_devs(fb);
}

static int fuse_ext_map_iomap_begin(struct inode *inode, loff_t offset, loff_t length,
				    unsigned int flags, struct iomap *iomap, struct iomap *srcmap)
{
	struct fuse_backing *fb = fuse_inode_backing(get_fuse_inode(inode));
	struct fuse_iext *fie;
	u64 ncycle, seq_off, addr, tmp;
	loff_t ext_len;

	if (!fb || fb->type != FUSE_BACKING_EXTMAP)
		return fuse_EIO("missing or wrong type backing");

	fie = fuse_find_extent(fb, offset, &ncycle);
	if (!fie)
		return fuse_EIO("missing mapping");

	if (WARN_ON(fie->backing->type != FUSE_BACKING_DAXDEV))
		return fuse_EIO("wrong type backing for extent");

	if (READ_ONCE(fie->backing->dax_error)) {
		fuse_make_bad(inode);
		return fuse_EIO("dax error");
	}

	ext_len = fie->end - fie->start;
	seq_off = ncycle * fb->cycle_length;
	addr = fie->backing_offset;
	if (check_mul_overflow(ncycle, ext_len, &tmp) || check_add_overflow(addr, tmp, &addr))
		return fuse_EIO("extent address overflow");

	if (check_add_overflow(addr, ext_len, &tmp))
		return fuse_EIO("extent end overflow");

	iomap->offset = fie->start + seq_off;
	iomap->addr = addr;
	iomap->length = ext_len;
	iomap->dax_dev = fie->backing->dax_dev;
	iomap->type = IOMAP_MAPPED;
	iomap->flags = 0;

	return 0;
}

static DEFINE_IOMAP_ITER_NEXT(fuse_ext_map_iomap_next,
			      fuse_ext_map_iomap_begin);

static vm_fault_t fuse_ext_map_huge_fault(struct vm_fault *vmf, unsigned int order)
{
	struct inode *inode = file_inode(vmf->vma->vm_file);
	bool write_fault = (vmf->flags & FAULT_FLAG_WRITE) && (vmf->vma->vm_flags & VM_SHARED);
	vm_fault_t ret;
	unsigned long pfn;

	if (!IS_ENABLED(CONFIG_FS_DAX))
		return VM_FAULT_SIGBUS;

	if (WARN_ON_ONCE(!IS_DAX(inode)))
		return VM_FAULT_SIGBUS;

	if (write_fault) {
		sb_start_pagefault(inode->i_sb);
		file_update_time(vmf->vma->vm_file);
	}

	filemap_invalidate_lock_shared(inode->i_mapping);

	ret = dax_iomap_fault(vmf, order, &pfn, NULL, fuse_ext_map_iomap_next);
	if (ret & VM_FAULT_NEEDDSYNC)
		ret = dax_finish_sync_fault(vmf, order, pfn);

	filemap_invalidate_unlock_shared(inode->i_mapping);

	if (write_fault)
		sb_end_pagefault(inode->i_sb);

	return ret;
}

static vm_fault_t fuse_ext_map_fault(struct vm_fault *vmf)
{
	return fuse_ext_map_huge_fault(vmf, 0);
}

static const struct vm_operations_struct fuse_ext_map_vm_ops = {
	.fault		= fuse_ext_map_fault,
	.huge_fault	= fuse_ext_map_huge_fault,
	.page_mkwrite	= fuse_ext_map_fault,
	.pfn_mkwrite	= fuse_ext_map_fault,
};

static void fuse_rw_clamp(struct kiocb *iocb, struct iov_iter *ubuf)
{
	struct inode *inode = iocb->ki_filp->f_mapping->host;
	loff_t i_size = i_size_read(inode);
	loff_t max_count = iocb->ki_pos >= i_size ? 0 : i_size - iocb->ki_pos;

	if (iov_iter_count(ubuf) > max_count)
		iov_iter_truncate(ubuf, max_count);
}

ssize_t fuse_ext_map_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct inode *inode = iocb->ki_filp->f_mapping->host;
	ssize_t res;

	guard(rwsem_read)(&inode->i_rwsem);

	fuse_rw_clamp(iocb, to);

	if (!iov_iter_count(to))
		return 0;

	if (!IS_ENABLED(CONFIG_FS_DAX))
		return -EIO;

	res = dax_iomap_rw(iocb, to, fuse_ext_map_iomap_next);

	file_accessed(iocb->ki_filp);
	return res;
}

ssize_t fuse_ext_map_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	ssize_t res;

	res = generic_write_checks(iocb, from);
	if (res <= 0)
		return res;

	fuse_rw_clamp(iocb, from);

	if (!iov_iter_count(from))
		return -ENOSPC;

	res = kiocb_modified(iocb);
	if (res)
		return res;

	if (!IS_ENABLED(CONFIG_FS_DAX))
		return -EIO;

	return dax_iomap_rw(iocb, from, fuse_ext_map_iomap_next);
}

int fuse_ext_map_mmap(struct file *file, struct vm_area_struct *vma)
{
	file_accessed(file);
	vma->vm_ops = &fuse_ext_map_vm_ops;
	vm_flags_set(vma, VM_HUGEPAGE);
	return 0;
}

bool fuse_ext_map_is_dax(struct fuse_backing *fb)
{
	if (WARN_ON(fb->type != FUSE_BACKING_EXTMAP || !fb->nr_extents))
		return false;

	return fb->extents[0].backing->type == FUSE_BACKING_DAXDEV;
}

int fuse_ext_map_populate(struct fuse_conn *fc, struct fuse_notify_backing_map_out *arg,
			  struct fuse_extent *ext)
{
	struct fuse_backing *fb;
	unsigned int i;
	int err;

	if (!arg->backing_id)
		return fuse_EIO("invalid backing ID");

	if (!arg->num_extents)
		return fuse_EIO("no extents");

	/* Adding extents to an existing extmap backing is not yet supported */
	if (!(arg->flags & FUSE_BACKING_MAP_CREATE))
		return -EINVAL;

	fb = kzalloc_obj(*fb);
	if (!fb)
		return -ENOMEM;

	refcount_set(&fb->count, 1);
	fb->type = FUSE_BACKING_EXTMAP;
	fb->backing_id = arg->backing_id;

	err = -ENOMEM;
	fb->extents = kvzalloc_objs(*fb->extents, arg->num_extents);
	if (!fb->extents)
		goto err_put;

	for (i = 0; i < arg->num_extents; i++) {
		err = fuse_add_extent(fc, &fb->extents[i], &ext[i]);
		if (err)
			goto err_put;
		fb->nr_extents++;
	}

	err = fuse_ext_map_finish(fb, arg->flags & FUSE_BACKING_MAP_CYCLIC);
	if (err)
		goto err_put;

	err = fuse_backing_add_64(fc, fb);
	if (!err)
		return 0;

err_put:
	fuse_backing_put(fb);
	return err;
}

#if IS_ENABLED(CONFIG_FS_DAX)
/*
 * Sentinel for fi->dax_owner indicating that @fi has been associated with
 * multiple FUSE_BACKING_DAXDEV backings and its fi->dax_entry is the head of
 * a list of fuse_dax_inode_ref nodes.
 */
#define FUSE_DAX_OWNER_SHARED ((struct fuse_dax_backing *)-1UL)

struct fuse_dax_inode_ref {
	struct fuse_inode *fi;
	struct fuse_dax_backing *dax;
	struct list_head inode_entry;
	struct list_head dax_entry;
};

static struct workqueue_struct *fuse_dax_wq;
static atomic64_t fuse_dax_conn_seq = ATOMIC64_INIT(0);

int fuse_ext_map_dax_init(void)
{
	fuse_dax_wq = alloc_workqueue("fuse_dax", WQ_UNBOUND, 0);
	if (!fuse_dax_wq)
		return -ENOMEM;

	return 0;
}

void fuse_ext_map_dax_exit(void)
{
	destroy_workqueue(fuse_dax_wq);
	fuse_dax_wq = NULL;
}

void fuse_ext_map_dax_queue_work(struct work_struct *work)
{
	queue_work(fuse_dax_wq, work);
}

void fuse_ext_map_dax_conn_init(struct fuse_conn *fc)
{
	fc->dax_conn_id = atomic64_inc_return(&fuse_dax_conn_seq);
	spin_lock_init(&fc->dax_inodes_lock);
	init_waitqueue_head(&fc->dax_evict_waitq);
}

void fuse_ext_map_dax_inode_init(struct fuse_inode *fi)
{
	INIT_LIST_HEAD(&fi->dax_entry);
	fi->dax_owner = NULL;
}

static bool fuse_dax_need_wake(struct fuse_conn *fc)
{
	lockdep_assert_held(&fc->dax_inodes_lock);
	/*
	 * Paired with prepare_to_wait(&fc->dax_evict_waitq, ...) executed
	 * while holding fc->dax_inodes_lock in fuse_ext_map_dax_revoke().
	 */
	return waitqueue_active(&fc->dax_evict_waitq);
}

static bool fuse_dax_shared_has_ref(struct fuse_inode *fi,
				    struct fuse_dax_backing *dax)
{
	struct fuse_dax_inode_ref *ref;

	list_for_each_entry(ref, &fi->dax_entry, inode_entry) {
		if (ref->dax == dax)
			return true;
	}
	return false;
}

static struct fuse_dax_backing *fuse_ext_map_dax_dev(struct fuse_backing *fb,
						     unsigned int idx)
{
	if (fb->dax_devs)
		return fb->dax_devs[idx];
	return fb->extents[0].backing->dax;
}

bool fuse_ext_map_dax_need_attach(struct fuse_inode *fi,
				  struct fuse_backing *fb)
{
	if (!fb || fb->type != FUSE_BACKING_EXTMAP || !fb->nr_dax_devs)
		return false;

	if (!FUSE_IS_EXTMAP_DAX(&fi->inode))
		return false;

	/* O(1) lockless fast path for single-device extmap already owning @fi. */
	if (fb->nr_dax_devs == 1 &&
	    READ_ONCE(fi->dax_owner) == fuse_ext_map_dax_dev(fb, 0))
		return false;

	return true;
}

void fuse_ext_map_dax_free_attach(struct fuse_dax_attach_ctx *ctx)
{
	struct fuse_dax_inode_ref *ref, *tmp;

	list_for_each_entry_safe(ref, tmp, &ctx->pool, inode_entry) {
		list_del(&ref->inode_entry);
		kfree(ref);
	}
}

int fuse_ext_map_dax_prepare_attach(struct fuse_inode *fi,
				    struct fuse_backing *fb,
				    struct fuse_dax_attach_ctx *ctx,
				    bool force_pool)
{
	unsigned int needed = 0, i;

	INIT_LIST_HEAD(&ctx->pool);

	if (!fb || fb->type != FUSE_BACKING_EXTMAP || !fb->nr_dax_devs)
		return 0;

	if (!FUSE_IS_EXTMAP_DAX(&fi->inode))
		return 0;

	/*
	 * Zero-allocation fast path for first attach of a single-device
	 * extmap; otherwise pre-allocate up to nr_dax_devs + 1 refs (new
	 * devices plus one promotion ref for an existing single-device owner)
	 * so commit under fi->lock -> fc->dax_inodes_lock cannot fail.
	 */
	if (force_pool || fb->nr_dax_devs > 1 || READ_ONCE(fi->dax_owner))
		needed = fb->nr_dax_devs + 1;

	for (i = 0; i < needed; i++) {
		struct fuse_dax_inode_ref *ref = kzalloc_obj(*ref, GFP_KERNEL);

		if (!ref) {
			fuse_ext_map_dax_free_attach(ctx);
			return -ENOMEM;
		}
		list_add_tail(&ref->inode_entry, &ctx->pool);
	}

	return 0;
}

static struct fuse_dax_inode_ref *
fuse_dax_pop_pool_ref(struct fuse_dax_attach_ctx *ctx)
{
	struct fuse_dax_inode_ref *ref;

	ref = list_first_entry_or_null(&ctx->pool, struct fuse_dax_inode_ref,
				       inode_entry);
	if (ref)
		list_del_init(&ref->inode_entry);
	return ref;
}

int fuse_ext_map_dax_commit_attach(struct fuse_conn *fc, struct fuse_inode *fi,
				   struct fuse_backing *fb,
				   struct fuse_dax_attach_ctx *ctx,
				   bool *wake)
{
	unsigned int i;

	lockdep_assert_held(&fi->lock);
	*wake = false;

	if (!fb || fb->type != FUSE_BACKING_EXTMAP || !fb->nr_dax_devs)
		return 0;

	if (!FUSE_IS_EXTMAP_DAX(&fi->inode))
		return 0;

	spin_lock(&fc->dax_inodes_lock);
	/*
	 * If the zero-allocation path raced with another thread attaching a
	 * different single-device backing to @fi, bail out cleanly without
	 * mutating any state so the caller can allocate pool refs and retry.
	 */
	if (fb->nr_dax_devs == 1 && list_empty(&ctx->pool)) {
		struct fuse_dax_backing *dax = fuse_ext_map_dax_dev(fb, 0);
		struct fuse_dax_backing *owner = fi->dax_owner;

		if (dax && !dax->dead && owner && owner != dax) {
			spin_unlock(&fc->dax_inodes_lock);
			return -EAGAIN;
		}
	}

	for (i = 0; i < fb->nr_dax_devs; i++) {
		struct fuse_dax_backing *dax = fuse_ext_map_dax_dev(fb, i);
		struct fuse_dax_backing *owner;

		if (!dax || dax->dead)
			continue;

		owner = fi->dax_owner;
		if (!owner) {
			WRITE_ONCE(fi->dax_owner, dax);
			list_add_tail(&fi->dax_entry, &dax->inodes);
		} else if (owner != dax) {
			if (owner != FUSE_DAX_OWNER_SHARED) {
				struct fuse_dax_inode_ref *old_ref;

				old_ref = fuse_dax_pop_pool_ref(ctx);
				if (WARN_ON_ONCE(!old_ref)) {
					spin_unlock(&fc->dax_inodes_lock);
					return -EAGAIN;
				}
				list_del_init(&fi->dax_entry);
				old_ref->fi = fi;
				old_ref->dax = owner;
				list_add_tail(&old_ref->inode_entry,
					      &fi->dax_entry);
				list_add_tail(&old_ref->dax_entry,
					      &owner->shared_refs);
				WRITE_ONCE(fi->dax_owner,
					   FUSE_DAX_OWNER_SHARED);
				if (!mapping_empty(&fi->inode.i_data))
					set_bit(FUSE_I_DAX_STALE_MAP,
						&fi->state);
				if (fuse_dax_need_wake(fc))
					*wake = true;
			}
			if (!fuse_dax_shared_has_ref(fi, dax)) {
				struct fuse_dax_inode_ref *ref;

				ref = fuse_dax_pop_pool_ref(ctx);
				if (WARN_ON_ONCE(!ref)) {
					spin_unlock(&fc->dax_inodes_lock);
					return -EAGAIN;
				}
				ref->fi = fi;
				ref->dax = dax;
				list_add_tail(&ref->inode_entry,
					      &fi->dax_entry);
				list_add_tail(&ref->dax_entry,
					      &dax->shared_refs);
			}
		}
	}
	spin_unlock(&fc->dax_inodes_lock);

	return 0;
}

void fuse_ext_map_dax_wake_waiters(struct fuse_conn *fc)
{
	wake_up_all(&fc->dax_evict_waitq);
}

void fuse_ext_map_dax_inode_detach_map(struct fuse_inode *fi)
{
	if (READ_ONCE(fi->dax_owner) == FUSE_DAX_OWNER_SHARED &&
	    !mapping_empty(&fi->inode.i_data))
		set_bit(FUSE_I_DAX_STALE_MAP, &fi->state);
}

void fuse_ext_map_dax_inode_remove(struct fuse_conn *fc, struct fuse_inode *fi)
{
	LIST_HEAD(free_refs);
	struct fuse_dax_inode_ref *ref, *tmp;
	bool wake = false;

	if (!READ_ONCE(fi->dax_owner))
		return;

	spin_lock(&fc->dax_inodes_lock);
	if (fi->dax_owner == FUSE_DAX_OWNER_SHARED) {
		list_for_each_entry_safe(ref, tmp, &fi->dax_entry, inode_entry) {
			list_del_init(&ref->dax_entry);
			list_move(&ref->inode_entry, &free_refs);
		}
	} else if (fi->dax_owner) {
		list_del_init(&fi->dax_entry);
	}
	WRITE_ONCE(fi->dax_owner, NULL);
	wake = fuse_dax_need_wake(fc);
	spin_unlock(&fc->dax_inodes_lock);

	list_for_each_entry_safe(ref, tmp, &free_refs, inode_entry) {
		list_del(&ref->inode_entry);
		kfree(ref);
	}

	if (wake)
		wake_up_all(&fc->dax_evict_waitq);
}

static void fuse_wait_dax_page(struct inode *inode)
{
	filemap_invalidate_unlock(inode->i_mapping);
	schedule();
	filemap_invalidate_lock(inode->i_mapping);
}

static void fuse_ext_map_dax_break_range(struct inode *inode,
					 loff_t start, loff_t end,
					 bool clear_stale_map)
{
	filemap_invalidate_lock(inode->i_mapping);
	if (!mapping_empty(inode->i_mapping)) {
		while (dax_break_layout(inode, start, end,
					signal_pending(current) ?
					NULL : fuse_wait_dax_page)) {
			/*
			 * dax_break_layout() only fails with -ERESTARTSYS when
			 * signal_pending(current) is set while a page is still
			 * pinned.  Device removal cannot abort with live DAX
			 * entries, so drop invalidate_lock to let multi-page
			 * GUP holders make progress and sleep uninterruptibly
			 * before rechecking.
			 */
			filemap_invalidate_unlock(inode->i_mapping);
			schedule_timeout_uninterruptible(1);
			filemap_invalidate_lock(inode->i_mapping);
		}
	}
	if (clear_stale_map)
		clear_bit(FUSE_I_DAX_STALE_MAP, &get_fuse_inode(inode)->state);
	filemap_invalidate_unlock(inode->i_mapping);
}

static struct fuse_backing *fuse_inode_backing_get(struct fuse_inode *fi)
{
	guard(spinlock)(&fi->lock);
	return fuse_backing_get(fuse_inode_backing(fi));
}

static void fuse_ext_map_dax_revoke_cyclic(struct inode *inode,
					   struct fuse_backing *fb_extmap,
					   struct fuse_backing *fb)
{
	pgoff_t idx = 0;

	/*
	 * Barrier against in-flight faults that checked fb->dax_error before
	 * WRITE_ONCE(fb->dax_error, true) so every populated entry for @fb is
	 * visible in i_pages before we scan.
	 */
	filemap_invalidate_lock(inode->i_mapping);
	filemap_invalidate_unlock(inode->i_mapping);

	for (;;) {
		struct fuse_iext *fie;
		u64 ncycle, seq_off, start, end, off;

		rcu_read_lock();
		if (!xa_find(&inode->i_mapping->i_pages, &idx, ULONG_MAX,
			     XA_PRESENT)) {
			rcu_read_unlock();
			break;
		}
		rcu_read_unlock();

		if (idx > (pgoff_t)(LLONG_MAX >> PAGE_SHIFT)) {
			fuse_ext_map_dax_break_range(inode, 0, LLONG_MAX,
						     false);
			break;
		}

		off = (u64)idx << PAGE_SHIFT;
		fie = fuse_find_extent(fb_extmap, off, &ncycle);
		if (!fie)
			break;

		if (check_mul_overflow(ncycle, fb_extmap->cycle_length, &seq_off) ||
		    check_add_overflow(fie->start, seq_off, &start) ||
		    check_add_overflow(fie->end, seq_off, &end) ||
		    end <= start || end - 1 > LLONG_MAX) {
			fuse_ext_map_dax_break_range(inode, 0, LLONG_MAX,
						     false);
			break;
		}

		if (fie->backing == fb)
			fuse_ext_map_dax_break_range(inode, start, end - 1,
						     false);

		if ((end >> PAGE_SHIFT) <= idx || (end >> PAGE_SHIFT) > ULONG_MAX)
			break;
		idx = end >> PAGE_SHIFT;
		cond_resched();
	}
}

static void fuse_ext_map_dax_revoke_shared_inode(struct inode *inode,
						 struct fuse_backing *fb)
{
	struct fuse_inode *fi = get_fuse_inode(inode);
	struct fuse_backing *fb_extmap;
	bool has_fb = false;
	bool all_fb = true;
	unsigned int i;

	fb_extmap = fuse_inode_backing_get(fi);
	if (!fb_extmap || fb_extmap->type != FUSE_BACKING_EXTMAP ||
	    test_bit(FUSE_I_DAX_STALE_MAP, &fi->state)) {
		fuse_ext_map_dax_break_range(inode, 0, LLONG_MAX, true);
		fuse_backing_put(fb_extmap);
		return;
	}

	for (i = 0; i < fb_extmap->nr_extents; i++) {
		if (fb_extmap->extents[i].backing == fb)
			has_fb = true;
		else
			all_fb = false;
	}

	if (!has_fb) {
		fuse_backing_put(fb_extmap);
		return;
	}

	if (all_fb) {
		fuse_ext_map_dax_break_range(inode, 0, LLONG_MAX, true);
	} else if (fb_extmap->cycle_length) {
		fuse_ext_map_dax_revoke_cyclic(inode, fb_extmap, fb);
	} else {
		for (i = 0; i < fb_extmap->nr_extents; i++) {
			struct fuse_iext *fie = &fb_extmap->extents[i];

			if (fie->backing != fb)
				continue;
			fuse_ext_map_dax_break_range(inode, fie->start,
						     fie->end - 1, false);
			cond_resched();
		}
	}

	fuse_backing_put(fb_extmap);
}

static void fuse_ext_map_dax_put_mount_active(struct fuse_mount *fm)
{
	rcu_read_lock();
	if (atomic_dec_and_test(&fm->dax_revoke_active))
		wake_up_var(&fm->dax_revoke_active);
	rcu_read_unlock();
}

void fuse_ext_map_dax_wait_revoke(struct fuse_mount *fm)
{
	wait_var_event(&fm->dax_revoke_active,
		       !atomic_read(&fm->dax_revoke_active));
}

/*
 * Unmap user VMAs, drain in-flight faults and GUP/DMA pins, and clear DAX
 * XArray entries on all extmap-DAX inodes backed by @dax while the device's
 * vmemmap is still alive.  Wait for any inodes already undergoing eviction or
 * superblock teardown to finish dax_break_layout_final() before returning.
 */
void fuse_ext_map_dax_revoke(struct fuse_dax_backing *dax,
			     struct fuse_conn *fc)
{
	WRITE_ONCE(dax->fb->dax_error, true);

	spin_lock(&fc->dax_inodes_lock);
	WRITE_ONCE(dax->dead, true);
	spin_unlock(&fc->dax_inodes_lock);

	/* Phase 1: single-device inodes exclusively owned by @dax (O(N)). */
	for (;;) {
		struct fuse_inode *fi;
		struct fuse_inode *first_will_free = NULL;
		struct fuse_mount *fm = NULL;
		struct inode *inode = NULL;
		bool wait_will_free = false;

		down_read(&fc->killsb);
		spin_lock(&fc->dax_inodes_lock);
		while ((fi = list_first_entry_or_null(&dax->inodes,
						      struct fuse_inode,
						      dax_entry))) {
			if (fi == first_will_free)
				break;

			/*
			 * Once fuse_sb_destroy() has finished
			 * fuse_conn_destroy() and is about to enter
			 * kill_anon_super() / kill_block_super(), evict_inodes()
			 * is tearing down all inodes on this mount.  Avoid
			 * igrab() (which would cause busy inodes after unmount)
			 * and wait for fuse_evict_inode() to finish instead.
			 */
			fm = get_fuse_mount(&fi->inode);
			if (fm->dax_unmounting) {
				list_move_tail(&fi->dax_entry,
					       &dax->evicting_inodes);
				continue;
			}

			inode = igrab(&fi->inode);
			if (inode) {
				atomic_inc(&fm->dax_revoke_active);
				list_move_tail(&fi->dax_entry,
					       &dax->revoking_inodes);
				break;
			}

			if (inode_state_read_once(&fi->inode) & I_FREEING) {
				list_move_tail(&fi->dax_entry,
					       &dax->evicting_inodes);
			} else {
				if (!first_will_free)
					first_will_free = fi;
				list_move_tail(&fi->dax_entry, &dax->inodes);
				wait_will_free = true;
			}
		}

		if (!inode) {
			bool wait_pending = !list_empty(&dax->evicting_inodes) ||
					    !list_empty(&dax->revoking_inodes);
			DEFINE_WAIT(wait);

			if (!wait_pending && !wait_will_free) {
				spin_unlock(&fc->dax_inodes_lock);
				up_read(&fc->killsb);
				break;
			}

			prepare_to_wait(&fc->dax_evict_waitq, &wait,
					TASK_UNINTERRUPTIBLE);
			spin_unlock(&fc->dax_inodes_lock);
			up_read(&fc->killsb);
			if (wait_will_free)
				schedule_timeout(1);
			else
				schedule();
			finish_wait(&fc->dax_evict_waitq, &wait);
			continue;
		}
		spin_unlock(&fc->dax_inodes_lock);
		up_read(&fc->killsb);

		fuse_ext_map_dax_break_range(inode, 0, LLONG_MAX, false);

		{
			bool wake = false;

			spin_lock(&fc->dax_inodes_lock);
			fi = get_fuse_inode(inode);
			if (fi->dax_owner == dax) {
				list_del_init(&fi->dax_entry);
				WRITE_ONCE(fi->dax_owner, NULL);
				wake = fuse_dax_need_wake(fc);
			}
			spin_unlock(&fc->dax_inodes_lock);
			if (wake)
				wake_up_all(&fc->dax_evict_waitq);
		}

		iput(inode);
		fuse_ext_map_dax_put_mount_active(fm);
		cond_resched();
	}

	/* Phase 2: multi-device / striped inodes referencing @dax (O(N)). */
	for (;;) {
		struct fuse_dax_inode_ref *ref;
		struct fuse_dax_inode_ref *first_will_free = NULL;
		struct fuse_mount *fm = NULL;
		struct inode *inode = NULL;
		bool wait_will_free = false;

		down_read(&fc->killsb);
		spin_lock(&fc->dax_inodes_lock);
		while ((ref = list_first_entry_or_null(&dax->shared_refs,
						       struct fuse_dax_inode_ref,
						       dax_entry))) {
			struct fuse_inode *fi = ref->fi;

			if (ref == first_will_free)
				break;

			fm = get_fuse_mount(&fi->inode);
			if (fm->dax_unmounting) {
				list_move_tail(&ref->dax_entry,
					       &dax->shared_evicting);
				continue;
			}

			inode = igrab(&fi->inode);
			if (inode) {
				atomic_inc(&fm->dax_revoke_active);
				list_move_tail(&ref->dax_entry,
					       &dax->shared_revoking);
				break;
			}

			if (inode_state_read_once(&fi->inode) & I_FREEING) {
				list_move_tail(&ref->dax_entry,
					       &dax->shared_evicting);
			} else {
				if (!first_will_free)
					first_will_free = ref;
				list_move_tail(&ref->dax_entry,
					       &dax->shared_refs);
				wait_will_free = true;
			}
		}

		if (!inode) {
			bool wait_pending = !list_empty(&dax->shared_evicting) ||
					    !list_empty(&dax->shared_revoking);
			DEFINE_WAIT(wait);

			if (!wait_pending && !wait_will_free) {
				spin_unlock(&fc->dax_inodes_lock);
				up_read(&fc->killsb);
				break;
			}

			prepare_to_wait(&fc->dax_evict_waitq, &wait,
					TASK_UNINTERRUPTIBLE);
			spin_unlock(&fc->dax_inodes_lock);
			up_read(&fc->killsb);
			if (wait_will_free)
				schedule_timeout(1);
			else
				schedule();
			finish_wait(&fc->dax_evict_waitq, &wait);
			continue;
		}
		spin_unlock(&fc->dax_inodes_lock);
		up_read(&fc->killsb);

		fuse_ext_map_dax_revoke_shared_inode(inode, dax->fb);

		{
			bool wake;

			spin_lock(&fc->dax_inodes_lock);
			list_del_init(&ref->dax_entry);
			list_del_init(&ref->inode_entry);
			wake = fuse_dax_need_wake(fc);
			spin_unlock(&fc->dax_inodes_lock);
			kfree(ref);
			if (wake)
				wake_up_all(&fc->dax_evict_waitq);
		}

		iput(inode);
		fuse_ext_map_dax_put_mount_active(fm);
		cond_resched();
	}
}
#endif /* CONFIG_FS_DAX */
