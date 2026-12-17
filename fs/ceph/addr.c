// SPDX-License-Identifier: GPL-2.0
#include <linux/ceph/ceph_debug.h>

#include <linux/backing-dev.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/swap.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include <linux/folio_batch.h>
#include <linux/task_io_accounting_ops.h>
#include <linux/signal.h>
#include <linux/iversion.h>
#include <linux/ktime.h>
#include <linux/netfs.h>
#include <trace/events/netfs.h>

#include "super.h"
#include "mds_client.h"
#include "cache.h"
#include "metric.h"
#include "subvolume_metrics.h"
#include "crypto.h"
#include <linux/ceph/osd_client.h>
#include <linux/ceph/striper.h>

/*
 * Ceph address space ops.
 *
 * There are a few funny things going on here.
 *
 * The folio->private field is used to reference a struct
 * ceph_snap_context for _every_ dirty folio.  This indicates which
 * snapshot the folio was logically dirtied in, and thus which snap
 * context needs to be associated with the osd write during writeback.
 *
 * Similarly, struct ceph_inode_info maintains a set of counters to
 * count dirty pages on the inode.  In the absence of snapshots,
 * i_wrbuffer_ref == i_wrbuffer_ref_head == the dirty page count.
 *
 * When a snapshot is taken (that is, when the client receives
 * notification that a snapshot was taken), each inode with caps and
 * with dirty pages (dirty pages implies there is a cap) gets a new
 * ceph_cap_snap in the i_cap_snaps list (which is sorted in ascending
 * order, new snaps go to the tail).  The i_wrbuffer_ref_head count is
 * moved to capsnap->dirty. (Unless a sync write is currently in
 * progress.  In that case, the capsnap is said to be "pending", new
 * writes cannot start, and the capsnap isn't "finalized" until the
 * write completes (or fails) and a final size/mtime for the inode for
 * that snap can be settled upon.)  i_wrbuffer_ref_head is reset to 0.
 *
 * On writeback, we must submit writes to the osd IN SNAP ORDER.  So,
 * we look for the first capsnap in i_cap_snaps and write out pages in
 * that snap context _only_.  Then we move on to the next capsnap,
 * eventually reaching the "live" or "head" context (i.e., pages that
 * are not yet snapped) and are writing the most recently dirtied
 * pages.
 *
 * Invalidate and so forth must take care to ensure the dirty page
 * accounting is preserved.
 */

#define CONGESTION_ON_THRESH(congestion_kb) (congestion_kb >> (PAGE_SHIFT-10))
#define CONGESTION_OFF_THRESH(congestion_kb)				\
	(CONGESTION_ON_THRESH(congestion_kb) -				\
	 (CONGESTION_ON_THRESH(congestion_kb) >> 2))

static int ceph_netfs_check_write_begin(struct file *file, uoff_t pos, unsigned int len,
					struct folio **foliop, void **_fsdata);

/*
 * With lazy I/O several clients buffer writes to one file, and the bytes
 * of a page around what this client wrote may be stale here: another
 * client's data, or zeros beyond what this client knows as EOF.  A page
 * that a lazy I/O write dirtied only part of therefore carries the dirty
 * byte range with its snap context, so that writeback sends only those
 * bytes: folio->private then points to a struct ceph_dirty_range, tagged
 * with CEPH_FOLIO_DIRTY_RANGE.  (Bit 0 is netfs's NETFS_FOLIO_INFO.)  A
 * folio without one is dirty as a whole.
 *
 * A folio that may be pinned for writing (GUP) never starts a range.
 *
 * The range is set up, changed and read with the folio locked, except
 * that a folio may be dirtied again without the lock (GUP), and the
 * writeback waiters peek at the snap context of folios under writeback:
 * those only set ->whole or read ->snapc, under RCU.
 */
#define CEPH_FOLIO_DIRTY_RANGE	0x2UL

struct ceph_dirty_range {
	struct ceph_snap_context *snapc;
	unsigned int start, end;	/* dirty bytes within the folio */
	bool whole;			/* dirtied as a whole after all */
	struct folio *base;		/* see ceph_folio_keep_base() */
	struct folio *sent;		/* see ceph_kept_snap() */
	/* of a kept folio: bytes write() put in it, see ceph_kept_mark() */
	unsigned int wstart, wend;
	struct rcu_head rcu;
};

static inline struct ceph_dirty_range *__ceph_dirty_range(const void *priv)
{
	if (!((unsigned long)priv & CEPH_FOLIO_DIRTY_RANGE))
		return NULL;
	return (void *)((unsigned long)priv & ~CEPH_FOLIO_DIRTY_RANGE);
}

/* With the folio locked, or under rcu_read_lock() */
static inline
struct ceph_snap_context *ceph_folio_snap_context(const struct folio *folio)
{
	void *priv = READ_ONCE(folio->private);
	struct ceph_dirty_range *dr = __ceph_dirty_range(priv);

	return dr ? dr->snapc : priv;
}

/* Detach the snap context of a folio, and drop its dirty range. */
static struct ceph_snap_context *ceph_folio_detach_snapc(struct folio *folio)
{
	void *priv = folio_detach_private(folio);
	struct ceph_dirty_range *dr = __ceph_dirty_range(priv);
	struct ceph_snap_context *snapc;

	if (!dr)
		return priv;
	snapc = dr->snapc;
	if (dr->base)
		folio_put(dr->base);
	WARN_ON_ONCE(dr->sent);
	kfree_rcu(dr, rcu);
	return snapc;
}

/*
 * A store through a shared mapping may dirty a folio without the buffer
 * cap (Fb), when other clients have the file open for writing too (the
 * MDS has its filelock in MIX).  Other clients may then write to the
 * file, in this folio too, without this client knowing: its folio is
 * stale, and writing it back whole would overwrite what they wrote,
 * even after their write completed.
 *
 * So keep a copy of the folio as it was when it got dirty (it then gets
 * write-protected again before it is written back, so a later store
 * comes back here), and write back only what this client changed in it:
 * ceph_write_kept().
 *
 * The copy is what this client last knew of the file, for the bytes it
 * did not change: whatever else changes the folio changes the copy too
 * (ceph_folio_zero_kept()), and the copy takes what is written back
 * (ceph_kept_written()).  A write() into the folio once Fb is back is
 * noted as changed whatever its value (ceph_kept_mark()).
 *
 * With the folio locked, after it has just been dirtied, as a whole.  If
 * the memory for the copy cannot be had, the folio goes out whole, as
 * it always did.
 */
static void ceph_folio_keep_base(struct folio *folio)
{
	struct ceph_dirty_range *dr;
	struct folio *base;
	unsigned int nofs;

	if (WARN_ON_ONCE(__ceph_dirty_range(folio->private) ||
			 !folio->private))
		return;

	/* charged to the task that dirties the folio, like the folio itself */
	nofs = memalloc_nofs_save();
	base = folio_alloc(GFP_KERNEL_ACCOUNT, folio_order(folio));
	dr = kmalloc_obj(*dr, GFP_KERNEL_ACCOUNT);
	memalloc_nofs_restore(nofs);
	if (!base || !dr) {
		if (base)
			folio_put(base);
		kfree(dr);
		return;
	}
	folio_copy(base, folio);
	dr->snapc = folio_get_private(folio);
	dr->start = 0;
	dr->end = folio_size(folio);
	dr->whole = true;
	dr->base = base;
	dr->sent = NULL;
	dr->wstart = 0;
	dr->wend = 0;
	folio_change_private(folio,
			     (void *)((unsigned long)dr | CEPH_FOLIO_DIRTY_RANGE));
}

/* With the folio locked */
static struct folio *ceph_folio_base(const struct folio *folio)
{
	struct ceph_dirty_range *dr = __ceph_dirty_range(folio->private);

	return dr ? dr->base : NULL;
}

/*
 * Bytes @off~@len of the locked kept @folio were written by write(): they
 * go out as changed whatever their value, even if it is what the copy
 * holds (other clients may have written there since).  Noted beside the
 * copy, not in it: a later store may give a byte any value.
 */
static void ceph_kept_mark(struct ceph_dirty_range *dr, unsigned int off,
			   unsigned int len)
{
	if (dr->wstart >= dr->wend) {
		dr->wstart = off;
		dr->wend = off + len;
	} else {
		dr->wstart = min(dr->wstart, off);
		dr->wend = max(dr->wend, off + len);
	}
}

/* Whether byte @off of the locked kept folio of @dr counts as changed */
static inline bool ceph_kept_marked(const struct ceph_dirty_range *dr,
				    size_t off)
{
	return off >= dr->wstart && off < dr->wend;
}

/*
 * Before the locked kept @folio is compared with its copy and sent.  A
 * pinned page (GUP) of it may be written to without the folio lock, at
 * any time: while its changes are looked for, while a request reads it,
 * after that.  So the bytes of a pinned folio that are compared, sent and
 * taken into the copy all come from one image of it, taken here: what
 * the copy takes is then exactly what the OSDs got.  What is stored
 * through the pin after this differs from the image, and goes out the
 * next time (ceph_kept_pending()).  A folio that is not pinned cannot
 * change: it is locked, and write-protected since it was cleaned.
 *
 * -ENOMEM if the image cannot be had: nothing may be sent of the folio
 * then, for what the OSDs got would not be known.
 */
static int ceph_kept_snap(struct folio *folio)
{
	struct ceph_dirty_range *dr = __ceph_dirty_range(folio->private);
	struct folio *snap;

	if (!folio_maybe_dma_pinned(folio))
		return 0;
	snap = folio_alloc(GFP_NOFS, folio_order(folio));
	if (!snap)
		return -ENOMEM;
	folio_copy(snap, folio);
	dr->sent = snap;
	return 0;
}

/* The image of the locked kept @folio that is compared and sent */
static struct folio *ceph_kept_src(struct folio *folio)
{
	struct ceph_dirty_range *dr = __ceph_dirty_range(folio->private);

	return dr->sent ?: folio;
}

static void ceph_kept_snap_put(struct folio *folio)
{
	struct ceph_dirty_range *dr = __ceph_dirty_range(folio->private);

	if (dr->sent) {
		folio_put(dr->sent);
		dr->sent = NULL;
	}
}

/* Bytes @off~@len of the folio of @dr are on the OSDs now */
static void ceph_kept_unmark(struct ceph_dirty_range *dr, size_t off,
			     size_t len)
{
	if (dr->wstart >= dr->wend || off >= dr->wend ||
	    off + len <= dr->wstart)
		return;
	if (off <= dr->wstart)
		dr->wstart = min_t(size_t, off + len, dr->wend);
	else if (off + len >= dr->wend)
		dr->wend = off;
	/* else written in the middle only: all of it goes out again */
}

/*
 * Bytes @off~@len of the run of folios @folios[@first..] (from the start
 * of the run) are on the OSDs now: take them into the copies, so that
 * they are not sent again should the folios have to be written back
 * again (after an error in another request, or as they are pinned).
 * From the image that was sent: ceph_kept_snap().
 */
static void ceph_kept_written(struct folio **folios, int first,
			      size_t off, size_t len)
{
	int f = first;

	while (len) {
		struct folio *folio = folios[f];
		size_t fsize = folio_size(folio), n;

		if (off >= fsize) {
			off -= fsize;
			f++;
			continue;
		}
		n = min(len, fsize - off);
		memcpy_folio(ceph_folio_base(folio), off, ceph_kept_src(folio),
			     off, n);
		ceph_kept_unmark(__ceph_dirty_range(folio->private), off, n);
		off = 0;
		len -= n;
		f++;
	}
}

/*
 * Whether the first @len bytes of the locked kept @folio still hold
 * changes of this client that are not on the OSDs (not in the copy).
 */
static bool ceph_kept_pending(struct folio *folio, size_t len)
{
	struct ceph_dirty_range *dr = __ceph_dirty_range(folio->private);
	struct folio *base = dr->base;
	size_t off = 0;
	bool diff = dr->wstart < dr->wend && dr->wstart < len;

	while (off < len && !diff) {
		size_t n = min_t(size_t, len - off, PAGE_SIZE);
		const u8 *cur = kmap_local_folio(folio, off);
		const u8 *b = kmap_local_folio(base, off);

		diff = memcmp(cur, b, n);
		kunmap_local(b);
		kunmap_local(cur);
		off += n;
	}
	return diff;
}

/*
 * Bytes @off~@len of the locked @folio were zeroed in the page cache, as
 * the file was there (a hole punched, or a truncate): zero them in the
 * copy kept of it too, or ceph_write_kept() would take them for bytes
 * this client changed, and write zeros over what other clients may have
 * written there since.
 */
void ceph_folio_zero_kept(struct folio *folio, size_t off, size_t len)
{
	struct folio *base = ceph_folio_base(folio);

	if (base) {
		folio_zero_range(base, off, len);
		/* what the file holds there now */
		ceph_kept_unmark(__ceph_dirty_range(folio->private), off, len);
	}
}

/*
 * Drop the dirty state of a folio that will not be written back, with
 * the folio locked: its snap context and dirty range, its Fb cap ref and
 * its count in the dirty folios that umount waits for.  The caller has
 * cleared the dirty flag already, or is about to (invalidate_folio).
 *
 * E.g. every dirty byte of a lazy I/O folio lies beyond EOF now: there
 * is nothing to write back, and the bytes in front of its dirty range
 * are not this client's to send.
 */
static void ceph_folio_drop_dirty(struct inode *inode, struct folio *folio)
{
	struct ceph_mds_client *mdsc = ceph_sb_to_mdsc(inode->i_sb);
	struct ceph_snap_context *snapc = ceph_folio_detach_snapc(folio);

	ceph_put_wrbuffer_cap_refs(ceph_inode(inode), 1, snapc);
	ceph_put_snap_context(snapc);

	if (atomic64_dec_return(&mdsc->dirty_folios) <= 0) {
		wake_up_all(&mdsc->flush_end_wq);
		WARN_ON(atomic64_read(&mdsc->dirty_folios) < 0);
	}
}

/* The bytes of a dirty folio that writeback sends: [*start, *end) */
static void ceph_folio_dirty_range(const struct folio *folio,
				   size_t *start, size_t *end)
{
	struct ceph_dirty_range *dr = __ceph_dirty_range(folio->private);

	if (dr && !READ_ONCE(dr->whole)) {
		*start = dr->start;
		*end = dr->end;
	} else {
		*start = 0;
		*end = folio_size(folio);
	}
}

/* Any byte of the folio may be dirty now (mmap or GUP writes). */
static void ceph_folio_dirty_whole(struct folio *folio)
{
	struct ceph_dirty_range *dr;

	rcu_read_lock();
	dr = __ceph_dirty_range(READ_ONCE(folio->private));
	if (dr)
		WRITE_ONCE(dr->whole, true);
	rcu_read_unlock();
}

/*
 * Note a write of @copied bytes at @pos into @folio, which it has just
 * dirtied; @was_dirty: the folio already was dirty before; @lazy: the
 * write came through a lazy I/O open; *@prealloc: a range to use instead
 * of allocating one, taken (set to NULL) if used.
 *
 * Only a lazy I/O write starts a range: without lazy I/O this client
 * holds the buffer cap, the rest of the page is current, and it may go
 * out whole, as it always did.  A later write of any kind widens an
 * existing range.  Nothing to save if the write covers the whole folio:
 * not even up to the local EOF, which may be stale while other clients
 * write beyond it.
 */
static void ceph_folio_note_write(struct inode *inode, struct folio *folio,
				  bool was_dirty, loff_t pos,
				  unsigned int copied, bool lazy,
				  struct ceph_dirty_range **prealloc)
{
	struct ceph_dirty_range *dr = __ceph_dirty_range(folio->private);
	unsigned int start = offset_in_folio(folio, pos);
	unsigned int end = start + copied;

	if (!copied || IS_ENCRYPTED(inode))
		return;
	if (was_dirty) {
		/* a whole dirty folio stays whole */
		if (dr) {
			dr->start = min(dr->start, start);
			dr->end = max(dr->end, end);
			/* written, whatever the value: see ceph_kept_mark() */
			if (dr->base)
				ceph_kept_mark(dr, start, copied);
		}
		return;
	}
	if (!lazy)
		return;

	/* a folio that was clean has just got its plain snap context */
	if (WARN_ON_ONCE(dr || !folio->private))
		return;
	if (!start && end >= folio_size(folio))
		return;
	dr = *prealloc;
	*prealloc = NULL;
	if (!dr)
		dr = kmalloc_obj(*dr, GFP_NOFS);
	if (!dr)
		return;		/* then it all goes out */
	dr->snapc = folio_get_private(folio);
	dr->start = start;
	dr->end = end;
	dr->whole = false;
	dr->base = NULL;
	dr->sent = NULL;
	dr->wstart = 0;
	dr->wend = 0;
	folio_change_private(folio,
			     (void *)((unsigned long)dr | CEPH_FOLIO_DIRTY_RANGE));
}

/*
 * Dirty a page.  Optimistically adjust accounting, on the assumption
 * that we won't race with invalidate.  If we do, readjust.
 */
static bool ceph_dirty_folio(struct address_space *mapping, struct folio *folio)
{
	struct inode *inode = mapping->host;
	struct ceph_client *cl = ceph_inode_to_client(inode);
	struct ceph_mds_client *mdsc = ceph_sb_to_mdsc(inode->i_sb);
	struct ceph_inode_info *ci;
	struct ceph_snap_context *snapc;

	if (folio_test_dirty(folio)) {
		doutc(cl, "%llx.%llx %p idx %lu -- already dirty\n",
		      ceph_vinop(inode), folio, folio->index);
		VM_BUG_ON_FOLIO(!folio_test_private(folio), folio);
		/*
		 * Someone other than ceph_write_end() (which doesn't call
		 * this on a dirty folio) dirtied it again, e.g. through a
		 * GUP pin: that may be any byte of it.
		 */
		ceph_folio_dirty_whole(folio);
		return false;
	}

	atomic64_inc(&mdsc->dirty_folios);

	ci = ceph_inode(inode);

	/* dirty the head */
	spin_lock(&ci->i_ceph_lock);
	if (__ceph_have_pending_cap_snap(ci)) {
		struct ceph_cap_snap *capsnap =
				list_last_entry(&ci->i_cap_snaps,
						struct ceph_cap_snap,
						ci_item);
		snapc = ceph_get_snap_context(capsnap->context);
		capsnap->dirty_pages++;
	} else {
		BUG_ON(!ci->i_head_snapc);
		snapc = ceph_get_snap_context(ci->i_head_snapc);
		++ci->i_wrbuffer_ref_head;
	}
	if (ci->i_wrbuffer_ref == 0)
		ihold(inode);
	++ci->i_wrbuffer_ref;
	doutc(cl, "%llx.%llx %p idx %lu head %d/%d -> %d/%d "
	      "snapc %p seq %lld (%d snaps)\n",
	      ceph_vinop(inode), folio, folio->index,
	      ci->i_wrbuffer_ref-1, ci->i_wrbuffer_ref_head-1,
	      ci->i_wrbuffer_ref, ci->i_wrbuffer_ref_head,
	      snapc, snapc->seq, snapc->num_snaps);
	spin_unlock(&ci->i_ceph_lock);

	/*
	 * Reference snap context in folio->private. Setting folio->private is
	 * what gets us the invalidate_folio callback.
	 */
	VM_WARN_ON_FOLIO(folio->private, folio);
	folio_attach_private(folio, snapc);

	return ceph_fscache_dirty_folio(mapping, folio);
}

/*
 * If we are truncating the full folio (i.e. offset == 0), adjust the
 * dirty folio counters appropriately.  Only called if there is private
 * data on the folio.
 */
static void ceph_invalidate_folio(struct folio *folio, size_t offset,
				size_t length)
{
	struct inode *inode = folio->mapping->host;
	struct ceph_client *cl = ceph_inode_to_client(inode);

	if (offset != 0 || length != folio_size(folio)) {
		struct ceph_dirty_range *dr = __ceph_dirty_range(folio->private);

		doutc(cl, "%llx.%llx idx %lu partial dirty page %zu~%zu\n",
		      ceph_vinop(inode), folio->index, offset, length);
		ceph_folio_zero_kept(folio, offset, length);
		/*
		 * A truncate (or a hole punched up to the end of the folio)
		 * drops the tail: keep the dirty range inside what is left,
		 * or, if nothing of it is, the folio is no longer dirty.  It
		 * must not go out whole: the bytes in front of the range may
		 * be stale here.
		 */
		if (dr && !READ_ONCE(dr->whole) &&
		    offset + length == folio_size(folio)) {
			dr->end = min_t(unsigned int, dr->end, offset);
			if (dr->start >= dr->end &&
			    folio_clear_dirty_for_io(folio))
				ceph_folio_drop_dirty(inode, folio);
		}
		return;
	}

	WARN_ON(!folio_test_locked(folio));
	if (folio_test_private(folio)) {
		doutc(cl, "%llx.%llx idx %lu full dirty page\n",
		      ceph_vinop(inode), folio->index);

		/*
		 * The folio goes away dirty (a truncate, or a shut down
		 * mount): it must leave the dirty folios count too, or
		 * umount waits for it until mount_timeout.
		 */
		ceph_folio_drop_dirty(inode, folio);
	}

	netfs_invalidate_folio(folio, offset, length);
}

static void ceph_netfs_expand_readahead(struct netfs_io_request *rreq)
{
	struct inode *inode = rreq->inode;
	struct ceph_inode_info *ci = ceph_inode(inode);
	struct ceph_file_layout *lo = &ci->i_layout;
	unsigned long max_pages = inode->i_sb->s_bdi->ra_pages;
	loff_t end = rreq->start + rreq->len, new_end;
	struct ceph_netfs_request_data *priv = rreq->netfs_priv;
	unsigned long max_len;
	u32 blockoff;

	if (priv) {
		/* Readahead is disabled by posix_fadvise POSIX_FADV_RANDOM */
		if (priv->file_ra_disabled)
			max_pages = 0;
		else
			max_pages = priv->file_ra_pages;

		/*
		 * A file read in records at a fixed stride: the records in
		 * between are typically read by other clients, so rounding
		 * the request out to the stripe unit would mostly read data
		 * this client never uses.  ceph_stride_readahead() reads the
		 * next records of the stride ahead instead.
		 */
		if (priv->file_ra_strided)
			return;

		/*
		 * A random read miss: the VM reads just the pages asked for,
		 * and rounding that out to the stripe unit would read up to
		 * a whole object (4 MiB by default) for each small read.
		 */
		if (priv->file_ra_random)
			return;
	}

	/* Readahead is disabled */
	if (!max_pages)
		return;

	max_len = max_pages << PAGE_SHIFT;

	/*
	 * Try to expand the length forward by rounding up it to the next
	 * block, but do not exceed the file size, unless the original
	 * request already exceeds it.
	 */
	new_end = umin(round_up(end, lo->stripe_unit), rreq->i_size);
	if (new_end > end && new_end <= rreq->start + max_len)
		rreq->len = new_end - rreq->start;

	/* Try to expand the start downward */
	div_u64_rem(rreq->start, lo->stripe_unit, &blockoff);
	if (rreq->len + blockoff <= max_len) {
		rreq->start -= blockoff;
		rreq->len += blockoff;
	}
}

/*
 * Read ahead for a file that is read in records at a fixed stride, as
 * several clients reading interleaved records of a shared file do.  The
 * generic readahead sees each record as a small random read and reads it
 * as is, and ceph_netfs_expand_readahead() leaves strided files alone, so
 * without this each record would be a synchronous round trip to the OSDs.
 * Read the next records of the stride ahead instead, about a readahead
 * window of them, each on its own so that the records in between are not
 * read.  page_cache_ra_unbounded() skips the pages that are already cached.
 *
 * The caller holds the read caps and has registered its rw context.
 */
void ceph_stride_readahead(struct file *filp, struct ceph_file_info *fi,
			   loff_t pos, size_t len)
{
	struct address_space *mapping = filp->f_mapping;
	loff_t isize = i_size_read(mapping->host);
	unsigned long window = (unsigned long)filp->f_ra.ra_pages << PAGE_SHIFT;
	/*
	 * Reads sharing this file update the stride detection without a
	 * lock, so the stride may not be the one that marked the file as
	 * strided: check it here rather than rely on that.
	 */
	loff_t stride = READ_ONCE(fi->ra_stride), next, end;
	unsigned int nr;

	if (!fi->ra_strided || !window || (filp->f_mode & FMODE_RANDOM))
		return;
	if (!len || stride <= 0 || pos < 0)
		return;
	nr = clamp_t(unsigned long, window / len, 1, CEPH_STRIDE_RA_MAX);
	if (check_mul_overflow(stride, (loff_t)nr, &end) ||
	    check_add_overflow(pos, end, &end))
		return;
	/* continue after the records already read ahead */
	next = READ_ONCE(fi->ra_stride_next);
	if (next <= pos || next > end)
		next = pos + stride;

	filemap_invalidate_lock_shared(mapping);
	while (next >= 0 && next <= end && next < isize) {
		pgoff_t first = next >> PAGE_SHIFT;
		pgoff_t last = (next + min_t(loff_t, len, isize - next) - 1) >>
			       PAGE_SHIFT;
		DEFINE_READAHEAD(ractl, filp, &filp->f_ra, mapping, first);

		page_cache_ra_unbounded(&ractl, last - first + 1, 0);
		if (check_add_overflow(next, stride, &next))
			break;
	}
	filemap_invalidate_unlock_shared(mapping);
	fi->ra_stride_next = next;
}

static void finish_netfs_read(struct ceph_osd_request *req)
{
	struct inode *inode = req->r_inode;
	struct ceph_fs_client *fsc = ceph_inode_to_fs_client(inode);
	struct ceph_client *cl = fsc->client;
	struct ceph_osd_data *osd_data = osd_req_op_extent_osd_data(req, 0);
	struct netfs_io_subrequest *subreq = req->r_priv;
	struct ceph_osd_req_op *op = &req->r_ops[0];
	int err = req->r_result;
	bool sparse = (op->op == CEPH_OSD_OP_SPARSE_READ);

	ceph_update_read_metrics(&fsc->mdsc->metric, req->r_start_latency,
				 req->r_end_latency, op->extent.length, err);

	doutc(cl, "result %d subreq->len=%zu i_size=%lld\n", req->r_result,
	      subreq->len, i_size_read(req->r_inode));

	/* no object means success but no data */
	if (err == -ENOENT) {
		__set_bit(NETFS_SREQ_CLEAR_TAIL, &subreq->flags);
		__set_bit(NETFS_SREQ_MADE_PROGRESS, &subreq->flags);
		err = 0;
	} else if (err == -EBLOCKLISTED) {
		fsc->blocklisted = true;
	}

	if (err >= 0) {
		if (sparse && err > 0)
			err = ceph_sparse_ext_map_end(op);
		if (err < subreq->len &&
		    subreq->rreq->origin != NETFS_UNBUFFERED_READ &&
		    subreq->rreq->origin != NETFS_DIO_READ)
			__set_bit(NETFS_SREQ_CLEAR_TAIL, &subreq->flags);
		if (IS_ENCRYPTED(inode) && err > 0) {
			err = ceph_fscrypt_decrypt_extents(inode,
					osd_data->pages, subreq->start,
					op->extent.sparse_ext,
					op->extent.sparse_ext_cnt);
			if (err > subreq->len)
				err = subreq->len;
		}
		if (err > 0)
			__set_bit(NETFS_SREQ_CLEAR_TAIL, &subreq->flags);
	}

	if (osd_data->type == CEPH_OSD_DATA_TYPE_PAGES) {
		int num_pages = calc_pages_for(osd_data->alignment,
					       osd_data->length);

		for (int i = 0; i < num_pages; i++)
			put_page(osd_data->pages[i]);
		kvfree(osd_data->pages);
	}
	if (err > 0) {
		ceph_subvolume_metrics_record_io(fsc->mdsc, ceph_inode(inode),
						 false, err,
						 req->r_start_latency,
						 req->r_end_latency);
		subreq->transferred = err;
		err = 0;
	}
	subreq->error = err;
	trace_netfs_sreq(subreq, netfs_sreq_trace_io_progress);
	netfs_read_subreq_terminated(subreq);
	iput(req->r_inode);
	ceph_dec_osd_stopping_blocker(fsc->mdsc);
}

#ifdef CONFIG_CEPH_FS_INLINE_DATA
static bool ceph_netfs_issue_op_inline(struct netfs_io_subrequest *subreq)
{
	struct netfs_io_request *rreq = subreq->rreq;
	struct inode *inode = rreq->inode;
	struct ceph_mds_reply_info_parsed *rinfo;
	struct ceph_mds_reply_info_in *iinfo;
	struct ceph_mds_request *req;
	struct ceph_mds_client *mdsc = ceph_sb_to_mdsc(inode->i_sb);
	ssize_t err = 0;
	size_t len;
	int mode;

	if (rreq->origin != NETFS_UNBUFFERED_READ &&
	    rreq->origin != NETFS_DIO_READ)
		__set_bit(NETFS_SREQ_CLEAR_TAIL, &subreq->flags);
	__clear_bit(NETFS_SREQ_COPY_TO_CACHE, &subreq->flags);

	if (subreq->start >= inode->i_size)
		goto out;

	/* We need to fetch the inline data. */
	mode = ceph_try_to_choose_auth_mds(inode, CEPH_STAT_CAP_INLINE_DATA);
	req = ceph_mdsc_create_request(mdsc, CEPH_MDS_OP_GETATTR, mode);
	if (IS_ERR(req)) {
		err = PTR_ERR(req);
		goto out;
	}
	req->r_ino1 = ceph_vino(inode);
	req->r_args.getattr.mask = cpu_to_le32(CEPH_STAT_CAP_INLINE_DATA);
	req->r_num_caps = 2;

	trace_netfs_sreq(subreq, netfs_sreq_trace_submit);
	err = ceph_mdsc_do_request(mdsc, NULL, req);
	if (err < 0) {
		ceph_mdsc_put_request(req);
		goto out;
	}

	rinfo = &req->r_reply_info;
	iinfo = &rinfo->targeti;
	if (iinfo->inline_version == CEPH_INLINE_NONE) {
		/* The data got uninlined */
		ceph_mdsc_put_request(req);
		return false;
	}

	if (subreq->start >= iinfo->inline_len) {
		ceph_mdsc_put_request(req);
		err = -ENODATA;
		goto out;
	}

	len = min_t(size_t, iinfo->inline_len - subreq->start, subreq->len);
	err = copy_to_iter(iinfo->inline_data + subreq->start, len, &subreq->io_iter);
	if (err == 0) {
		err = -EFAULT;
	} else {
		subreq->transferred += err;
		err = 0;
	}

	ceph_mdsc_put_request(req);
out:
	subreq->error = err;
	trace_netfs_sreq(subreq, netfs_sreq_trace_io_progress);
	netfs_read_subreq_terminated(subreq);
	return true;
}
#else
static bool ceph_netfs_issue_op_inline(struct netfs_io_subrequest *subreq)
{
	return false;
}
#endif /* CONFIG_CEPH_FS_INLINE_DATA */

static int ceph_netfs_prepare_read(struct netfs_io_subrequest *subreq)
{
	struct netfs_io_request *rreq = subreq->rreq;
	struct inode *inode = rreq->inode;
	struct ceph_inode_info *ci = ceph_inode(inode);
	struct ceph_fs_client *fsc = ceph_inode_to_fs_client(inode);
	u64 objno, objoff;
	u32 xlen;

	/* Truncate the extent at the end of the current block */
	ceph_calc_file_object_mapping(&ci->i_layout, subreq->start, subreq->len,
				      &objno, &objoff, &xlen);
	rreq->io_streams[0].sreq_max_len = umin(xlen, fsc->mount_options->rsize);
	return 0;
}

static void ceph_netfs_issue_read(struct netfs_io_subrequest *subreq)
{
	struct netfs_io_request *rreq = subreq->rreq;
	struct inode *inode = rreq->inode;
	struct ceph_inode_info *ci = ceph_inode(inode);
	struct ceph_fs_client *fsc = ceph_inode_to_fs_client(inode);
	struct ceph_client *cl = fsc->client;
	struct ceph_osd_request *req = NULL;
	struct ceph_vino vino = ceph_vino(inode);
	int err = 0;
	u64 len;
	bool sparse = IS_ENCRYPTED(inode) || ceph_test_mount_opt(fsc, SPARSEREAD);
	u64 off = subreq->start;
	int extent_cnt;

	if (ceph_inode_is_shutdown(inode)) {
		err = -EIO;
		goto out;
	}

	if (ceph_has_inline_data(ci) && ceph_netfs_issue_op_inline(subreq))
		return;

	// TODO: This rounding here is slightly dodgy.  It *should* work, for
	// now, as the cache only deals in blocks that are a multiple of
	// PAGE_SIZE and fscrypt blocks are at most PAGE_SIZE.  What needs to
	// happen is for the fscrypt driving to be moved into netfslib and the
	// data in the cache also to be stored encrypted.
	len = subreq->len;
	ceph_fscrypt_adjust_off_and_len(inode, &off, &len);

	req = ceph_osdc_new_request(&fsc->client->osdc, &ci->i_layout, vino,
			off, &len, 0, 1, sparse ? CEPH_OSD_OP_SPARSE_READ : CEPH_OSD_OP_READ,
			CEPH_OSD_FLAG_READ, NULL, ci->i_truncate_seq,
			ci->i_truncate_size, false);
	if (IS_ERR(req)) {
		err = PTR_ERR(req);
		req = NULL;
		goto out;
	}

	if (sparse) {
		extent_cnt = __ceph_sparse_read_ext_count(inode, len);
		err = ceph_alloc_sparse_ext_map(&req->r_ops[0], extent_cnt);
		if (err)
			goto out;
	}

	doutc(cl, "%llx.%llx pos=%llu orig_len=%zu len=%llu\n",
	      ceph_vinop(inode), subreq->start, subreq->len, len);

	/*
	 * FIXME: For now, use CEPH_OSD_DATA_TYPE_PAGES instead of _ITER for
	 * encrypted inodes. We'd need infrastructure that handles an iov_iter
	 * instead of page arrays, and we don't have that as of yet. Once the
	 * dust settles on the write helpers and encrypt/decrypt routines for
	 * netfs, we should be able to rework this.
	 */
	if (IS_ENCRYPTED(inode)) {
		struct page **pages;
		size_t page_off;

		/*
		 * FIXME: io_iter.count needs to be corrected to aligned
		 * length. Otherwise, iov_iter_get_pages_alloc2() operates
		 * with the initial unaligned length value. As a result,
		 * ceph_msg_data_cursor_init() triggers BUG_ON() in the case
		 * if msg->sparse_read_total > msg->data_length.
		 */
		subreq->io_iter.count = len;

		err = iov_iter_get_pages_alloc2(&subreq->io_iter, &pages, len, &page_off);
		if (err < 0) {
			doutc(cl, "%llx.%llx failed to allocate pages, %d\n",
			      ceph_vinop(inode), err);
			goto out;
		}

		/* should always give us a page-aligned read */
		WARN_ON_ONCE(page_off);
		len = err;
		err = 0;

		osd_req_op_extent_osd_data_pages(req, 0, pages, len, 0, false,
						 false);
	} else {
		osd_req_op_extent_osd_iter(req, 0, &subreq->io_iter);
	}
	if (!ceph_inc_osd_stopping_blocker(fsc->mdsc)) {
		struct ceph_osd_data *osd_data =
			osd_req_op_extent_osd_data(req, 0);

		if (osd_data->type == CEPH_OSD_DATA_TYPE_PAGES) {
			int num_pages = calc_pages_for(osd_data->alignment,
						       osd_data->length);

			for (int i = 0; i < num_pages; i++)
				put_page(osd_data->pages[i]);
			kvfree(osd_data->pages);
		}
		err = -EIO;
		goto out;
	}
	req->r_callback = finish_netfs_read;
	req->r_priv = subreq;
	req->r_inode = inode;
	ihold(inode);

	trace_netfs_sreq(subreq, netfs_sreq_trace_submit);
	ceph_osdc_start_request(req->r_osdc, req);
out:
	ceph_osdc_put_request(req);
	if (err) {
		subreq->error = err;
		netfs_read_subreq_terminated(subreq);
	}
	doutc(cl, "%llx.%llx result %d\n", ceph_vinop(inode), err);
}

static int ceph_init_request(struct netfs_io_request *rreq, struct file *file)
{
	struct inode *inode = rreq->inode;
	struct ceph_fs_client *fsc = ceph_inode_to_fs_client(inode);
	struct ceph_client *cl = ceph_inode_to_client(inode);
	struct ceph_file_info *fi = file ? file->private_data : NULL;
	int got = 0, want = CEPH_CAP_FILE_CACHE;
	struct ceph_netfs_request_data *priv;
	int ret = 0;

	/* [DEPRECATED] Use PG_private_2 to mark folio being written to the cache. */
	__set_bit(NETFS_RREQ_USE_PGPRIV2, &rreq->flags);

	if (rreq->origin != NETFS_READAHEAD && rreq->origin != NETFS_READPAGE)
		return 0;

	priv = kzalloc_obj(*priv, GFP_NOFS);
	if (!priv)
		return -ENOMEM;

	if (fi) {
		priv->file_ra_pages = file->f_ra.ra_pages;
		priv->file_ra_disabled = file->f_mode & FMODE_RANDOM;
		priv->file_ra_strided = READ_ONCE(fi->ra_strided);

		/*
		 * The VM sets the readahead window before it reads ahead,
		 * after a sequential miss, at the start of a file or for a
		 * fault, but reads a random miss without touching it.  A
		 * readahead request outside the window is a random miss.
		 */
		if (rreq->origin == NETFS_READAHEAD) {
			pgoff_t index = rreq->start >> PAGE_SHIFT;
			pgoff_t ra_start = READ_ONCE(file->f_ra.start);
			unsigned int ra_size = READ_ONCE(file->f_ra.size);

			priv->file_ra_random = index < ra_start ||
					       index - ra_start >= ra_size;
		}

		/*
		 * ceph_read_iter() and ceph_filemap_fault() hold caps and
		 * register an rw context before entering the page cache.
		 */
		if (ceph_find_rw_context(fi)) {
			rreq->netfs_priv = priv;
			return 0;
		}

		/* If this is a lazy fd, also try to get LAZYIO caps */
		if (fi->fmode & CEPH_FILE_MODE_LAZY)
			want |= CEPH_CAP_FILE_LAZYIO;
	}

	if (rreq->origin == NETFS_READAHEAD) {
		/*
		 * readahead callers do not necessarily hold Fcb caps
		 * (e.g. fadvise, madvise).  Readahead is optional, so do
		 * not block; without caps the VM falls back to read_folio.
		 */
		ret = ceph_try_get_caps(inode, CEPH_CAP_FILE_RD, want, true,
					&got);
		if (ret < 0) {
			doutc(cl, "%llx.%llx, error getting cap\n",
			      ceph_vinop(inode));
			goto out;
		}

		if (!(got & want)) {
			doutc(cl, "%llx.%llx, no cache cap\n", ceph_vinop(inode));
			ret = -EACCES;
			goto out;
		}
		if (ret == 0) {
			ret = -EACCES;
			goto out;
		}
	} else {
		/*
		 * Make sure we have caps, just in case read_folio was
		 * called directly (e.g. by erofs) which may have
		 * bypassed the usual Ceph cap checks.  This branch
		 * uses __ceph_get_caps() which blocks until the
		 * required cap has been granted.
		 */
		ret = __ceph_get_caps(inode, fi, CEPH_CAP_FILE_RD, want, -1,
				      &got);
		if (ret < 0) {
			doutc(cl, "%llx.%llx, error getting cap\n",
			      ceph_vinop(inode));
			goto out;
		}
	}

	priv->caps = got;
	rreq->netfs_priv = priv;
	rreq->io_streams[0].sreq_max_len = fsc->mount_options->rsize;

out:
	if (ret < 0) {
		if (got)
			ceph_put_cap_refs(ceph_inode(inode), got);
		kfree(priv);
	}

	return ret;
}

static void ceph_netfs_free_request(struct netfs_io_request *rreq)
{
	struct ceph_netfs_request_data *priv = rreq->netfs_priv;

	if (!priv)
		return;

	if (priv->caps)
		ceph_put_cap_refs(ceph_inode(rreq->inode), priv->caps);
	kfree(priv);
	rreq->netfs_priv = NULL;
}

const struct netfs_request_ops ceph_netfs_ops = {
	.init_request		= ceph_init_request,
	.free_request		= ceph_netfs_free_request,
	.prepare_read		= ceph_netfs_prepare_read,
	.issue_read		= ceph_netfs_issue_read,
	.expand_readahead	= ceph_netfs_expand_readahead,
	.check_write_begin	= ceph_netfs_check_write_begin,
};

#ifdef CONFIG_CEPH_FSCACHE
static void ceph_folio_start_fscache(struct folio *folio)
{
	folio_start_private_2(folio); /* [DEPRECATED] */
}

static void ceph_folio_wait_fscache(struct folio *folio)
{
	folio_wait_private_2(folio); /* [DEPRECATED] */
}

static void ceph_fscache_write_terminated(void *priv, ssize_t error)
{
	struct inode *inode = priv;

	if (IS_ERR_VALUE(error) && error != -ENOBUFS)
		ceph_fscache_invalidate(inode, false);
}

static void ceph_fscache_write_to_cache(struct inode *inode, u64 off, u64 len, bool caching)
{
	struct ceph_inode_info *ci = ceph_inode(inode);
	struct fscache_cookie *cookie = ceph_fscache_cookie(ci);
	u64 start = round_down(off, PAGE_SIZE);

	/*
	 * The extent of a lazy I/O dirty range may start inside a page,
	 * and the cache rejects that, leaving its old copy of the page to
	 * be read back.  Write the cache whole pages, as the page cache
	 * holds them: the cache only serves this client, and is
	 * invalidated along with its page cache.
	 */
	fscache_write_to_cache(cookie, inode->i_mapping, start, off + len - start,
			       i_size_read(inode),
			       ceph_fscache_write_terminated, inode, true, caching);
}
#else
static inline void ceph_folio_start_fscache(struct folio *folio)
{
}

static inline void ceph_folio_wait_fscache(struct folio *folio)
{
}

static inline void ceph_fscache_write_to_cache(struct inode *inode, u64 off, u64 len, bool caching)
{
}
#endif /* CONFIG_CEPH_FSCACHE */

struct ceph_writeback_ctl
{
	loff_t i_size;
	u64 truncate_size;
	u32 truncate_seq;
	bool size_stable;

	bool head_snapc;
	struct ceph_snap_context *snapc;
	struct ceph_snap_context *last_snapc;

	bool done;
	bool should_loop;
	bool range_whole;
	pgoff_t start_index;
	pgoff_t index;
	pgoff_t end;
	xa_mark_t tag;

	pgoff_t strip_unit_end;
	unsigned int wsize;
	unsigned int nr_folios;
	unsigned int max_pages;
	unsigned int locked_pages;

	int op_idx;
	int num_ops;
	u64 offset;
	u64 len;

	struct folio_batch fbatch;
	unsigned int processed_in_fbatch;

	/* first error of a folio written synchronously, see ceph_write_kept() */
	int err;
	/* a pinned kept folio failed and stays dirty, see ceph_writepages_start() */
	bool pinned_err;
	/* kept folios gathered across folio batches, see ceph_write_kept() */
	struct ceph_merge_batch *mb;

	bool from_pool;
	struct page **pages;
	struct page **data_pages;
};

/*
 * Get ref for the oldest snapc for an inode with dirty data... that is, the
 * only snap context we are allowed to write back.
 */
static struct ceph_snap_context *
get_oldest_context(struct inode *inode, struct ceph_writeback_ctl *ctl,
		   struct ceph_snap_context *page_snapc)
{
	struct ceph_inode_info *ci = ceph_inode(inode);
	struct ceph_client *cl = ceph_inode_to_client(inode);
	struct ceph_snap_context *snapc = NULL;
	struct ceph_cap_snap *capsnap = NULL;

	spin_lock(&ci->i_ceph_lock);
	list_for_each_entry(capsnap, &ci->i_cap_snaps, ci_item) {
		doutc(cl, " capsnap %p snapc %p has %d dirty pages\n",
		      capsnap, capsnap->context, capsnap->dirty_pages);
		if (!capsnap->dirty_pages)
			continue;

		/* get i_size, truncate_{seq,size} for page_snapc? */
		if (snapc && capsnap->context != page_snapc)
			continue;

		if (ctl) {
			if (capsnap->writing) {
				ctl->i_size = i_size_read(inode);
				ctl->size_stable = false;
			} else {
				ctl->i_size = capsnap->size;
				ctl->size_stable = true;
			}
			ctl->truncate_size = capsnap->truncate_size;
			ctl->truncate_seq = capsnap->truncate_seq;
			ctl->head_snapc = false;
		}

		if (snapc)
			break;

		snapc = ceph_get_snap_context(capsnap->context);
		if (!page_snapc ||
		    page_snapc == snapc ||
		    page_snapc->seq > snapc->seq)
			break;
	}
	if (!snapc && ci->i_wrbuffer_ref_head) {
		snapc = ceph_get_snap_context(ci->i_head_snapc);
		doutc(cl, " head snapc %p has %d dirty pages\n", snapc,
		      ci->i_wrbuffer_ref_head);
		if (ctl) {
			ctl->i_size = i_size_read(inode);
			ctl->truncate_size = ci->i_truncate_size;
			ctl->truncate_seq = ci->i_truncate_seq;
			ctl->size_stable = false;
			ctl->head_snapc = true;
		}
	}
	spin_unlock(&ci->i_ceph_lock);
	return snapc;
}

static u64 get_writepages_data_length(struct inode *inode,
				      struct folio *folio, u64 start)
{
	struct ceph_inode_info *ci = ceph_inode(inode);
	struct ceph_snap_context *snapc;
	struct ceph_cap_snap *capsnap = NULL;
	u64 end = i_size_read(inode);
	u64 ret;

	snapc = ceph_folio_snap_context(ceph_fscrypt_pagecache_folio(folio));
	if (snapc != ci->i_head_snapc) {
		bool found = false;
		spin_lock(&ci->i_ceph_lock);
		list_for_each_entry(capsnap, &ci->i_cap_snaps, ci_item) {
			if (capsnap->context == snapc) {
				if (!capsnap->writing)
					end = capsnap->size;
				found = true;
				break;
			}
		}
		spin_unlock(&ci->i_ceph_lock);
		WARN_ON(!found);
	}
	if (end > ceph_fscrypt_folio_offset(folio) + folio_size(folio))
		end = ceph_fscrypt_folio_offset(folio) + folio_size(folio);
	ret = end > start ? end - start : 0;
	if (ret && fscrypt_is_bounce_folio(folio))
		ret = round_up(ret, CEPH_FSCRYPT_BLOCK_SIZE);
	return ret;
}

/* The OSD fails a CMPEXT with -MAX_ERRNO - <offset of the first mismatch> */
#define CEPH_CMPEXT_MISMATCH(err)	((err) <= -MAX_ERRNO)
/* ... or refuses it: an OSD without it, or caps without read access */
static inline bool ceph_cmpext_refused(int err)
{
	return err == -EOPNOTSUPP || err == -EACCES || err == -EPERM;
}

/*
 * For this long after a compare was lost on an inode, send only the
 * changed bytes of its folios right away, see ceph_write_kept().
 */
#define CEPH_KEPT_CONFLICT_HOLD		HZ

/* A CMPEXT and a WRITE per run of folios */
#define CEPH_MERGE_EXTS_PER_REQ		(CEPH_OSD_MAX_OPS / 2)
#define CEPH_MERGE_MAX_EXTS		(4 * CEPH_MERGE_EXTS_PER_REQ)
#define CEPH_MERGE_MAX_FOLIOS		1024
/* ... and bytes, nor more than the wsize mount option */
#define CEPH_MERGE_MAX_BYTES		SZ_4M
/* Pages of the folios and their copies that fit in a ceph_kept_buf */
#define CEPH_KEPT_BUF_PAGES		32

/* Requests with the changed bytes in flight at once */
#define CEPH_DIFF_INFLIGHT		8

/*
 * A run of folios that ceph_folio_keep_base() kept a copy of, contiguous
 * in the file and in one object.  The runs of a batch may be in several
 * objects, written at once.
 */
struct ceph_merge_ext {
	u64 off;			/* file offset */
	u64 objnum;			/* the object it is in */
	u64 objoff;			/* offset in the object */
	size_t len;
	int first, nr;			/* its folios: folios[first, first + nr) */
	int pg;				/* its first page in pages[] */
	/*
	 * 0 once all it changed is on the OSDs, else the error of a request
	 * that carried some of it, or 1 if none (not sent, or no request),
	 * or CEPH_EXT_UNSENT: not sent as another request failed
	 */
	int err;
};

#define CEPH_EXT_UNSENT		2

/* Bytes of a run of folios that differ from the copy */
struct ceph_diff_run {
	u32 off;			/* from the start of the run of folios */
	u32 len;
};

/* Scratch space of ceph_write_kept(), too big for the stack */
struct ceph_kept_buf {
	/* the folios' pages, then their copies' */
	struct page *pages[2 * CEPH_KEPT_BUF_PAGES];
	struct ceph_diff_run runs[2 * CEPH_MERGE_MAX_EXTS];
	int ext_of[2 * CEPH_MERGE_MAX_EXTS];
};

/* Folios to write back together, see ceph_process_folio_batch() */
struct ceph_merge_batch {
	struct folio *folios[CEPH_MERGE_MAX_FOLIOS];
	struct ceph_merge_ext ext[CEPH_MERGE_MAX_EXTS];
	struct ceph_kept_buf buf;
	size_t bytes, max_bytes;
	int nr_folios, nr_exts;
};

/*
 * Find the bytes of @ext's folios (of the images to send of them, see
 * ceph_kept_snap()) that differ from the copies kept of them.  Store the
 * ranges in @runs, unless it is NULL, and return how many there are, or
 * @max + 1 if there are more than @max.
 */
static int ceph_ext_diff(const struct ceph_merge_ext *ext,
			 struct folio **folios, struct ceph_diff_run *runs,
			 int max)
{
	bool open = false;
	size_t o = 0;
	int nr = 0, f;

	for (f = ext->first; f < ext->first + ext->nr; f++) {
		const struct ceph_dirty_range *dr =
			__ceph_dirty_range(folios[f]->private);
		struct folio *folio = ceph_kept_src(folios[f]);
		struct folio *base = dr->base;
		size_t flen = min_t(size_t, folio_size(folio), ext->len - o);
		size_t p;

		for (p = 0; p < flen; p += PAGE_SIZE) {
			size_t plen = min_t(size_t, PAGE_SIZE, flen - p);
			const u8 *cur = kmap_local_folio(folio, p);
			const u8 *b = kmap_local_folio(base, p);
			size_t i = 0;

			while (i < plen) {
				bool diff;

				/* skip what is unchanged a word at a time */
				while (!open && IS_ALIGNED(i, sizeof(long)) &&
				       i + sizeof(long) <= plen &&
				       (p + i >= dr->wend ||
					p + i + sizeof(long) <= dr->wstart) &&
				       *(const unsigned long *)(cur + i) ==
				       *(const unsigned long *)(b + i))
					i += sizeof(long);
				if (i == plen)
					break;

				diff = cur[i] != b[i] ||
				       ceph_kept_marked(dr, p + i);
				if (diff && !open) {
					if (nr == max) {
						kunmap_local(b);
						kunmap_local(cur);
						return max + 1;
					}
					if (runs) {
						runs[nr].off = o + p + i;
						runs[nr].len = 0;
					}
					nr++;
					open = true;
				} else if (!diff) {
					open = false;
				}
				if (open && runs)
					runs[nr - 1].len++;
				i++;
			}
			kunmap_local(b);
			kunmap_local(cur);
		}
		o += flen;
	}
	return nr;
}

/*
 * Find the changed ranges of @ext[0..@n) into @runs, at most @max of
 * them, and note in @ext_of which run of folios each one is in.  Returns
 * how many there are, or @max + 1 if there are more (@max stored then).
 */
static int ceph_diff_runs(struct ceph_merge_ext *ext, int n,
			  struct folio **folios, struct ceph_diff_run *runs,
			  int *ext_of, int max)
{
	int i, k, nr, total = 0;

	for (i = 0; i < n; i++) {
		bool over;

		nr = ceph_ext_diff(&ext[i], folios, runs + total, max - total);
		over = nr > max - total;
		if (over)
			nr = max - total;
		for (k = 0; k < nr; k++)
			ext_of[total + k] = i;
		total += nr;
		if (over)
			return max + 1;
	}
	return total;
}

/* Account a write request of the kept paths, as ordinary writeback does */
static void ceph_kept_write_metrics(struct inode *inode,
				    struct ceph_osd_request *req, size_t bytes,
				    int err)
{
	struct ceph_mds_client *mdsc = ceph_inode_to_fs_client(inode)->mdsc;

	ceph_update_write_metrics(&mdsc->metric, req->r_start_latency,
				  req->r_end_latency, bytes, err);
	if (err >= 0 && bytes)
		ceph_subvolume_metrics_record_io(mdsc, ceph_inode(inode), true,
						 bytes, req->r_start_latency,
						 req->r_end_latency);
}

/*
 * Send only the @total ranges @runs of @ext that this client changed, as
 * ceph_diff_runs() found them, each as a WRITE op, straight from the
 * folios' @pages.  The bytes it did not change are left as other clients
 * wrote them.  Every request carries this client's own changes only, so
 * they need no order among themselves.  What a request wrote is taken
 * into the copies once it completes.
 */
static int ceph_send_diff(struct inode *inode, struct folio **folios,
			  struct page **pages, struct ceph_merge_ext *ext,
			  int n, const struct ceph_diff_run *runs,
			  const int *ext_of, int total,
			  struct ceph_snap_context *snapc,
			  struct ceph_writeback_ctl *ceph_wbc)
{
	struct ceph_inode_info *ci = ceph_inode(inode);
	struct ceph_fs_client *fsc = ceph_inode_to_fs_client(inode);
	struct ceph_osd_client *osdc = &fsc->client->osdc;
	struct ceph_osd_request *reqs[CEPH_DIFF_INFLIGHT] = {};
	size_t bytes[CEPH_DIFF_INFLIGHT] = {};
	int first[CEPH_DIFF_INFLIGHT], last[CEPH_DIFF_INFLIGHT];
	int i, r, nreq = 0, unsent = total, err = 0;
	bool wrote = false;

	for (r = 0; r <= total; nreq++) {
		int slot = nreq % CEPH_DIFF_INFLIGHT;
		int ops = 1;
		struct ceph_osd_request *req;
		u64 wlen, tsize;
		u32 tseq, hint;
		int k;

		/* reap the request in this slot, or all of them at the end */
		for (i = r < total ? slot : 0;
		     i < (r < total ? slot + 1 : CEPH_DIFF_INFLIGHT); i++) {
			int err2;

			if (!reqs[i])
				continue;
			err2 = ceph_osdc_wait_request(osdc, reqs[i]);
			ceph_kept_write_metrics(inode, reqs[i], bytes[i], err2);
			ceph_osdc_put_request(reqs[i]);
			reqs[i] = NULL;
			if (err2 < 0) {
				if (!err)
					err = err2;
				for (k = first[i]; k < last[i]; k++)
					if (ext[ext_of[k]].err > 0)
						ext[ext_of[k]].err = err2;
				continue;
			}
			for (k = first[i]; k < last[i]; k++)
				ceph_kept_written(folios, ext[ext_of[k]].first,
						  runs[k].off, runs[k].len);
			wrote = true;
		}
		if (r == total)
			break;
		if (err) {
			unsent = r;
			r = total;	/* reap what is in flight */
			continue;
		}
		/* the runs of one object go in a request, the hint last */
		hint = READ_ONCE(fsc->mount_options->alloc_hint_flags);
		while (r + ops < total && ops + !!hint < CEPH_OSD_MAX_OPS &&
		       ext[ext_of[r + ops]].objnum == ext[ext_of[r]].objnum)
			ops++;

		/*
		 * The ops' lengths are set here: a run may cross a stripe
		 * unit within the object, which ceph_osdc_new_request()
		 * would cut the first op at.  A run never crosses an
		 * object: ceph_merge_batch_add() and the folios, which are
		 * not larger than a page here, keep to one.
		 */
		wlen = runs[r].len;
		req = ceph_osdc_new_request(osdc, &ci->i_layout,
					    ceph_vino(inode),
					    ext[ext_of[r]].off + runs[r].off,
					    &wlen, 0, ops + !!hint, CEPH_OSD_OP_WRITE,
					    CEPH_OSD_FLAG_WRITE, snapc,
					    ceph_wbc->truncate_seq,
					    ceph_wbc->truncate_size, false);
		if (IS_ERR(req)) {
			err = PTR_ERR(req);
			unsent = r;
			r = total;	/* reap what is in flight */
			continue;
		}
		tsize = req->r_ops[0].extent.truncate_size;
		tseq = req->r_ops[0].extent.truncate_seq;
		bytes[slot] = 0;
		first[slot] = r;
		for (k = 0; k < ops; k++, r++) {
			const struct ceph_merge_ext *e = &ext[ext_of[r]];

			osd_req_op_extent_init(req, k, CEPH_OSD_OP_WRITE,
					       e->objoff + runs[r].off,
					       runs[r].len, tsize, tseq);
			osd_req_op_extent_osd_data_pages(req, k,
					pages + e->pg + (runs[r].off >> PAGE_SHIFT),
					runs[r].len, offset_in_page(runs[r].off),
					false, false);
			bytes[slot] += runs[r].len;
		}
		last[slot] = r;
		if (hint)
			osd_req_op_alloc_hint_init(req, ops, 0, 0, hint);
		req->r_mtime = inode_get_mtime(inode);
		ceph_osdc_start_request(osdc, req);
		reqs[slot] = req;
	}
	/*
	 * The runs of @ext not sent are not out; the others are.  Not sent
	 * as another request failed, they are tried again: the error is not
	 * theirs, and their folios may be in other, healthy objects.  Also
	 * where a failed request had runs of the same @ext (one object, its
	 * runs in several requests): the error goes per @ext, and a retry
	 * resends only what is not out.  The writeback still returns it.
	 * But only if some request wrote: if none did, the error may be
	 * for all (blocklisted, out of space), and a retry would fail the
	 * same way forever.
	 */
	for (r = unsent; r < total; r++)
		if (ext[ext_of[r]].err > 0 || wrote)
			ext[ext_of[r]].err = err == -ENOMEM ||
					     err == -ERESTARTSYS ?
					     err : CEPH_EXT_UNSENT;
	for (i = 0; i < n; i++)
		if (ext[i].err == 1)
			ext[i].err = 0;
	return err;
}

static int ceph_write_diff(struct inode *inode, struct folio **folios,
			   struct page **pages, struct ceph_merge_ext *ext,
			   int n, struct ceph_snap_context *snapc,
			   struct ceph_writeback_ctl *ceph_wbc)
{
	struct ceph_diff_run *runs;
	int *ext_of;
	int i, total = 0, err;

	for (i = 0; i < n; i++)
		total += ceph_ext_diff(&ext[i], folios, NULL, INT_MAX);
	if (!total) {
		for (i = 0; i < n; i++)
			if (ext[i].err > 0)
				ext[i].err = 0;
		return 0;
	}
	runs = kvmalloc_array(total, sizeof(*runs), GFP_NOFS);
	ext_of = kvmalloc_array(total, sizeof(*ext_of), GFP_NOFS);
	if (!runs || !ext_of) {
		kvfree(ext_of);
		kvfree(runs);
		return -ENOMEM;
	}
	/* the same this time: the images compared do not change */
	total = min(total, ceph_diff_runs(ext, n, folios, runs, ext_of,
					  total));
	err = ceph_send_diff(inode, folios, pages, ext, n, runs, ext_of,
			     total, snapc, ceph_wbc);
	kvfree(ext_of);
	kvfree(runs);
	return err;
}

/*
 * Write back the runs @ext[0..@n) of the locked @folios, which
 * ceph_folio_keep_base() kept a copy of when they got dirty.  See there.
 * The runs may be in several objects: the requests, one or more for each
 * object, are all in flight at once.
 *
 * Send the folios whole, each run after a compare of the object's bytes
 * against the copy, in the same request: the OSD writes a request only
 * if no other client wrote there since.  The requests are all in flight
 * at once.
 *
 * A request that lost its compare goes again with only the bytes this
 * client changed: the bytes it did not change are left as other clients
 * wrote them meanwhile.  That is what a merge of the folio with what is
 * there now would write, in one more round trip, and without a read.
 * Whole folios go out when nobody else writes, though: writes that do
 * not cover whole blocks are more work for the OSD.  For a while after a
 * lost compare, the changed bytes are sent right away.
 *
 * A byte this client set to the value it had in the copy, after another
 * client changed it, is taken as not changed: that store is ordered
 * before the other client's write.
 *
 * @buf is scratch space; NULL to allocate it here.
 *
 * Returns 0 or a negative error.
 */
static int ceph_write_kept(struct inode *inode, struct folio **folios,
			   struct ceph_merge_ext *ext, int n,
			   struct ceph_kept_buf *buf,
			   struct ceph_snap_context *snapc,
			   struct ceph_writeback_ctl *ceph_wbc)
{
	struct ceph_inode_info *ci = ceph_inode(inode);
	struct ceph_fs_client *fsc = ceph_inode_to_fs_client(inode);
	struct ceph_client *cl = fsc->client;
	struct ceph_osd_client *osdc = &fsc->client->osdc;
	/* a request per object, of up to CEPH_MERGE_EXTS_PER_REQ runs */
	struct ceph_osd_request *reqs[CEPH_MERGE_MAX_EXTS];
	int qfirst[CEPH_MERGE_MAX_EXTS], qnr[CEPH_MERGE_MAX_EXTS], nreq = 0;
	struct ceph_kept_buf *own_buf = NULL;
	struct page **pages, **bpages;
	unsigned long conflict = READ_ONCE(ci->i_kept_conflict);
	bool own_pages = false;
	int i, q, f, npages = 0, nlost = 0, err = 0, err2;
	u32 hint;

	for (i = 0; i < n; i++)
		ext[i].err = 1;
	if (!buf) {
		own_buf = kmalloc_obj(*own_buf, GFP_NOFS);
		if (!own_buf)
			return -ENOMEM;
		buf = own_buf;
	}
	for (i = 0; i < n; i++)
		for (f = ext[i].first; f < ext[i].first + ext[i].nr; f++)
			npages += folio_nr_pages(folios[f]);
	if (npages <= CEPH_KEPT_BUF_PAGES) {
		/* no allocation for order-0 folios gathered in a batch */
		pages = buf->pages;
		bpages = buf->pages + npages;
	} else {
		own_pages = true;
		pages = kmalloc_array(npages, sizeof(*pages), GFP_NOFS);
		bpages = kmalloc_array(npages, sizeof(*bpages), GFP_NOFS);
		if (!pages || !bpages) {
			err = -ENOMEM;
			goto out;
		}
	}
	npages = 0;
	for (i = 0; i < n; i++) {
		ext[i].pg = npages;
		for (f = ext[i].first; f < ext[i].first + ext[i].nr; f++) {
			struct folio *base = ceph_folio_base(folios[f]);
			struct folio *src;
			int pg;

			/* nothing goes out without an image of each pinned one */
			err = ceph_kept_snap(folios[f]);
			if (err)
				goto out;
			src = ceph_kept_src(folios[f]);

			for (pg = 0; pg < folio_nr_pages(folios[f]); pg++) {
				pages[npages] = folio_page(src, pg);
				bpages[npages++] = folio_page(base, pg);
			}
		}
	}

	if (!time_in_range(jiffies, conflict,
			   conflict + CEPH_KEPT_CONFLICT_HOLD)) {
		int total = ceph_diff_runs(ext, n, folios, buf->runs,
					   buf->ext_of, 2 * n);

		if (total <= 2 * n) {
			err = total ? ceph_send_diff(inode, folios, pages, ext,
						     n, buf->runs, buf->ext_of,
						     total, snapc,
						     ceph_wbc) : 0;
			goto out;
		}
	}
	if (time_in_range(jiffies, conflict,
			  conflict + CEPH_KEPT_CONFLICT_HOLD)) {
		err = ceph_write_diff(inode, folios, pages, ext, n, snapc,
				      ceph_wbc);
		goto out;
	}

	/* the allocation hint, as ordinary writeback sends it, goes last */
	hint = READ_ONCE(fsc->mount_options->alloc_hint_flags);
	for (i = 0; i < n; i++) {
		if (nreq && ext[qfirst[nreq - 1]].objnum == ext[i].objnum &&
		    2 * (qnr[nreq - 1] + 1) + !!hint <= CEPH_OSD_MAX_OPS) {
			qnr[nreq - 1]++;
			continue;
		}
		qfirst[nreq] = i;
		qnr[nreq++] = 1;
	}
	for (q = 0; q < nreq; q++) {
		struct ceph_merge_ext *qe = &ext[qfirst[q]];
		int m = qnr[q];
		struct ceph_osd_request *req;
		u64 wlen = qe[0].len, tsize;
		u32 tseq;

		req = ceph_osdc_new_request(osdc, &ci->i_layout,
					    ceph_vino(inode), qe[0].off, &wlen,
					    1, 2 * m + !!hint, CEPH_OSD_OP_WRITE,
					    CEPH_OSD_FLAG_WRITE, snapc,
					    ceph_wbc->truncate_seq,
					    ceph_wbc->truncate_size, false);
		if (IS_ERR(req)) {
			reqs[q] = NULL;
			err = PTR_ERR(req);
			for (i = 0; i < m; i++)
				qe[i].err = err;
			continue;
		}
		/* lengths set here, as in ceph_send_diff() */
		tsize = req->r_ops[1].extent.truncate_size;
		tseq = req->r_ops[1].extent.truncate_seq;
		for (i = 0; i < m; i++) {
			const struct ceph_merge_ext *e = &qe[i];

			osd_req_op_extent_init(req, 2 * i, CEPH_OSD_OP_CMPEXT,
					       e->objoff, e->len, tsize, tseq);
			osd_req_op_extent_osd_data_pages(req, 2 * i,
							 bpages + e->pg, e->len,
							 0, false, false);
			osd_req_op_extent_init(req, 2 * i + 1,
					       CEPH_OSD_OP_WRITE,
					       e->objoff, e->len,
					       tsize, tseq);
			osd_req_op_extent_osd_data_pages(req, 2 * i + 1,
							 pages + e->pg, e->len,
							 0, false, false);
		}
		if (hint)
			osd_req_op_alloc_hint_init(req, 2 * m, 0, 0, hint);
		req->r_mtime = inode_get_mtime(inode);
		ceph_osdc_start_request(osdc, req);
		reqs[q] = req;
	}

	for (q = 0; q < nreq; q++) {
		struct ceph_merge_ext *qe = &ext[qfirst[q]];
		int m = qnr[q];
		size_t bytes = 0;

		if (!reqs[q])
			continue;
		err2 = ceph_osdc_wait_request(osdc, reqs[q]);
		for (i = 0; i < m; i++)
			bytes += qe[i].len;
		/* a lost or refused compare: the write that follows counts */
		if (!CEPH_CMPEXT_MISMATCH(err2) && !ceph_cmpext_refused(err2))
			ceph_kept_write_metrics(inode, reqs[q], bytes, err2);
		ceph_osdc_put_request(reqs[q]);
		if (!err2) {
			for (i = 0; i < m; i++) {
				ceph_kept_written(folios, qe[i].first, 0,
						  qe[i].len);
				qe[i].err = 0;
			}
		} else if (CEPH_CMPEXT_MISMATCH(err2) ||
			   ceph_cmpext_refused(err2)) {
			/*
			 * Lost the compare, or the OSD takes no compare
			 * (from this client): send what this client changed.
			 */
			nlost++;
			WRITE_ONCE(ci->i_kept_conflict, jiffies);
			err2 = ceph_write_diff(inode, folios, pages, qe, m,
					       snapc, ceph_wbc);
		}
		/* runs not sent are retried, see ceph_send_diff() */
		for (i = 0; err2 < 0 && i < m; i++)
			if (qe[i].err > 0 && qe[i].err != CEPH_EXT_UNSENT)
				qe[i].err = err2;
		if (!err)
			err = err2;
	}
	doutc(cl, "%llx.%llx %llu~%zu %d runs of folios, %d requests lost the compare\n",
	      ceph_vinop(inode), ext[0].off, ext[0].len, n, nlost);
out:
	for (i = 0; i < n; i++) {
		if (!err)
			ext[i].err = 0;
		for (f = ext[i].first; f < ext[i].first + ext[i].nr; f++)
			ceph_kept_snap_put(folios[f]);
	}
	if (own_pages) {
		kfree(bpages);
		kfree(pages);
	}
	kfree(own_buf);
	return err;
}

/*
 * A kept folio written back is dropped from the page cache, so that the
 * next access reads what other clients wrote to it meanwhile: the bytes
 * this client did not change are stale by its very being kept.  Even if
 * the cache cap was granted since (writepages_finish() drops a folio
 * only without it), as it does not make those bytes current.  With the
 * folio locked; it is left in place if it got dirty again (an error to
 * retry, or pinned, see ceph_folio_write_done()), or if a pinned page
 * (GUP) may still be written to: the store would be lost with the folio.
 */
static void ceph_drop_kept_folio(struct inode *inode, struct folio *folio)
{
	if (!folio_test_dirty(folio) && !folio_maybe_dma_pinned(folio))
		generic_error_remove_folio(inode->i_mapping, folio);
}

/*
 * Add the locked @folio, cleaned for writeback, to @mb.  False if it does
 * not fit: too many runs, folios or bytes.
 */
static bool ceph_merge_batch_add(struct inode *inode,
				 struct ceph_merge_batch *mb,
				 struct folio *folio, loff_t i_size)
{
	struct ceph_inode_info *ci = ceph_inode(inode);
	struct ceph_merge_ext *last = NULL;
	u64 off = folio_pos(folio), objnum, objoff;
	size_t len = min_t(u64, folio_size(folio), i_size - off);
	u32 xlen;

	if (mb->nr_folios == CEPH_MERGE_MAX_FOLIOS ||
	    (mb->nr_folios && mb->bytes + len > mb->max_bytes))
		return false;
	ceph_calc_file_object_mapping(&ci->i_layout, off, len,
				      &objnum, &objoff, &xlen);
	if (mb->nr_exts) {
		last = &mb->ext[mb->nr_exts - 1];
		if (last->objnum != objnum || last->off + last->len != off ||
		    last->objoff + last->len != objoff)
			last = NULL;
	}
	if (last) {
		last->len += len;
		last->nr++;
	} else {
		if (mb->nr_exts == CEPH_MERGE_MAX_EXTS)
			return false;
		mb->ext[mb->nr_exts++] = (struct ceph_merge_ext) {
			.off = off, .objnum = objnum, .objoff = objoff,
			.len = len, .first = mb->nr_folios, .nr = 1,
		};
	}
	mb->bytes += len;
	mb->folios[mb->nr_folios++] = folio;
	return true;
}

/*
 * The snap context a folio dirtied now gets, as ceph_dirty_folio() picks
 * it.  With i_ceph_lock held.
 */
static struct ceph_snap_context *__ceph_dirtying_snapc(struct ceph_inode_info *ci)
{
	if (__ceph_have_pending_cap_snap(ci))
		return list_last_entry(&ci->i_cap_snaps, struct ceph_cap_snap,
				       ci_item)->context;
	return ci->i_head_snapc;
}

/*
 * All the locked kept @folio held in snap context @snapc, an older one
 * than a folio dirtied now gets, is out, but it is pinned (GUP): it stays
 * dirty for what is stored through the pin, and that is newer than the
 * snapshot.  Move it to the context a folio dirtied now gets (as
 * ceph_dirty_folio() accounts it), so that @snapc can retire: its cap
 * snap waits for its dirty folios.  Its data is out, so a later write of
 * the folio cannot reach the OSDs before it.
 */
static void ceph_kept_move_snapc(struct inode *inode, struct folio *folio,
				 struct ceph_snap_context *snapc)
{
	struct ceph_inode_info *ci = ceph_inode(inode);
	struct ceph_mds_client *mdsc = ceph_sb_to_mdsc(inode->i_sb);
	struct ceph_dirty_range *dr = __ceph_dirty_range(folio->private);
	struct ceph_snap_context *now;
	bool rwsem = false;

	spin_lock(&ci->i_ceph_lock);
	if (!__ceph_have_pending_cap_snap(ci) && !ci->i_head_snapc) {
		/*
		 * The head gets its snap context from the realm, under
		 * snap_rwsem: not waited for with folios locked.  Without
		 * it the folio stays in @snapc, written again later.
		 */
		spin_unlock(&ci->i_ceph_lock);
		if (!down_read_trylock(&mdsc->snap_rwsem))
			return;
		rwsem = true;
		spin_lock(&ci->i_ceph_lock);
		if (!__ceph_have_pending_cap_snap(ci) && !ci->i_head_snapc) {
			struct ceph_snap_realm *realm = ci->i_snap_realm;
			struct ceph_snap_context *rsnapc;

			/* none once the last cap is gone: stays in @snapc */
			if (realm) {
				rsnapc = realm->cached_context;
				ci->i_head_snapc = ceph_get_snap_context(rsnapc);
			}
		}
	}
	now = __ceph_dirtying_snapc(ci);
	if (!now || now == snapc) {
		spin_unlock(&ci->i_ceph_lock);
		if (rwsem)
			up_read(&mdsc->snap_rwsem);
		return;
	}
	if (__ceph_have_pending_cap_snap(ci))
		list_last_entry(&ci->i_cap_snaps, struct ceph_cap_snap,
				ci_item)->dirty_pages++;
	else
		ci->i_wrbuffer_ref_head++;
	/* the reference of @snapc is put below, and leaves it non-zero */
	ci->i_wrbuffer_ref++;
	WRITE_ONCE(dr->snapc, ceph_get_snap_context(now));
	spin_unlock(&ci->i_ceph_lock);
	if (rwsem)
		up_read(&mdsc->snap_rwsem);

	doutc(ceph_inode_to_client(inode),
	      "%llx.%llx pinned folio %lu snapc %lld -> %lld\n",
	      ceph_vinop(inode), folio->index, snapc->seq, now->seq);
	ceph_put_wrbuffer_cap_refs(ci, 1, snapc);
	ceph_put_snap_context(snapc);
}

/*
 * Finish the writeback of the locked @folio, of snap context @snapc,
 * with result @err (0 or a negative error).
 */
static int ceph_folio_write_done(struct inode *inode,
				 struct writeback_control *wbc,
				 struct folio *folio,
				 struct ceph_snap_context *snapc, int err)
{
	struct ceph_inode_info *ci = ceph_inode(inode);
	struct ceph_fs_client *fsc = ceph_inode_to_fs_client(inode);
	struct ceph_client *cl = fsc->client;
	struct ceph_snap_context *oldest;
	struct writeback_control tmp_wbc = {};
	/*
	 * -ENOMEM: no memory for what ceph_write_kept() needs; -EAGAIN: a
	 * kept folio not sent, see ceph_merge_batch_flush()
	 */
	bool retry = err == -ERESTARTSYS ||
		     ((err == -ENOMEM || err == -EAGAIN) &&
		      ceph_folio_base(folio));

	if (!wbc)
		wbc = &tmp_wbc;
	if (err < 0 && !retry) {
		if (err == -EBLOCKLISTED)
			fsc->blocklisted = true;
		doutc(cl, "%llx.%llx setting mapping error %d %p\n",
		      ceph_vinop(inode), err, folio);
		mapping_set_error(&inode->i_data, err);
		ceph_set_error_write(ci);
		wbc->pages_skipped++;
	}
	/*
	 * Killed by SIGKILL, no memory for the copies ceph_write_kept()
	 * needs, or not sent as another request of the batch failed
	 * (-EAGAIN): try again later.  Or a kept folio is out (or failed),
	 * but a pinned page (GUP) of it may still be written to: it stays
	 * dirty, with its copy, for what is stored there to go out the same
	 * way.  Left clean, the store would dirty it without a copy (no
	 * ceph_page_mkwrite()), and it would go out whole, over what other
	 * clients wrote meanwhile.  It is written back again, with what
	 * changed since, till unpinned: in the current snap context once it
	 * is out, see ceph_kept_move_snapc().
	 */
	if (retry ||
	    (ceph_folio_base(folio) && folio_maybe_dma_pinned(folio))) {
		doutc(cl, "%llx.%llx interrupted page %p: %d\n",
		      ceph_vinop(inode), folio, err);
		/* dirty again with what it had: see ceph_fsync() */
		if (retry)
			atomic_inc(&ci->i_kept_retry);
		if (!err) {
			ceph_kept_move_snapc(inode, folio, snapc);
			ceph_clear_error_write(ci);
		}
		folio_redirty_for_writepage(wbc, folio);
		folio_end_writeback(folio);
		if (atomic_long_dec_return(&fsc->writeback_count) <
				CONGESTION_OFF_THRESH(fsc->mount_options->congestion_kb))
			fsc->write_congested = false;
		return err;
	}
	if (!err) {
		doutc(cl, "%llx.%llx cleaned page %p\n",
		      ceph_vinop(inode), folio);
		ceph_clear_error_write(ci);
		err = 0;  /* vfs expects us to return 0 */
	}
	oldest = ceph_folio_detach_snapc(folio);
	WARN_ON_ONCE(oldest != snapc);
	folio_end_writeback(folio);
	ceph_put_wrbuffer_cap_refs(ci, 1, snapc);
	ceph_put_snap_context(snapc);  /* page's reference */

	if (atomic64_dec_return(&fsc->mdsc->dirty_folios) <= 0) {
		wake_up_all(&fsc->mdsc->flush_end_wq);
		WARN_ON(atomic64_read(&fsc->mdsc->dirty_folios) < 0);
	}

	if (atomic_long_dec_return(&fsc->writeback_count) <
	    CONGESTION_OFF_THRESH(fsc->mount_options->congestion_kb))
		fsc->write_congested = false;

	return err;
}

/*
 * A kept folio under writeback may be dirtied again when that ends, with
 * what it had before, to be retried (see ceph_folio_write_done()).  Not
 * dirty when the range is looked at, it is only waited for: write again
 * then, till no such retry came up meanwhile.  For every caller that
 * needs what was written to the range before on the OSDs.
 */
int ceph_write_and_wait_range(struct inode *inode, loff_t start, loff_t end)
{
	struct ceph_inode_info *ci = ceph_inode(inode);
	int ret, retried;

	do {
		retried = atomic_read(&ci->i_kept_retry);
		ret = filemap_write_and_wait_range(inode->i_mapping, start,
						   end);
	} while (!ret && atomic_read(&ci->i_kept_retry) != retried);
	return ret;
}

/* The same, with the writeback errors reported to @file */
int ceph_file_write_and_wait_range(struct file *file, loff_t start,
				   loff_t end)
{
	struct ceph_inode_info *ci = ceph_inode(file->f_mapping->host);
	int ret, retried;

	do {
		retried = atomic_read(&ci->i_kept_retry);
		ret = file_write_and_wait_range(file, start, end);
	} while (!ret && atomic_read(&ci->i_kept_retry) != retried);
	return ret;
}

/*
 * Write a folio, but leave it locked.
 *
 * If we get a write error, mark the mapping for error, but still adjust the
 * dirty page accounting (i.e., folio is no longer dirty).
 */
static int write_folio_nounlock(struct folio *folio,
		struct writeback_control *wbc)
{
	struct page *page;
	struct inode *inode = folio->mapping->host;
	struct ceph_inode_info *ci = ceph_inode(inode);
	struct ceph_fs_client *fsc = ceph_inode_to_fs_client(inode);
	struct ceph_client *cl = fsc->client;
	struct ceph_snap_context *snapc, *oldest;
	loff_t page_off = folio_pos(folio);
	int err;
	loff_t len = folio_size(folio);
	size_t start, end;
	loff_t wlen;
	struct ceph_writeback_ctl ceph_wbc;
	struct ceph_osd_client *osdc = &fsc->client->osdc;
	struct ceph_osd_request *req;
	bool caching = ceph_is_cache_enabled(inode);
	struct page *bounce_page = NULL;
	u32 alloc_hint_flags = READ_ONCE(fsc->mount_options->alloc_hint_flags);

	doutc(cl, "%llx.%llx folio %p idx %lu\n", ceph_vinop(inode), folio,
	      folio->index);

	if (ceph_inode_is_shutdown(inode)) {
		struct writeback_control tmp_wbc = {};

		/* left dirty, dropped with its accounting with the inode */
		folio_redirty_for_writepage(wbc ?: &tmp_wbc, folio);
		return -EIO;
	}

	/* verify this is a writeable snap context */
	snapc = ceph_folio_snap_context(folio);
	if (!snapc) {
		doutc(cl, "%llx.%llx folio %p not dirty?\n", ceph_vinop(inode),
		      folio);
		return 0;
	}
	oldest = get_oldest_context(inode, &ceph_wbc, snapc);
	if (snapc->seq > oldest->seq) {
		doutc(cl, "%llx.%llx folio %p snapc %p not writeable - noop\n",
		      ceph_vinop(inode), folio, snapc);
		/* we should only noop if called by kswapd */
		WARN_ON(!(current->flags & PF_MEMALLOC));
		ceph_put_snap_context(oldest);
		folio_redirty_for_writepage(wbc, folio);
		return 0;
	}
	ceph_put_snap_context(oldest);

	/* is this a partial page at end of file? */
	if (page_off >= ceph_wbc.i_size) {
		doutc(cl, "%llx.%llx folio at %lu beyond eof %llu\n",
		      ceph_vinop(inode), folio->index, ceph_wbc.i_size);
		folio_invalidate(folio, 0, folio_size(folio));
		return 0;
	}

	/* only the dirty range of the folio goes out */
	ceph_folio_dirty_range(folio, &start, &end);
	if (page_off + start >= ceph_wbc.i_size) {
		doutc(cl, "%llx.%llx folio at %lu dirty range beyond eof %llu\n",
		      ceph_vinop(inode), folio->index, ceph_wbc.i_size);
		ceph_folio_drop_dirty(inode, folio);
		return 0;
	}
	page_off += start;
	len = end - start;

	if (ceph_wbc.i_size < page_off + len)
		len = ceph_wbc.i_size - page_off;

	wlen = IS_ENCRYPTED(inode) ? round_up(len, CEPH_FSCRYPT_BLOCK_SIZE) : len;
	doutc(cl, "%llx.%llx folio %p index %lu on %llu~%llu snapc %p seq %lld\n",
	      ceph_vinop(inode), folio, folio->index, page_off, wlen, snapc,
	      snapc->seq);

	/* wait for a cache write left pending by a previously failed attempt */
	ceph_folio_wait_fscache(folio);

	if (atomic_long_inc_return(&fsc->writeback_count) >
	    CONGESTION_ON_THRESH(fsc->mount_options->congestion_kb))
		fsc->write_congested = true;

	if (ceph_folio_base(folio)) {
		struct ceph_merge_ext ext = {
			.off = page_off, .len = len, .first = 0, .nr = 1,
		};
		u32 xlen;

		/* kept whole, see ceph_folio_keep_base() */
		WARN_ON_ONCE(start);
		ceph_calc_file_object_mapping(&ci->i_layout, page_off, len,
					      &ext.objnum, &ext.objoff, &xlen);
		folio_start_writeback(folio);
		atomic_inc(&ci->i_kept_wb);
		err = ceph_write_kept(inode, &folio, &ext, 1, NULL, snapc,
				      &ceph_wbc);
		/* done if all this client changed is out after all */
		if (err < 0 && (!ext.err || !ceph_kept_pending(folio, len)))
			err = 0;
		err = ceph_folio_write_done(inode, wbc, folio, snapc, err);
		atomic_dec(&ci->i_kept_wb);
		ceph_drop_kept_folio(inode, folio);
		return err;
	}

	req = ceph_osdc_new_request(osdc, &ci->i_layout, ceph_vino(inode),
				    page_off, &wlen, 0,
				    alloc_hint_flags ? 2 : 1,
				    CEPH_OSD_OP_WRITE,
				    CEPH_OSD_FLAG_WRITE, snapc,
				    ceph_wbc.truncate_seq,
				    ceph_wbc.truncate_size, true);
	if (IS_ERR(req)) {
		folio_redirty_for_writepage(wbc, folio);
		if (atomic_long_dec_return(&fsc->writeback_count) <
				CONGESTION_OFF_THRESH(fsc->mount_options->congestion_kb))
			fsc->write_congested = false;
		return PTR_ERR(req);
	}

	if (alloc_hint_flags)
		osd_req_op_alloc_hint_init(req, 1, 0, 0, alloc_hint_flags);

	if (wlen < len)
		len = wlen;

	folio_start_writeback(folio);
	if (caching)
		ceph_folio_start_fscache(folio);
	ceph_fscache_write_to_cache(inode, page_off, len, caching);

	if (IS_ENCRYPTED(inode)) {
		bounce_page = fscrypt_encrypt_pagecache_blocks(folio,
						    CEPH_FSCRYPT_BLOCK_SIZE, 0,
						    GFP_NOFS);
		if (IS_ERR(bounce_page)) {
			folio_redirty_for_writepage(wbc, folio);
			folio_end_writeback(folio);
			ceph_osdc_put_request(req);
			if (atomic_long_dec_return(&fsc->writeback_count) <
					CONGESTION_OFF_THRESH(fsc->mount_options->congestion_kb))
				fsc->write_congested = false;
			return PTR_ERR(bounce_page);
		}
	}

	/* it may be a short write due to an object boundary */
	WARN_ON_ONCE(start + len > folio_size(folio));
	page = bounce_page ? bounce_page : &folio->page;
	osd_req_op_extent_osd_data_pages(req, 0, &page, wlen, start, false,
					 false);
	doutc(cl, "%llx.%llx %llu~%llu (%llu bytes, %sencrypted)\n",
	      ceph_vinop(inode), page_off, len, wlen,
	      IS_ENCRYPTED(inode) ? "" : "not ");

	req->r_mtime = inode_get_mtime(inode);
	ceph_osdc_start_request(osdc, req);
	err = ceph_osdc_wait_request(osdc, req);

	ceph_update_write_metrics(&fsc->mdsc->metric, req->r_start_latency,
				  req->r_end_latency, len, err);
	if (err >= 0 && len > 0)
		ceph_subvolume_metrics_record_io(fsc->mdsc, ci, true, len,
						 req->r_start_latency,
						 req->r_end_latency);
	fscrypt_free_bounce_page(bounce_page);
	ceph_osdc_put_request(req);
	return ceph_folio_write_done(inode, wbc, folio, snapc, err);
}

/*
 * async writeback completion handler.
 *
 * If we get an error, set the mapping error bit, but not the individual
 * page error bits.
 */
static void writepages_finish(struct ceph_osd_request *req)
{
	struct inode *inode = req->r_inode;
	struct ceph_inode_info *ci = ceph_inode(inode);
	struct ceph_client *cl = ceph_inode_to_client(inode);
	struct ceph_osd_data *osd_data;
	int num_pages, total_pages = 0;
	int i, j;
	int rc = req->r_result;
	struct ceph_snap_context *snapc = req->r_snapc;
	struct address_space *mapping = inode->i_mapping;
	struct ceph_fs_client *fsc = ceph_inode_to_fs_client(inode);
	struct ceph_mds_client *mdsc = ceph_sb_to_mdsc(inode->i_sb);
	unsigned int len = 0;
	unsigned int num_ops = req->r_num_ops;
	bool remove_page;

	doutc(cl, "%llx.%llx rc %d\n", ceph_vinop(inode), rc);
	if (rc < 0) {
		mapping_set_error(mapping, rc);
		ceph_set_error_write(ci);
		if (rc == -EBLOCKLISTED)
			fsc->blocklisted = true;
	} else {
		ceph_clear_error_write(ci);
	}

	/*
	 * We lost the cache cap, need to truncate the page before
	 * it is unlocked, otherwise we'd truncate it later in the
	 * page truncation thread, possibly losing some data that
	 * raced its way in
	 */
	remove_page = !(ceph_caps_issued(ci) &
			(CEPH_CAP_FILE_CACHE|CEPH_CAP_FILE_LAZYIO));

	if (num_ops > 1 &&
	    req->r_ops[num_ops - 1].op == CEPH_OSD_OP_SETALLOCHINT)
		num_ops--;

	/* clean all pages */
	for (i = 0; i < num_ops; i++) {
		if (req->r_ops[i].op != CEPH_OSD_OP_WRITE) {
			pr_warn_client(cl,
				"%llx.%llx incorrect op %d req %p index %d tid %llu\n",
				ceph_vinop(inode), req->r_ops[i].op, req, i,
				req->r_tid);
			break;
		}

		osd_data = osd_req_op_extent_osd_data(req, i);
		BUG_ON(osd_data->type != CEPH_OSD_DATA_TYPE_PAGES);
		len += osd_data->length;
		num_pages = calc_pages_for((u64)osd_data->alignment,
					   (u64)osd_data->length);
		total_pages += num_pages;
		for (j = 0; j < num_pages; j++) {
			struct folio *folio = page_folio(osd_data->pages[j]);

			if (fscrypt_is_bounce_folio(folio)) {
				folio = fscrypt_pagecache_folio(folio);
				fscrypt_free_bounce_page(osd_data->pages[j]);
				osd_data->pages[j] = &folio->page;
			}
			WARN_ON(!folio_test_uptodate(folio) &&
				!__ceph_dirty_range(folio->private));

			if (atomic_long_dec_return(&fsc->writeback_count) <
			     CONGESTION_OFF_THRESH(
					fsc->mount_options->congestion_kb))
				fsc->write_congested = false;

			ceph_put_snap_context(ceph_folio_detach_snapc(folio));
			folio_end_writeback(folio);

			if (atomic64_dec_return(&mdsc->dirty_folios) <= 0) {
				wake_up_all(&mdsc->flush_end_wq);
				WARN_ON(atomic64_read(&mdsc->dirty_folios) < 0);
			}

			doutc(cl, "unlocking %p\n", folio);

			if (remove_page)
				generic_error_remove_folio(inode->i_mapping,
							  folio);

			folio_unlock(folio);
		}
		doutc(cl, "%llx.%llx wrote %llu bytes cleaned %d pages\n",
		      ceph_vinop(inode), osd_data->length,
		      rc >= 0 ? num_pages : 0);

		release_pages(osd_data->pages, num_pages);
	}

	ceph_update_write_metrics(&fsc->mdsc->metric, req->r_start_latency,
				  req->r_end_latency, len, rc);

	if (rc >= 0 && len > 0)
		ceph_subvolume_metrics_record_io(mdsc, ci, true, len,
						 req->r_start_latency,
						 req->r_end_latency);

	ceph_put_wrbuffer_cap_refs(ci, total_pages, snapc);

	osd_data = osd_req_op_extent_osd_data(req, 0);
	if (osd_data->pages_from_pool)
		mempool_free(osd_data->pages, ceph_wb_pagevec_pool);
	else
		kfree(osd_data->pages);
	ceph_osdc_put_request(req);
	ceph_dec_osd_stopping_blocker(fsc->mdsc);
}

static inline
bool is_forced_umount(struct address_space *mapping)
{
	struct inode *inode = mapping->host;
	struct ceph_inode_info *ci = ceph_inode(inode);
	struct ceph_fs_client *fsc = ceph_inode_to_fs_client(inode);
	struct ceph_client *cl = fsc->client;

	if (ceph_inode_is_shutdown(inode)) {
		if (ci->i_wrbuffer_ref > 0) {
			pr_warn_ratelimited_client(cl,
				"%llx.%llx %lld forced umount\n",
				ceph_vinop(inode), ceph_ino(inode));
		}
		mapping_set_error(mapping, -EIO);
		return true;
	}

	return false;
}

static inline
unsigned int ceph_define_write_size(struct address_space *mapping)
{
	struct inode *inode = mapping->host;
	struct ceph_fs_client *fsc = ceph_inode_to_fs_client(inode);
	struct ceph_inode_info *ci = ceph_inode(inode);
	unsigned int wsize = ci->i_layout.stripe_unit;

	if (fsc->mount_options->wsize < wsize)
		wsize = fsc->mount_options->wsize;

	return wsize;
}

static inline
void ceph_folio_batch_init(struct ceph_writeback_ctl *ceph_wbc)
{
	folio_batch_init(&ceph_wbc->fbatch);
	ceph_wbc->processed_in_fbatch = 0;
}

static inline
void ceph_folio_batch_reinit(struct ceph_writeback_ctl *ceph_wbc)
{
	folio_batch_release(&ceph_wbc->fbatch);
	ceph_folio_batch_init(ceph_wbc);
}

static inline
void ceph_init_writeback_ctl(struct address_space *mapping,
			     struct writeback_control *wbc,
			     struct ceph_writeback_ctl *ceph_wbc)
{
	ceph_wbc->snapc = NULL;
	ceph_wbc->last_snapc = NULL;

	ceph_wbc->strip_unit_end = 0;
	ceph_wbc->wsize = ceph_define_write_size(mapping);

	ceph_wbc->nr_folios = 0;
	ceph_wbc->max_pages = 0;
	ceph_wbc->locked_pages = 0;

	ceph_wbc->done = false;
	ceph_wbc->should_loop = false;
	ceph_wbc->range_whole = false;

	ceph_wbc->start_index = wbc->range_cyclic ? mapping->writeback_index : 0;
	ceph_wbc->index = ceph_wbc->start_index;
	ceph_wbc->end = -1;

	ceph_wbc->tag = wbc_to_tag(wbc);

	ceph_wbc->op_idx = -1;
	ceph_wbc->num_ops = 0;
	ceph_wbc->offset = 0;
	ceph_wbc->len = 0;
	ceph_wbc->from_pool = false;
	ceph_wbc->err = 0;
	ceph_wbc->pinned_err = false;
	ceph_wbc->mb = NULL;

	ceph_folio_batch_init(ceph_wbc);

	ceph_wbc->pages = NULL;
	ceph_wbc->data_pages = NULL;
}

static inline
int ceph_define_writeback_range(struct address_space *mapping,
				struct writeback_control *wbc,
				struct ceph_writeback_ctl *ceph_wbc)
{
	struct inode *inode = mapping->host;
	struct ceph_fs_client *fsc = ceph_inode_to_fs_client(inode);
	struct ceph_client *cl = fsc->client;

	/* find oldest snap context with dirty data */
	ceph_wbc->snapc = get_oldest_context(inode, ceph_wbc, NULL);
	if (!ceph_wbc->snapc) {
		/* hmm, why does writepages get called when there
		   is no dirty data? */
		doutc(cl, " no snap context with dirty data?\n");
		return -ENODATA;
	}

	doutc(cl, " oldest snapc is %p seq %lld (%d snaps)\n",
	      ceph_wbc->snapc, ceph_wbc->snapc->seq,
	      ceph_wbc->snapc->num_snaps);

	ceph_wbc->should_loop = false;

	if (ceph_wbc->head_snapc && ceph_wbc->snapc != ceph_wbc->last_snapc) {
		/* where to start/end? */
		if (wbc->range_cyclic) {
			ceph_wbc->index = ceph_wbc->start_index;
			ceph_wbc->end = -1;
			if (ceph_wbc->index > 0)
				ceph_wbc->should_loop = true;
			doutc(cl, " cyclic, start at %lu\n", ceph_wbc->index);
		} else {
			ceph_wbc->index = wbc->range_start >> PAGE_SHIFT;
			ceph_wbc->end = wbc->range_end >> PAGE_SHIFT;
			if (wbc->range_start == 0 && wbc->range_end == LLONG_MAX)
				ceph_wbc->range_whole = true;
			doutc(cl, " not cyclic, %lu to %lu\n",
				ceph_wbc->index, ceph_wbc->end);
		}
	} else if (!ceph_wbc->head_snapc) {
		/* Do not respect wbc->range_{start,end}. Dirty pages
		 * in that range can be associated with newer snapc.
		 * They are not writeable until we write all dirty pages
		 * associated with 'snapc' get written */
		if (ceph_wbc->index > 0)
			ceph_wbc->should_loop = true;
		doutc(cl, " non-head snapc, range whole\n");
	}

	ceph_put_snap_context(ceph_wbc->last_snapc);
	ceph_wbc->last_snapc = ceph_wbc->snapc;

	return 0;
}

static inline
bool has_writeback_done(struct ceph_writeback_ctl *ceph_wbc)
{
	return ceph_wbc->done || ceph_wbc->index > ceph_wbc->end;
}

static inline
bool can_next_page_be_processed(struct ceph_writeback_ctl *ceph_wbc,
				unsigned index)
{
	return index < ceph_wbc->nr_folios &&
		ceph_wbc->locked_pages < ceph_wbc->max_pages;
}

static
int ceph_check_folio_before_write(struct address_space *mapping,
				  struct writeback_control *wbc,
				  struct ceph_writeback_ctl *ceph_wbc,
				  struct folio *folio)
{
	struct inode *inode = mapping->host;
	struct ceph_fs_client *fsc = ceph_inode_to_fs_client(inode);
	struct ceph_client *cl = fsc->client;
	struct ceph_snap_context *pgsnapc;

	/* only dirty folios, or our accounting breaks */
	if (unlikely(!folio_test_dirty(folio) || folio->mapping != mapping)) {
		doutc(cl, "!dirty or !mapping %p\n", folio);
		return -ENODATA;
	}

	/* only if matching snap context */
	pgsnapc = ceph_folio_snap_context(folio);
	if (pgsnapc != ceph_wbc->snapc) {
		doutc(cl, "folio snapc %p %lld != oldest %p %lld\n",
		      pgsnapc, pgsnapc->seq,
		      ceph_wbc->snapc, ceph_wbc->snapc->seq);

		if (!ceph_wbc->should_loop && !ceph_wbc->head_snapc &&
		    wbc->sync_mode != WB_SYNC_NONE)
			ceph_wbc->should_loop = true;

		return -ENODATA;
	}

	if (folio_pos(folio) >= ceph_wbc->i_size) {
		doutc(cl, "folio at %lu beyond eof %llu\n",
		      folio->index, ceph_wbc->i_size);

		if ((ceph_wbc->size_stable ||
		    folio_pos(folio) >= i_size_read(inode)) &&
		    folio_clear_dirty_for_io(folio))
			folio_invalidate(folio, 0, folio_size(folio));

		return -ENODATA;
	}

	/*
	 * A dirty range that a truncate moved EOF below (before the page
	 * cache got truncated): nothing of it is to be written, and the
	 * clean bytes in front of it, which may be zeros or stale data of
	 * another lazy I/O writer, must not go out either.  The head's EOF
	 * is read now, not when this pass began: writes that extended the
	 * file since then (into this folio too, which is locked now) must
	 * not look like a truncate.
	 */
	{
		loff_t isize = ceph_wbc->size_stable ? ceph_wbc->i_size :
						       i_size_read(inode);
		size_t start, end;

		ceph_folio_dirty_range(folio, &start, &end);
		if (folio_pos(folio) + start >= isize) {
			doutc(cl, "folio at %lu dirty range beyond eof %llu\n",
			      folio->index, isize);
			if (folio_clear_dirty_for_io(folio))
				ceph_folio_drop_dirty(inode, folio);
			return -ENODATA;
		}
	}

	if (ceph_wbc->strip_unit_end &&
	    (folio->index > ceph_wbc->strip_unit_end)) {
		doutc(cl, "end of strip unit %p\n", folio);
		return -E2BIG;
	}

	return 0;
}

static inline
void __ceph_allocate_page_array(struct ceph_writeback_ctl *ceph_wbc,
				unsigned int max_pages)
{
	ceph_wbc->pages = kmalloc_objs(*ceph_wbc->pages, max_pages, GFP_NOFS);
	if (!ceph_wbc->pages) {
		ceph_wbc->from_pool = true;
		ceph_wbc->pages = mempool_alloc(ceph_wb_pagevec_pool, GFP_NOFS);
		BUG_ON(!ceph_wbc->pages);
	}
}

static inline
void ceph_allocate_page_array(struct address_space *mapping,
			      struct ceph_writeback_ctl *ceph_wbc,
			      struct folio *folio)
{
	struct inode *inode = mapping->host;
	struct ceph_inode_info *ci = ceph_inode(inode);
	u64 objnum;
	u64 objoff;
	u32 xlen;

	/* prepare async write request */
	ceph_wbc->offset = (u64)folio_pos(folio);
	ceph_calc_file_object_mapping(&ci->i_layout,
					ceph_wbc->offset, ceph_wbc->wsize,
					&objnum, &objoff, &xlen);

	ceph_wbc->num_ops = 1;
	ceph_wbc->strip_unit_end = folio->index + ((xlen - 1) >> PAGE_SHIFT);

	BUG_ON(ceph_wbc->pages);
	ceph_wbc->max_pages = calc_pages_for(0, (u64)xlen);
	__ceph_allocate_page_array(ceph_wbc, ceph_wbc->max_pages);

	ceph_wbc->len = 0;
}

/* The file range writeback sends of a dirty folio: [*start, *end) */
static void ceph_folio_write_range(const struct folio *folio,
				   u64 *start, u64 *end)
{
	size_t s, e;

	ceph_folio_dirty_range(folio, &s, &e);
	*start = folio_pos(folio) + s;
	*end = folio_pos(folio) + e;
}

static inline
bool is_folio_index_contiguous(const struct ceph_writeback_ctl *ceph_wbc,
			      const struct folio *folio)
{
	u64 start, end;

	ceph_folio_write_range(folio, &start, &end);
	return start == ceph_wbc->offset + ceph_wbc->len;
}

static inline
bool is_num_ops_too_big(struct ceph_fs_client *fsc,
			struct ceph_writeback_ctl *ceph_wbc)
{
	unsigned int extra_ops =
		READ_ONCE(fsc->mount_options->alloc_hint_flags) ? 1 : 0;

	return ceph_wbc->num_ops + extra_ops >=
		(ceph_wbc->from_pool ? CEPH_OSD_SLAB_OPS : CEPH_OSD_MAX_OPS);
}

static inline
bool is_write_congestion_happened(struct ceph_fs_client *fsc)
{
	return atomic_long_inc_return(&fsc->writeback_count) >
		CONGESTION_ON_THRESH(fsc->mount_options->congestion_kb);
}

static inline int move_dirty_folio_in_page_array(struct address_space *mapping,
		struct writeback_control *wbc,
		struct ceph_writeback_ctl *ceph_wbc, struct folio *folio)
{
	struct inode *inode = mapping->host;
	struct ceph_fs_client *fsc = ceph_inode_to_fs_client(inode);
	struct ceph_client *cl = fsc->client;
	struct page **pages = ceph_wbc->pages;
	unsigned int index = ceph_wbc->locked_pages;
	gfp_t gfp_flags = ceph_wbc->locked_pages ? GFP_NOWAIT : GFP_NOFS;

	if (IS_ENCRYPTED(inode)) {
		pages[index] = fscrypt_encrypt_pagecache_blocks(folio,
								PAGE_SIZE,
								0,
								gfp_flags);
		if (IS_ERR(pages[index])) {
			int err = PTR_ERR(pages[index]);

			if (err == -EINVAL) {
				pr_err_client(cl, "inode->i_blkbits=%hhu\n",
						inode->i_blkbits);
			}

			/* better not fail on first page! */
			BUG_ON(ceph_wbc->locked_pages == 0);

			pages[index] = NULL;
			return err;
		}
	} else {
		pages[index] = &folio->page;
	}

	ceph_wbc->locked_pages++;

	return 0;
}

/* Write back the folios gathered in @mb, then unlock and release them. */
static void ceph_merge_batch_flush(struct inode *inode,
				   struct writeback_control *wbc,
				   struct ceph_writeback_ctl *ceph_wbc,
				   struct ceph_merge_batch *mb)
{
	int i, e = 0, err;

	if (!mb->nr_folios)
		return;
	err = ceph_write_kept(inode, mb->folios, mb->ext, mb->nr_exts,
			      &mb->buf, ceph_wbc->snapc, ceph_wbc);
	for (i = 0; i < mb->nr_folios; i++) {
		struct folio *folio = mb->folios[i];
		const struct ceph_merge_ext *ext;
		size_t len;
		int rc;

		if (i == mb->ext[e].first + mb->ext[e].nr)
			e++;
		ext = &mb->ext[e];
		/* as much as was sent of it */
		len = min_t(u64, folio_size(folio),
			    ext->off + ext->len - folio_pos(folio));
		/*
		 * The error is this folio's only if its run is not all out
		 * and some change of it is not: other requests may have
		 * failed.  The error of its own request if it has one.
		 * Redirtied on an error worth a retry: tell the caller.
		 */
		if (!ext->err || !ceph_kept_pending(folio, len))
			rc = 0;
		else if (ext->err == CEPH_EXT_UNSENT)
			rc = -EAGAIN;
		else
			rc = ext->err < 0 ? ext->err : err;
		rc = ceph_folio_write_done(inode, wbc, folio,
					   ceph_folio_snap_context(folio), rc);
		atomic_dec(&ceph_inode(inode)->i_kept_wb);
		if (rc < 0 && rc != -EAGAIN && rc != -ENOMEM &&
		    rc != -ERESTARTSYS && folio_test_dirty(folio))
			ceph_wbc->pinned_err = true;
		/* not sent: what failed is the request that made it so */
		if (rc == -EAGAIN)
			rc = err;
		if (rc < 0 && !ceph_wbc->err)
			ceph_wbc->err = rc;
		ceph_drop_kept_folio(inode, folio);
		folio_unlock(folio);
		folio_put(folio);
	}
	mb->nr_folios = 0;
	mb->nr_exts = 0;
	mb->bytes = 0;
}

/* Send what is left gathered in the writeback's merge batch, and free it */
static void ceph_merge_batch_finish(struct inode *inode,
				    struct writeback_control *wbc,
				    struct ceph_writeback_ctl *ceph_wbc)
{
	if (!ceph_wbc->mb)
		return;
	ceph_merge_batch_flush(inode, wbc, ceph_wbc, ceph_wbc->mb);
	kvfree(ceph_wbc->mb);
	ceph_wbc->mb = NULL;
}

static
void ceph_process_folio_batch(struct address_space *mapping,
			      struct writeback_control *wbc,
			      struct ceph_writeback_ctl *ceph_wbc)
{
	struct inode *inode = mapping->host;
	struct ceph_fs_client *fsc = ceph_inode_to_fs_client(inode);
	struct ceph_client *cl = fsc->client;
	struct ceph_merge_batch *mb = ceph_wbc->mb;
	struct folio *folio = NULL;
	u64 start, end;
	loff_t isize;
	unsigned i;
	int rc;

	for (i = 0; can_next_page_be_processed(ceph_wbc, i); i++) {
		folio = ceph_wbc->fbatch.folios[i];

		if (!folio)
			continue;

		doutc(cl, "? %p idx %lu, folio_test_writeback %#x, "
			"folio_test_dirty %#x, folio_test_locked %#x\n",
			folio, folio->index, folio_test_writeback(folio),
			folio_test_dirty(folio),
			folio_test_locked(folio));

wait:
		if (folio_test_writeback(folio) ||
		    folio_test_private_2(folio) /* [DEPRECATED] */) {
			doutc(cl, "waiting on writeback %p\n", folio);
			/* not with the folios gathered locked */
			if (mb)
				ceph_merge_batch_flush(inode, wbc, ceph_wbc, mb);
			folio_wait_writeback(folio);
			folio_wait_private_2(folio); /* [DEPRECATED] */
			/*
			 * Then look at it again: it may have got dirty again
			 * before its writeback ended (a kept folio that is
			 * pinned, see ceph_folio_write_done()), with bytes
			 * that writeback did not send, and a WB_SYNC_ALL
			 * writeback must not return without them.
			 */
		}

		if (ceph_wbc->locked_pages == 0 && !(mb && mb->nr_folios)) {
			folio_lock(folio);
		} else if (!folio_trylock(folio)) {
			if (ceph_wbc->locked_pages)
				break;
			/*
			 * Only the folios gathered in @mb are locked: send
			 * them first, then wait for this one.  Breaking out
			 * here would skip it in this pass, as the caller
			 * goes on past the rest of the batch when nothing
			 * is left locked, and a WB_SYNC_ALL writeback would
			 * return with it still dirty.
			 */
			ceph_merge_batch_flush(inode, wbc, ceph_wbc, mb);
			folio_lock(folio);
		}

		/* under writeback again since the wait: wait for it again */
		if (folio_test_writeback(folio) ||
		    folio_test_private_2(folio) /* [DEPRECATED] */) {
			folio_unlock(folio);
			if (ceph_wbc->locked_pages)
				break;
			goto wait;
		}

		rc = ceph_check_folio_before_write(mapping, wbc,
						   ceph_wbc, folio);
		if (rc == -ENODATA) {
			folio_unlock(folio);
			folio_put(folio);
			ceph_wbc->fbatch.folios[i] = NULL;
			continue;
		} else if (rc == -E2BIG) {
			folio_unlock(folio);
			break;
		}

		/*
		 * Of a folio dirtied through a shared mapping without Fb,
		 * only the bytes changed go out, see ceph_write_kept(),
		 * together with others like it in the same object: first
		 * send what was gathered for a plain write so far.
		 */
		if (ceph_folio_base(folio)) {
			if (ceph_wbc->locked_pages) {
				folio_unlock(folio);
				break;
			}
			if (!folio_clear_dirty_for_io(folio)) {
				folio_unlock(folio);
				folio_put(folio);
				ceph_wbc->fbatch.folios[i] = NULL;
				continue;
			}
			wbc->nr_to_write -= folio_nr_pages(folio);
			if (!mb) {
				mb = ceph_wbc->mb = kvzalloc(sizeof(*mb), GFP_NOFS);
				if (mb)
					mb->max_bytes =
						min_t(size_t, CEPH_MERGE_MAX_BYTES,
						      fsc->mount_options->wsize);
			}
			if (!mb) {
				/* on its own then */
				rc = write_folio_nounlock(folio, wbc);
				if (rc < 0) {
					doutc(cl, "%llx.%llx folio %p: %d\n",
					      ceph_vinop(inode), folio, rc);
					if (!ceph_wbc->err)
						ceph_wbc->err = rc;
				}
				folio_unlock(folio);
				folio_put(folio);
				ceph_wbc->fbatch.folios[i] = NULL;
				continue;
			}
			/*
			 * As far as EOF now that the folio is locked: a write
			 * may have moved it into the folio since this pass
			 * began, and the folio gets cleaned as a whole.
			 */
			isize = ceph_wbc->size_stable ? ceph_wbc->i_size :
							i_size_read(inode);
			/*
			 * Or a truncate moved EOF in front of it since it was
			 * checked (the page cache is truncated after i_size
			 * is set): nothing of it is to be written then.
			 */
			if (folio_pos(folio) >= isize) {
				ceph_folio_drop_dirty(inode, folio);
				folio_unlock(folio);
				folio_put(folio);
				ceph_wbc->fbatch.folios[i] = NULL;
				continue;
			}
			if (!ceph_merge_batch_add(inode, mb, folio, isize)) {
				ceph_merge_batch_flush(inode, wbc, ceph_wbc, mb);
				WARN_ON_ONCE(!ceph_merge_batch_add(inode, mb, folio,
								   isize));
			}
			folio_start_writeback(folio);
			atomic_inc(&ceph_inode(inode)->i_kept_wb);
			if (is_write_congestion_happened(fsc))
				fsc->write_congested = true;
			ceph_wbc->fbatch.folios[i] = NULL;
			continue;
		}
		if (mb)
			ceph_merge_batch_flush(inode, wbc, ceph_wbc, mb);

		/*
		 * Nor may it need an extent beyond the request's ops: check
		 * that before the folio is cleaned, as redirtying it would
		 * lose its dirty range.
		 */
		if (ceph_wbc->locked_pages &&
		    !is_folio_index_contiguous(ceph_wbc, folio) &&
		    is_num_ops_too_big(fsc, ceph_wbc)) {
			folio_unlock(folio);
			break;
		}

		if (!folio_clear_dirty_for_io(folio)) {
			doutc(cl, "%p !folio_clear_dirty_for_io\n", folio);
			folio_unlock(folio);
			folio_put(folio);
			ceph_wbc->fbatch.folios[i] = NULL;
			continue;
		}

		/*
		 * We have something to write.  If this is
		 * the first locked page this time through,
		 * calculate max possible write size and
		 * allocate a page array
		 */
		if (ceph_wbc->locked_pages == 0) {
			ceph_allocate_page_array(mapping, ceph_wbc, folio);
			/* the first op starts where the folio's range does */
			ceph_folio_write_range(folio, &ceph_wbc->offset, &end);
		} else if (!is_folio_index_contiguous(ceph_wbc, folio)) {
			ceph_wbc->num_ops++;
			ceph_folio_write_range(folio, &ceph_wbc->offset,
					       &end);
			ceph_wbc->len = 0;
		}

		/* note position of first page in fbatch */
		doutc(cl, "%llx.%llx will write folio %p idx %lu\n",
		      ceph_vinop(inode), folio, folio->index);

		rc = move_dirty_folio_in_page_array(mapping, wbc, ceph_wbc,
				folio);
		if (rc) {
			/* Did we just begin a new contiguous op? Nevermind! */
			if (ceph_wbc->len == 0)
				ceph_wbc->num_ops--;

			folio_redirty_for_writepage(wbc, folio);
			folio_unlock(folio);
			break;
		}

		if (is_write_congestion_happened(fsc))
			fsc->write_congested = true;

		ceph_wbc->fbatch.folios[i] = NULL;
		ceph_folio_write_range(folio, &start, &end);
		ceph_wbc->len += end - start;
	}

	/* kept folios gathered stay locked for the next folio batch */
	ceph_wbc->processed_in_fbatch = i;
}

static inline
void ceph_shift_unused_folios_left(struct folio_batch *fbatch)
{
	unsigned j, n = 0;

	/* shift unused page to beginning of fbatch */
	for (j = 0; j < folio_batch_count(fbatch); j++) {
		if (!fbatch->folios[j])
			continue;

		if (n < j) {
			fbatch->folios[n] = fbatch->folios[j];
		}

		n++;
	}

	fbatch->nr = n;
}

static void ceph_undo_wrbuffer_claim(struct inode *inode, struct folio *folio)
{
	struct ceph_snap_context *snapc = ceph_folio_detach_snapc(folio);

	if (!snapc)
		return;
	ceph_put_wrbuffer_cap_refs(ceph_inode(inode), 1, snapc);
	ceph_put_snap_context(snapc);
}

static
int ceph_submit_write(struct address_space *mapping,
			struct writeback_control *wbc,
			struct ceph_writeback_ctl *ceph_wbc)
{
	struct inode *inode = mapping->host;
	struct ceph_inode_info *ci = ceph_inode(inode);
	struct ceph_fs_client *fsc = ceph_inode_to_fs_client(inode);
	struct ceph_client *cl = fsc->client;
	struct ceph_vino vino = ceph_vino(inode);
	struct ceph_osd_request *req = NULL;
	struct folio *folio = NULL;
	bool caching = ceph_is_cache_enabled(inode);
	u32 alloc_hint_flags;
	unsigned int hint_ops, write_ops;
	u64 offset, start, end, last_len = 0;
	u64 len;
	unsigned int i, align;

new_request:
	folio = ceph_fscrypt_pagecache_folio(page_folio(ceph_wbc->pages[0]));
	ceph_folio_write_range(folio, &offset, &end);
	len = ceph_wbc->wsize;
	alloc_hint_flags = READ_ONCE(fsc->mount_options->alloc_hint_flags);
	hint_ops = alloc_hint_flags ? 1 : 0;
	write_ops = min_t(unsigned int, ceph_wbc->num_ops,
			  CEPH_OSD_MAX_OPS - hint_ops);

	req = ceph_osdc_new_request(&fsc->client->osdc,
				    &ci->i_layout, vino,
				    offset, &len, 0, write_ops + hint_ops,
				    CEPH_OSD_OP_WRITE, CEPH_OSD_FLAG_WRITE,
				    ceph_wbc->snapc, ceph_wbc->truncate_seq,
				    ceph_wbc->truncate_size, false);
	if (IS_ERR(req)) {
		write_ops = min_t(unsigned int, ceph_wbc->num_ops,
				  CEPH_OSD_SLAB_OPS - hint_ops);
		req = ceph_osdc_new_request(&fsc->client->osdc,
					    &ci->i_layout, vino,
					    offset, &len, 0,
					    write_ops + hint_ops,
					    CEPH_OSD_OP_WRITE,
					    CEPH_OSD_FLAG_WRITE,
					    ceph_wbc->snapc,
					    ceph_wbc->truncate_seq,
					    ceph_wbc->truncate_size,
					    true);
		BUG_ON(IS_ERR(req));
	}

	if (alloc_hint_flags)
		osd_req_op_alloc_hint_init(req, write_ops, 0, 0,
					   alloc_hint_flags);

	folio = ceph_fscrypt_pagecache_folio(
			page_folio(ceph_wbc->pages[ceph_wbc->locked_pages - 1]));
	ceph_folio_write_range(folio, &start, &end);
	BUG_ON(len < end - offset);

	if (!ceph_inc_osd_stopping_blocker(fsc->mdsc)) {
		for (i = 0; i < ceph_wbc->locked_pages; i++) {
			folio = page_folio(ceph_wbc->pages[i]);
			if (fscrypt_is_bounce_folio(folio)) {
				folio = fscrypt_pagecache_folio(folio);
				fscrypt_free_bounce_page(ceph_wbc->pages[i]);
			}

			if (atomic_long_dec_return(&fsc->writeback_count) <
			    CONGESTION_OFF_THRESH(fsc->mount_options->congestion_kb))
				fsc->write_congested = false;

			ceph_undo_wrbuffer_claim(inode, folio);
			folio_redirty_for_writepage(wbc, folio);
			folio_unlock(folio);
			folio_put(folio);
		}

		if (ceph_wbc->from_pool) {
			mempool_free(ceph_wbc->pages, ceph_wb_pagevec_pool);
			ceph_wbc->from_pool = false;
		} else {
			kfree(ceph_wbc->pages);
		}
		ceph_wbc->pages = NULL;
		ceph_wbc->locked_pages = 0;

		ceph_osdc_put_request(req);
		return -EIO;
	}

	req->r_callback = writepages_finish;
	req->r_inode = inode;

	/* Format the osd request message and submit the write */
	len = 0;
	ceph_wbc->data_pages = ceph_wbc->pages;
	ceph_wbc->op_idx = 0;
	align = offset_in_page(offset);
	for (i = 0; i < ceph_wbc->locked_pages; i++) {
		u64 cur_offset;

		folio = ceph_fscrypt_pagecache_folio(page_folio(ceph_wbc->pages[i]));
		ceph_folio_write_range(folio, &cur_offset, &end);

		/*
		 * Discontinuity in page range? Ceph can handle that by just passing
		 * multiple extents in the write op.
		 */
		if (offset + len != cur_offset) {
			/* If it's full, stop here */
			if (ceph_wbc->op_idx + 1 == write_ops)
				break;

			/* Kick off an fscache write with what we have so far. */
			ceph_fscache_write_to_cache(inode, offset, len, caching);

			/* Start a new extent */
			osd_req_op_extent_dup_last(req, ceph_wbc->op_idx,
						   cur_offset - offset);

			doutc(cl, "got pages at %llu~%llu\n", offset, len);

			osd_req_op_extent_osd_data_pages(req, ceph_wbc->op_idx,
							 ceph_wbc->data_pages,
							 len, align,
							 ceph_wbc->from_pool,
							 false);
			osd_req_op_extent_update(req, ceph_wbc->op_idx, len);

			len = 0;
			offset = cur_offset;
			align = offset_in_page(offset);
			ceph_wbc->data_pages = ceph_wbc->pages + i;
			ceph_wbc->op_idx++;
		}

		folio_start_writeback(folio);

		if (caching)
			ceph_folio_start_fscache(folio);

		last_len = end - cur_offset;
		len += last_len;
	}

	ceph_fscache_write_to_cache(inode, offset, len, caching);

	if (ceph_wbc->size_stable) {
		len = min(len, ceph_wbc->i_size - offset);
	} else if (i == ceph_wbc->locked_pages) {
		/* writepages_finish() clears writeback pages
		 * according to the data length, so make sure
		 * data length covers all locked pages */
		u64 min_len = len + 1 - last_len;

		len = min(len, get_writepages_data_length(inode,
						 page_folio(ceph_wbc->pages[i - 1]),
						 offset));
		len = max(len, min_len);
	}

	if (IS_ENCRYPTED(inode))
		len = round_up(len, CEPH_FSCRYPT_BLOCK_SIZE);

	doutc(cl, "got pages at %llu~%llu\n", offset, len);

	if (IS_ENCRYPTED(inode) &&
	    ((offset | len) & ~CEPH_FSCRYPT_BLOCK_MASK)) {
		pr_warn_client(cl,
			"bad encrypted write offset=%lld len=%llu\n",
			offset, len);
	}

	osd_req_op_extent_osd_data_pages(req, ceph_wbc->op_idx,
					 ceph_wbc->data_pages, len,
					 align, ceph_wbc->from_pool, false);
	osd_req_op_extent_update(req, ceph_wbc->op_idx, len);

	BUG_ON(ceph_wbc->op_idx + 1 != write_ops);

	ceph_wbc->from_pool = false;
	if (i < ceph_wbc->locked_pages) {
		BUG_ON(ceph_wbc->num_ops <= write_ops);
		ceph_wbc->num_ops -= write_ops;
		ceph_wbc->locked_pages -= i;

		/* allocate new pages array for next request */
		ceph_wbc->data_pages = ceph_wbc->pages;
		__ceph_allocate_page_array(ceph_wbc, ceph_wbc->locked_pages);
		memcpy(ceph_wbc->pages, ceph_wbc->data_pages + i,
			ceph_wbc->locked_pages * sizeof(*ceph_wbc->pages));
		memset(ceph_wbc->data_pages + i, 0,
			ceph_wbc->locked_pages * sizeof(*ceph_wbc->pages));
	} else {
		BUG_ON(ceph_wbc->num_ops != write_ops);
		/* request message now owns the pages array */
		ceph_wbc->pages = NULL;
	}

	req->r_mtime = inode_get_mtime(inode);
	ceph_osdc_start_request(&fsc->client->osdc, req);
	req = NULL;

	wbc->nr_to_write -= i;
	if (ceph_wbc->pages)
		goto new_request;

	return 0;
}

static
void ceph_wait_until_current_writes_complete(struct address_space *mapping,
					     struct writeback_control *wbc,
					     struct ceph_writeback_ctl *ceph_wbc)
{
	struct folio *folio;
	unsigned i, nr;

	if (wbc->sync_mode != WB_SYNC_NONE &&
	    ceph_wbc->start_index == 0 && /* all dirty pages were checked */
	    !ceph_wbc->head_snapc) {
		ceph_wbc->index = 0;

		while ((ceph_wbc->index <= ceph_wbc->end) &&
			(nr = filemap_get_folios_tag(mapping,
						     &ceph_wbc->index,
						     (pgoff_t)-1,
						     PAGECACHE_TAG_WRITEBACK,
						     &ceph_wbc->fbatch))) {
			for (i = 0; i < nr; i++) {
				struct ceph_snap_context *snapc;

				folio = ceph_wbc->fbatch.folios[i];
				/* not locked: the range may go away meanwhile */
				rcu_read_lock();
				snapc = ceph_folio_snap_context(folio);
				rcu_read_unlock();
				if (snapc != ceph_wbc->snapc)
					continue;
				folio_wait_writeback(folio);
			}

			folio_batch_release(&ceph_wbc->fbatch);
			cond_resched();
		}
	}
}

/*
 * initiate async writeback
 */
/*
 * Put a reference to @inode from its own writeback: if it is the last,
 * have it put from the inode work instead (its eviction would wait for
 * this writeback to end).
 */
static void ceph_iput_from_writeback(struct inode *inode)
{
	struct ceph_inode_info *ci = ceph_inode(inode);

	/*
	 * The work puts the reference it is queued with.  If it is queued
	 * already, it holds one of its own until it runs: ours is not the
	 * last then, unless it ran meanwhile, and then it can be queued.
	 */
	while (!iput_if_not_last(inode)) {
		if (queue_work(ceph_inode_to_fs_client(inode)->inode_wq,
			       &ci->i_work))
			return;
		cond_resched();
	}
}

static int ceph_writepages_start(struct address_space *mapping,
				 struct writeback_control *wbc)
{
	struct inode *inode = mapping->host;
	struct ceph_fs_client *fsc = ceph_inode_to_fs_client(inode);
	struct ceph_client *cl = fsc->client;
	struct ceph_writeback_ctl ceph_wbc;
	struct inode *held;
	int rc = 0;

	if (wbc->sync_mode == WB_SYNC_NONE && fsc->write_congested)
		return 0;

	doutc(cl, "%llx.%llx (mode=%s)\n", ceph_vinop(inode),
	      wbc->sync_mode == WB_SYNC_NONE ? "NONE" :
	      (wbc->sync_mode == WB_SYNC_ALL ? "ALL" : "HOLD"));

	if (is_forced_umount(mapping)) {
		/*
		 * What is dirty here can never be written back now.  Left
		 * dirty, each folio keeps its Fb cap ref, which holds the
		 * inode, and its count in the dirty folios that umount
		 * waits for.  ceph_purge_inode_cap() has them invalidated
		 * when it removes the caps of a shut down inode, but the
		 * session may have been closed (the client evicted), and
		 * the caps removed, before the shut down.  Have them
		 * dropped now, but not from here: putting the last Fb cap
		 * ref may put the last reference to the inode, and its
		 * eviction would wait for this writeback.
		 */
		if (mapping_tagged(mapping, PAGECACHE_TAG_DIRTY))
			ceph_queue_invalidate(inode);
		return -EIO;
	}

	/*
	 * Kept folios complete here, not in an OSD callback: putting their
	 * Fb cap refs may put what holds the inode.  Hold it meanwhile,
	 * for its eviction would wait for this writeback.  (Not held if
	 * it is being freed: nothing holds a cap ref then.)
	 */
	held = igrab(inode);

	ceph_init_writeback_ctl(mapping, wbc, &ceph_wbc);

	if (!ceph_inc_osd_stopping_blocker(fsc->mdsc)) {
		rc = -EIO;
		goto out;
	}

retry:
	rc = ceph_define_writeback_range(mapping, wbc, &ceph_wbc);
	if (rc == -ENODATA) {
		/* hmm, why does writepages get called when there
		   is no dirty data? */
		rc = 0;
		goto dec_osd_stopping_blocker;
	}

	/*
	 * A kept folio under writeback elsewhere may be redirtied when that
	 * ends, with what it had before (an error to retry, or pinned, see
	 * ceph_folio_write_done()); it is not tagged below, and waiting
	 * for its writeback would not write it.  Wait for it first.  (For
	 * sync(2) and syncfs(2); ceph_fsync() writes again instead, as this
	 * is not called if nothing is dirty.)
	 */
	if (wbc->sync_mode == WB_SYNC_ALL &&
	    atomic_read(&ceph_inode(inode)->i_kept_wb))
		filemap_fdatawait_range_keep_errors(mapping, 0, LLONG_MAX);

	if (wbc->sync_mode == WB_SYNC_ALL || wbc->tagged_writepages)
		tag_pages_for_writeback(mapping, ceph_wbc.index, ceph_wbc.end);

	while (!has_writeback_done(&ceph_wbc)) {
		BUG_ON(ceph_wbc.locked_pages);
		BUG_ON(ceph_wbc.pages);

		ceph_wbc.max_pages = ceph_wbc.wsize >> PAGE_SHIFT;

get_more_pages:
		ceph_folio_batch_reinit(&ceph_wbc);

		ceph_wbc.nr_folios = filemap_get_folios_tag(mapping,
							    &ceph_wbc.index,
							    ceph_wbc.end,
							    ceph_wbc.tag,
							    &ceph_wbc.fbatch);
		doutc(cl, "pagevec_lookup_range_tag for tag %#x got %d\n",
			ceph_wbc.tag, ceph_wbc.nr_folios);

		if (!ceph_wbc.nr_folios && !ceph_wbc.locked_pages)
			break;

process_folio_batch:
		ceph_process_folio_batch(mapping, wbc, &ceph_wbc);
		ceph_shift_unused_folios_left(&ceph_wbc.fbatch);

		/* did we get anything? */
		if (!ceph_wbc.locked_pages)
			goto release_folios;

		if (ceph_wbc.processed_in_fbatch) {
			if (folio_batch_count(&ceph_wbc.fbatch) == 0 &&
			    ceph_wbc.locked_pages < ceph_wbc.max_pages) {
				doutc(cl, "reached end fbatch, trying for more\n");
				goto get_more_pages;
			}
		}

		rc = ceph_submit_write(mapping, wbc, &ceph_wbc);
		if (rc) {
			/* the OSD client is being torn down, don't retry */
			folio_batch_release(&ceph_wbc.fbatch);
			goto dec_osd_stopping_blocker;
		}

		ceph_wbc.locked_pages = 0;
		ceph_wbc.strip_unit_end = 0;

		if (folio_batch_count(&ceph_wbc.fbatch) > 0) {
			ceph_wbc.nr_folios =
				folio_batch_count(&ceph_wbc.fbatch);
			goto process_folio_batch;
		}

release_folios:
		/*
		 * We stop writing back only if we are not doing
		 * integrity sync. In case of integrity sync we have to
		 * keep going until we have written all the pages
		 * we tagged for writeback prior to entering this loop.
		 * (Kept folios count too, even if only gathered so far.)
		 * Nor once killed: the rest would only be redirtied.
		 */
		if ((wbc->nr_to_write <= 0 && wbc->sync_mode == WB_SYNC_NONE) ||
		    ceph_wbc.err == -ERESTARTSYS)
			ceph_wbc.done = true;

		doutc(cl, "folio_batch release on %d folios (%p)\n",
		      (int)ceph_wbc.fbatch.nr,
		      ceph_wbc.fbatch.nr ? ceph_wbc.fbatch.folios[0] : NULL);
		folio_batch_release(&ceph_wbc.fbatch);
	}

	/*
	 * The kept folios gathered are under writeback: send them before
	 * waiting for this snap context's writes below.
	 */
	ceph_merge_batch_finish(inode, wbc, &ceph_wbc);

	/*
	 * Not after a pinned kept folio failed, though: it stays dirty in
	 * its snap context, and writing it again would fail again.
	 */
	if (ceph_wbc.should_loop && !ceph_wbc.done && !ceph_wbc.pinned_err) {
		/* more to do; loop back to beginning of file */
		doutc(cl, "looping back to beginning of file\n");
		/* OK even when start_index == 0 */
		ceph_wbc.end = ceph_wbc.start_index - 1;

		/* to write dirty pages associated with next snapc,
		 * we need to wait until current writes complete */
		ceph_wait_until_current_writes_complete(mapping, wbc, &ceph_wbc);

		ceph_wbc.start_index = 0;
		ceph_wbc.index = 0;
		goto retry;
	}

	if (wbc->range_cyclic || (ceph_wbc.range_whole && wbc->nr_to_write > 0))
		mapping->writeback_index = ceph_wbc.index;

dec_osd_stopping_blocker:
	ceph_merge_batch_finish(inode, wbc, &ceph_wbc);
	ceph_dec_osd_stopping_blocker(fsc->mdsc);

out:
	/* e.g. -ENOMEM: a WB_SYNC_ALL writeback is tried again then */
	if (!rc)
		rc = ceph_wbc.err;
	ceph_put_snap_context(ceph_wbc.last_snapc);
	if (held)
		ceph_iput_from_writeback(held);
	doutc(cl, "%llx.%llx dend - startone, rc = %d\n", ceph_vinop(inode),
	      rc);

	return rc;
}

/*
 * See if a given @snapc is either writeable, or already written.
 */
static int context_is_writeable_or_written(struct inode *inode,
					   struct ceph_snap_context *snapc)
{
	struct ceph_snap_context *oldest = get_oldest_context(inode, NULL, NULL);
	int ret = !oldest || snapc->seq <= oldest->seq;

	ceph_put_snap_context(oldest);
	return ret;
}

/**
 * ceph_find_incompatible - find an incompatible context and return it
 * @folio: folio being dirtied
 *
 * We are only allowed to write into/dirty a folio if the folio is
 * clean, or already dirty within the same snap context. Returns a
 * conflicting context if there is one, NULL if there isn't, or a
 * negative error code on other errors.
 *
 * Must be called with folio lock held.
 */
static struct ceph_snap_context *
ceph_find_incompatible(struct folio *folio)
{
	struct inode *inode = folio->mapping->host;
	struct ceph_client *cl = ceph_inode_to_client(inode);
	struct ceph_inode_info *ci = ceph_inode(inode);

	if (ceph_inode_is_shutdown(inode)) {
		doutc(cl, " %llx.%llx folio %p is shutdown\n",
		      ceph_vinop(inode), folio);
		return ERR_PTR(-ESTALE);
	}

	for (;;) {
		struct ceph_snap_context *snapc, *oldest;

		folio_wait_writeback(folio);

		snapc = ceph_folio_snap_context(folio);
		if (!snapc || snapc == ci->i_head_snapc)
			break;

		/*
		 * this folio is already dirty in another (older) snap
		 * context!  is it writeable now?
		 */
		oldest = get_oldest_context(inode, NULL, NULL);
		if (snapc->seq > oldest->seq) {
			/* not writeable -- return it for the caller to deal with */
			ceph_put_snap_context(oldest);
			doutc(cl, " %llx.%llx folio %p snapc %p not current or oldest\n",
			      ceph_vinop(inode), folio, snapc);
			return ceph_get_snap_context(snapc);
		}
		ceph_put_snap_context(oldest);

		/* yay, writeable, do it now (without dropping folio lock) */
		doutc(cl, " %llx.%llx folio %p snapc %p not current, but oldest\n",
		      ceph_vinop(inode), folio, snapc);
		if (folio_clear_dirty_for_io(folio)) {
			struct ceph_snap_context *was = ceph_get_snap_context(snapc);
			int r = write_folio_nounlock(folio, NULL);
			bool now;

			if (r < 0) {
				ceph_put_snap_context(was);
				return ERR_PTR(r);
			}
			/*
			 * Dropped from the page cache, being stale (see
			 * ceph_drop_kept_folio()): the caller has to
			 * read the folio again before it is written to.
			 */
			if (folio->mapping != inode->i_mapping) {
				ceph_put_snap_context(was);
				return ERR_PTR(-EAGAIN);
			}
			/*
			 * A pinned kept folio is dirty again once out: in the
			 * snap context a folio dirtied now gets, see
			 * ceph_kept_move_snapc(), and it is writeable.  If it
			 * is still dirty in @snapc otherwise, do not try again
			 * with the folio locked, which an unpin may need: the
			 * caller waits for it unlocked.
			 */
			if (folio_test_dirty(folio) &&
			    ceph_folio_snap_context(folio) == was) {
				spin_lock(&ci->i_ceph_lock);
				now = __ceph_dirtying_snapc(ci) == was;
				spin_unlock(&ci->i_ceph_lock);
				if (!now)
					return was;
				ceph_put_snap_context(was);
				break;
			}
			ceph_put_snap_context(was);
		}
	}
	return NULL;
}

/*
 * Wait until the locked *@foliop may be dirtied in the current snap
 * context.  If that means dropping it, *@foliop is cleared and 0 (or an
 * error) returned: the caller grabs the folio again and rechecks it.
 */
static int __ceph_check_write_begin(struct file *file, struct folio **foliop)
{
	struct inode *inode = file_inode(file);
	struct ceph_inode_info *ci = ceph_inode(inode);
	struct ceph_snap_context *snapc;

	snapc = ceph_find_incompatible(*foliop);
	if (snapc) {
		int r;

		folio_unlock(*foliop);
		folio_put(*foliop);
		*foliop = NULL;
		if (snapc == ERR_PTR(-EAGAIN))
			return 0;	/* grab it again */
		if (IS_ERR(snapc))
			return PTR_ERR(snapc);

		ceph_queue_writeback(inode);
		r = wait_event_killable(ci->i_cap_wq,
					context_is_writeable_or_written(inode, snapc));
		ceph_put_snap_context(snapc);
		/*
		 * *foliop is cleared, so a return of 0 makes
		 * netfs_write_begin() grab the folio again and call us again
		 * to recheck it. Any error (fatal signal) fails the write.
		 */
		return r;
	}
	return 0;
}

/*
 * Unlock a dirty folio that is not uptodate, and write it back: only its
 * dirty range is valid (see ceph_write_begin_noread()), so it has to go
 * out before the folio is read.
 */
static int ceph_writeback_partial_folio(struct folio *folio)
{
	struct address_space *mapping = folio->mapping;
	loff_t start = folio_pos(folio);
	loff_t end = start + folio_size(folio) - 1;

	folio_unlock(folio);
	return ceph_write_and_wait_range(mapping->host, start, end);
}

static int ceph_netfs_check_write_begin(struct file *file, uoff_t pos, unsigned int len,
					struct folio **foliop, void **_fsdata)
{
	if (!folio_test_uptodate(*foliop) && folio_test_dirty(*foliop)) {
		struct folio *folio = *foliop;
		int r;

		/* netfs_write_begin() would read it over the dirty range */
		*foliop = NULL;
		r = ceph_writeback_partial_folio(folio);
		folio_put(folio);
		return r;
	}
	return __ceph_check_write_begin(file, foliop);
}

/*
 * A lazy I/O write into part of a folio that is not uptodate: grab the
 * folio without reading it from the OSDs first.  Its other bytes may be
 * another client's data here, so they would be stale anyway, and only
 * the dirty range of the folio goes out on writeback.  The folio stays
 * not uptodate, with only its dirty range valid, until it is written
 * back or ceph_read_folio() writes it back to read it whole.
 *
 * *@drp is the dirty range for ceph_write_end(), allocated here.
 * Returns 1 with *@foliop locked, 0 if the folio has to be read as
 * usual, or an error.
 */
static int ceph_write_begin_noread(struct file *file,
				   struct address_space *mapping, loff_t pos,
				   unsigned int len, struct folio **foliop,
				   struct ceph_dirty_range **drp)
{
	struct inode *inode = mapping->host;
	struct folio *folio;
	size_t offset;
	int r;

	if (IS_ENCRYPTED(inode) || ceph_is_cache_enabled(inode))
		return 0;
	if (!*drp) {
		*drp = kmalloc_obj(**drp, GFP_NOFS);
		if (!*drp)
			return 0;
	}
	for (;;) {
		folio = __filemap_get_folio(mapping, pos >> PAGE_SHIFT,
					    FGP_WRITEBEGIN,
					    mapping_gfp_mask(mapping));
		if (IS_ERR(folio))
			return PTR_ERR(folio);
		offset = offset_in_folio(folio, pos);
		if (folio_test_uptodate(folio) ||
		    (!offset && len >= folio_size(folio))) {
			folio_unlock(folio);
			folio_put(folio);
			return 0;
		}
		r = __ceph_check_write_begin(file, &folio);
		if (r < 0) {
			if (folio) {
				folio_unlock(folio);
				folio_put(folio);
			}
			return r;
		}
		if (folio)
			break;
	}
	*foliop = folio;
	return 1;
}

static bool ceph_file_is_lazy(const struct file *file)
{
	return ((struct ceph_file_info *)file->private_data)->fmode &
	       CEPH_FILE_MODE_LAZY;
}

/*
 * Would a write of [@pos, @pos + @len) into @folio leave clean bytes
 * between it and the folio's dirty range?  The range would then grow over
 * them, and writeback would send them too: with lazy I/O they may be stale
 * here, another client's data that this one never wrote.
 */
static bool ceph_folio_write_leaves_gap(const struct folio *folio,
					loff_t pos, size_t len)
{
	struct ceph_dirty_range *dr = __ceph_dirty_range(folio->private);
	size_t start = offset_in_folio(folio, pos);

	if (!folio_test_dirty(folio) || !dr || dr->whole)
		return false;
	return start + len < dr->start || start > dr->end;
}

/*
 * Would a write of [@pos, @pos + @len) into the kept @folio leave bytes
 * between it and what write() put there before?  Those are noted as one
 * range (ceph_kept_mark()), which would grow over them, and writeback
 * would send them as changed: they may be stale here, other clients'
 * data that this one never wrote.
 */
static bool ceph_kept_write_leaves_gap(const struct folio *folio,
				       loff_t pos, size_t len)
{
	struct ceph_dirty_range *dr = __ceph_dirty_range(folio->private);
	size_t start = offset_in_folio(folio, pos);

	if (!folio_test_dirty(folio) || !dr || !dr->base ||
	    dr->wstart >= dr->wend)
		return false;
	return start + len < dr->wstart || start > dr->wend;
}

/*
 * We are only allowed to write into/dirty the page if the page is
 * clean, or already dirty within the same snap context.
 */
static int ceph_write_begin(const struct kiocb *iocb,
			    struct address_space *mapping,
			    loff_t pos, unsigned len,
			    struct folio **foliop, void **fsdata)
{
	struct file *file = iocb->ki_filp;
	struct inode *inode = file_inode(file);
	struct ceph_inode_info *ci = ceph_inode(inode);
	struct ceph_dirty_range *dr = NULL;
	bool lazy = ceph_file_is_lazy(file), noread = false;
	int r;

	*fsdata = NULL;
	for (;;) {
		struct folio *folio;
		loff_t fpos, fend;

		r = 0;
		if (lazy)
			r = ceph_write_begin_noread(file, mapping, pos, len,
						    foliop, &dr);
		if (!r)
			r = netfs_write_begin(&ci->netfs, file,
					      inode->i_mapping, pos, len,
					      foliop, NULL);
		if (r < 0) {
			kfree(dr);
			return r;
		}
		noread = r > 0;
		folio = *foliop;
		if ((!lazy || !ceph_folio_write_leaves_gap(folio, pos, len)) &&
		    !ceph_kept_write_leaves_gap(folio, pos, len))
			break;

		/*
		 * A lazy I/O write apart from the folio's dirty range, or a
		 * write apart from what write() put in a kept folio: write
		 * the folio back first, so that its range never spans bytes
		 * this client did not write.
		 */
		fpos = folio_pos(folio);
		fend = fpos + folio_size(folio) - 1;
		folio_unlock(folio);
		folio_put(folio);
		*foliop = NULL;
		r = ceph_write_and_wait_range(inode, fpos, fend);
		if (r < 0) {
			kfree(dr);
			return r;
		}
	}

	if (noread) {
		/* not read: ceph_write_end() starts or widens the range */
		*fsdata = dr;
	} else {
		kfree(dr);
		folio_wait_private_2(*foliop); /* [DEPRECATED] */
	}
	WARN_ON_ONCE(!folio_test_locked(*foliop));
	return 0;
}

/*
 * we don't do anything in here that simple_write_end doesn't do
 * except adjust dirty page accounting
 */
static int ceph_write_end(const struct kiocb *iocb,
			  struct address_space *mapping, loff_t pos,
			  unsigned len, unsigned copied,
			  struct folio *folio, void *fsdata)
{
	struct file *file = iocb->ki_filp;
	struct inode *inode = file_inode(file);
	struct ceph_client *cl = ceph_inode_to_client(inode);
	struct ceph_dirty_range *dr = fsdata;
	bool check_cap = false, was_dirty, lazy = ceph_file_is_lazy(file);
	bool noread = dr;

	doutc(cl, "%llx.%llx file %p folio %p %d~%d (%d)\n", ceph_vinop(inode),
	      file, folio, (int)pos, (int)copied, (int)len);

	/*
	 * A folio that ceph_write_begin_noread() did not read has only its
	 * dirty range valid, and keeps it so: the bytes copied are valid
	 * too, even on a short copy, and are accepted like on an uptodate
	 * folio.  Refusing them would leave them in the dirty range anyway,
	 * replacing bytes of an earlier write, and a writeback before the
	 * retry would send them although the write reported none of them.
	 */
	if (!noread && !folio_test_uptodate(folio)) {
		/* just return that nothing was copied on a short copy */
		if (copied < len) {
			copied = 0;
			goto out;
		}
		folio_mark_uptodate(folio);
	}

	/*
	 * Nothing copied (the user buffer faulted; the write is retried):
	 * dirtying the folio now would give it no dirty range, and it
	 * would go out as a whole.
	 */
	if (!copied)
		goto out;

	/*
	 * A short copy of a lazy I/O write that ceph_write_begin() found
	 * next to the dirty range may still stop short of it: say nothing
	 * was copied, and the write is retried (and checked) again.
	 */
	if ((lazy && ceph_folio_write_leaves_gap(folio, pos, copied)) ||
	    ceph_kept_write_leaves_gap(folio, pos, copied)) {
		copied = 0;
		goto out;
	}

	/* did file size increase? */
	if (pos+copied > i_size_read(inode))
		check_cap = ceph_inode_set_size(inode, pos+copied);

	/*
	 * A dirty folio only gets its dirty range widened, and only a lazy
	 * I/O write starts one: a clean folio dirtied without lazy I/O
	 * goes out whole, with nothing to note.
	 */
	was_dirty = folio_test_dirty(folio);
	if (!was_dirty) {
		/*
		 * A writable pin (GUP) on the folio may be older than its
		 * last writeback, and may write any byte of it.  Its unpin
		 * dirties the folio only if it finds it clean, so look for
		 * the pin before dirtying it: an unpin that has found it
		 * clean waits for the folio lock with the pin still counted,
		 * and one that finished before found it clean and dirtied it
		 * as a whole.  A pin taken from now on write-faults first, in
		 * ceph_page_mkwrite(), which makes the range whole.
		 *
		 * A folio that was not read in cannot be pinned: it is not
		 * uptodate, so it was never mapped, and a fault reads it
		 * first, under the folio lock held here.  It must get its
		 * range whatever folio_maybe_dma_pinned() says (it guesses
		 * from the refcount of a small folio), or its bytes that
		 * were never read would go out.
		 */
		if (lazy && !noread && folio_maybe_dma_pinned(folio))
			lazy = false;
		folio_mark_dirty(folio);
	}
	if (was_dirty || lazy)
		ceph_folio_note_write(inode, folio, was_dirty, pos, copied,
				      lazy, &dr);
	WARN_ON_ONCE(!folio_test_uptodate(folio) &&
		     !__ceph_dirty_range(folio->private));

out:
	kfree(dr);
	folio_unlock(folio);
	folio_put(folio);

	if (check_cap)
		ceph_check_caps(ceph_inode(inode), CHECK_CAPS_AUTHONLY);

	return copied;
}

/*
 * A dirty folio that is not uptodate has only its dirty range valid (see
 * ceph_write_begin_noread()): write it back before reading it whole.
 */
static int ceph_read_folio(struct file *file, struct folio *folio)
{
	int r;

	if (unlikely(folio_test_dirty(folio))) {
		/* the caller looks the folio up again */
		r = ceph_writeback_partial_folio(folio);
		return r < 0 ? r : AOP_TRUNCATED_PAGE;
	}
	return netfs_read_folio(file, folio);
}

const struct address_space_operations ceph_aops = {
	.read_folio = ceph_read_folio,
	.readahead = netfs_readahead,
	.writepages = ceph_writepages_start,
	.write_begin = ceph_write_begin,
	.write_end = ceph_write_end,
	.dirty_folio = ceph_dirty_folio,
	.invalidate_folio = ceph_invalidate_folio,
	.release_folio = netfs_release_folio,
	.direct_IO = noop_direct_IO,
	.migrate_folio = filemap_migrate_folio,
};

static void ceph_block_sigs(sigset_t *oldset)
{
	sigset_t mask;
	siginitsetinv(&mask, sigmask(SIGKILL));
	sigprocmask(SIG_BLOCK, &mask, oldset);
}

static void ceph_restore_sigs(sigset_t *oldset)
{
	sigprocmask(SIG_SETMASK, oldset, NULL);
}

/*
 * True if the page cache is only being kept alive by LAZYIO: CACHE is no
 * longer present in the implemented cap set, while LAZYIO still is, so
 * handle_cap_grant() left the pages in place for the lazy openers.
 *
 * Such pages are only valid under the lazy semantics, and a non-lazy reader
 * must not be served from them.  try_get_cap_refs() already refuses to
 * satisfy a non-lazy CACHE want with LAZYIO for read_iter()/write_iter();
 * faults need the same gate.
 *
 * Unlike __prep_cap(), which has to reason about a single cap, the question
 * here is whether the cached data can have gone stale, so the aggregate of
 * all caps is the right granularity: as long as any one of them still has
 * CACHE implemented, its revocation has not been ACKed and the MDS cannot
 * have handed CACHE to another client.  Note that __ceph_caps_issued()
 * reports i_snap_caps in "have" only and not in "implemented", hence the
 * OR; snap caps never include LAZYIO, so folding them in can only make this
 * more conservative.
 */
static bool ceph_pages_retained_for_lazyio(struct inode *inode)
{
	struct ceph_inode_info *ci = ceph_inode(inode);
	int have, implemented;

	if (!inode->i_data.nrpages)
		return false;

	spin_lock(&ci->i_ceph_lock);
	have = __ceph_caps_issued(ci, &implemented);
	implemented |= have;
	spin_unlock(&ci->i_ceph_lock);

	return !(implemented & CEPH_CAP_FILE_CACHE) &&
	       (implemented & CEPH_CAP_FILE_LAZYIO);
}

/*
 * vm ops
 */
static vm_fault_t ceph_filemap_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct inode *inode = file_inode(vma->vm_file);
	struct ceph_inode_info *ci = ceph_inode(inode);
	struct ceph_client *cl = ceph_inode_to_client(inode);
	struct ceph_file_info *fi = vma->vm_file->private_data;
	loff_t off = (loff_t)vmf->pgoff << PAGE_SHIFT;
	int want, got, err;
	sigset_t oldset;
	vm_fault_t ret = VM_FAULT_SIGBUS;

	if (ceph_inode_is_shutdown(inode))
		return ret;

	ceph_block_sigs(&oldset);

	doutc(cl, "%llx.%llx %llu trying to get caps\n",
	      ceph_vinop(inode), off);
	if (fi->fmode & CEPH_FILE_MODE_LAZY)
		want = CEPH_CAP_FILE_CACHE | CEPH_CAP_FILE_LAZYIO;
	else
		want = CEPH_CAP_FILE_CACHE;

	got = 0;
	err = ceph_get_caps(vma->vm_file, CEPH_CAP_FILE_RD, want, -1, &got);
	if (err < 0)
		goto out_restore;

	doutc(cl, "%llx.%llx %llu got cap refs on %s\n", ceph_vinop(inode),
	      off, ceph_cap_string(got));

	/*
	 * Don't fault a non-lazy mapping in from page cache that only LAZYIO
	 * covers.  The "every opener is lazy" gate in handle_cap_grant() can't
	 * catch this on its own: an open that happens after the cache was
	 * retained sends no cap message, so nothing re-evaluates the decision.
	 * Drop the range here instead and let the fault below re-read it.
	 */
	if (!(fi->fmode & CEPH_FILE_MODE_LAZY) &&
	    !(got & CEPH_CAP_FILE_CACHE) &&
	    ceph_pages_retained_for_lazyio(inode)) {
		struct address_space *mapping = inode->i_mapping;

		doutc(cl, "%llx.%llx %llu dropping LAZYIO page cache\n",
		      ceph_vinop(inode), off);
		err = invalidate_inode_pages2_range(mapping, vmf->pgoff,
						    vmf->pgoff);
		if (err == -EBUSY) {
			/*
			 * The folio is dirty and ceph has no launder_folio(),
			 * so invalidate_inode_pages2_range() cannot drop it.
			 * Write it back and retry -- handing a folio that only
			 * LAZYIO covers to a non-lazy vma is not an option.
			 */
			err = ceph_write_and_wait_range(inode, off,
							off + PAGE_SIZE - 1);
			if (!err)
				err = invalidate_inode_pages2_range(mapping,
						vmf->pgoff, vmf->pgoff);
		}
		if (err) {
			doutc(cl, "%llx.%llx %llu failed to drop LAZYIO page cache: %d\n",
			      ceph_vinop(inode), off, err);
			ceph_put_cap_refs(ci, got);
			goto out_restore;
		}
	}

	if ((got & (CEPH_CAP_FILE_CACHE | CEPH_CAP_FILE_LAZYIO)) ||
	    !ceph_has_inline_data(ci)) {
		CEPH_DEFINE_RW_CONTEXT(rw_ctx, got);
		ceph_add_rw_context(fi, &rw_ctx);
		ret = filemap_fault(vmf);
		ceph_del_rw_context(fi, &rw_ctx);
		doutc(cl, "%llx.%llx %llu drop cap refs %s ret %x\n",
		      ceph_vinop(inode), off, ceph_cap_string(got), ret);
	} else
		err = -EAGAIN;

	ceph_put_cap_refs(ci, got);

	if (err != -EAGAIN)
		goto out_restore;

	/* read inline data */
	if (off >= PAGE_SIZE) {
		/* does not support inline data > PAGE_SIZE */
		ret = VM_FAULT_SIGBUS;
	} else {
		struct address_space *mapping = inode->i_mapping;
		struct folio *folio;

		filemap_invalidate_lock_shared(mapping);
		folio = __filemap_get_folio(mapping, 0,
				FGP_LOCK | FGP_ACCESSED | FGP_CREAT,
				mapping_gfp_constraint(mapping, ~__GFP_FS));
		if (IS_ERR(folio)) {
			ret = VM_FAULT_OOM;
			goto out_inline;
		}
		err = __ceph_do_getattr(inode, folio,
					 CEPH_STAT_CAP_INLINE_DATA, true);
		if (err < 0 || off >= i_size_read(inode)) {
			folio_unlock(folio);
			folio_put(folio);
			ret = vmf_error(err);
			goto out_inline;
		}
		if (err < folio_size(folio))
			folio_zero_segment(folio, err, folio_size(folio));
		else
			flush_dcache_folio(folio);
		folio_mark_uptodate(folio);
		vmf->page = folio_page(folio, 0);
		ret = VM_FAULT_MAJOR | VM_FAULT_LOCKED;
out_inline:
		filemap_invalidate_unlock_shared(mapping);
		doutc(cl, "%llx.%llx %llu read inline data ret %x\n",
		      ceph_vinop(inode), off, ret);
	}
out_restore:
	ceph_restore_sigs(&oldset);
	if (err < 0)
		ret = vmf_error(err);

	return ret;
}

/*
 * Return true if the MDS has issued us a cap that covers buffered
 * dirtying: either BUFFER, or LAZYIO (as long as LAZYIO itself is not
 * being revoked).  This mirrors the conditions under which
 * try_get_cap_refs() will hand out a BUFFER or LAZYIO ref.
 */
static bool ceph_have_dirtyable_caps(struct inode *inode)
{
	struct ceph_inode_info *ci = ceph_inode(inode);
	int have, implemented;
	bool ret = false;

	spin_lock(&ci->i_ceph_lock);
	have = __ceph_caps_issued(ci, &implemented);
	if (have & CEPH_CAP_FILE_BUFFER) {
		ret = true;
	} else if ((have & CEPH_CAP_FILE_LAZYIO) &&
		   !((implemented & ~have) & CEPH_CAP_FILE_LAZYIO)) {
		ret = true;
	}
	spin_unlock(&ci->i_ceph_lock);
	return ret;
}

static vm_fault_t ceph_page_mkwrite(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct inode *inode = file_inode(vma->vm_file);
	struct ceph_client *cl = ceph_inode_to_client(inode);
	struct ceph_inode_info *ci = ceph_inode(inode);
	struct ceph_file_info *fi = vma->vm_file->private_data;
	struct ceph_cap_flush *prealloc_cf;
	struct folio *folio = page_folio(vmf->page);
	loff_t off = folio_pos(folio);
	loff_t size = i_size_read(inode);
	size_t len;
	int want, got, err;
	bool keep_base;
	sigset_t oldset;
	vm_fault_t ret = VM_FAULT_SIGBUS;

	if (ceph_inode_is_shutdown(inode))
		return ret;

	prealloc_cf = ceph_alloc_cap_flush();
	if (!prealloc_cf)
		return VM_FAULT_OOM;

	sb_start_pagefault(inode->i_sb);
	ceph_block_sigs(&oldset);

	if (off + folio_size(folio) <= size)
		len = folio_size(folio);
	else
		len = offset_in_folio(folio, size);

	doutc(cl, "%llx.%llx %llu~%zd getting caps i_size %llu\n",
	      ceph_vinop(inode), off, len, size);
	if (fi->fmode & CEPH_FILE_MODE_LAZY)
		want = CEPH_CAP_FILE_BUFFER | CEPH_CAP_FILE_LAZYIO;
	else
		want = CEPH_CAP_FILE_BUFFER;

retry_caps:
	got = 0;
	err = ceph_get_caps(vma->vm_file, CEPH_CAP_FILE_WR, want, off + len, &got);
	if (err < 0)
		goto out_free;

	doutc(cl, "%llx.%llx %llu~%zd got cap refs on %s\n", ceph_vinop(inode),
	      off, len, ceph_cap_string(got));

	/*
	 * ceph_write_iter() makes the same check and falls back to
	 * synchronous writes, but a page fault has no such fallback:
	 * dirtying the folio without BUFFER or LAZYIO would leave dirty
	 * data uncovered by any issued cap (e.g. while LAZYIO is being
	 * revoked, or after it has been released).  Wait for the MDS to
	 * (re)grant a covering cap, matching how the exclude gate in
	 * try_get_cap_refs() blocks buffered writes while BUFFER is
	 * revoking.
	 */
	if ((fi->fmode & CEPH_FILE_MODE_LAZY) &&
	    (got & (CEPH_CAP_FILE_BUFFER | CEPH_CAP_FILE_LAZYIO)) == 0) {
		ceph_put_cap_refs(ci, got);
		got = 0;
		doutc(cl, "%llx.%llx %llu~%zd waiting for BUFFER or LAZYIO\n",
		      ceph_vinop(inode), off, len);
		/*
		 * Bail out if the inode is being shut down: the caps are gone
		 * for good, so ceph_have_dirtyable_caps() would never become
		 * true again.  Note that we cannot rely on ceph_get_caps()
		 * failing with -ESTALE on the retry either -- if WR is still
		 * held it would succeed without BUFFER or LAZYIO and send us
		 * straight back here.
		 */
		err = wait_event_killable(ci->i_cap_wq,
					  ceph_have_dirtyable_caps(inode) ||
					  ceph_inode_is_shutdown(inode));
		if (err)
			goto out_free;
		if (ceph_inode_is_shutdown(inode)) {
			err = -ESTALE;
			goto out_free;
		}
		goto retry_caps;
	}

	/*
	 * Neither Fb nor lazy I/O: other clients may write to the file
	 * meanwhile, see ceph_folio_keep_base().  (Not for encrypted
	 * files, which go out in whole crypto blocks, nor with fscache,
	 * which caches what is written back.)
	 */
	keep_base = !(got & (CEPH_CAP_FILE_BUFFER | CEPH_CAP_FILE_LAZYIO)) &&
		    !IS_ENCRYPTED(inode) && !ceph_is_cache_enabled(inode);

	/* Update time before taking folio lock */
	file_update_time(vma->vm_file);
	inode_inc_iversion_raw(inode);

	do {
		struct ceph_snap_context *snapc;

		folio_lock(folio);

		if (folio_mkwrite_check_truncate(folio, inode) < 0) {
			folio_unlock(folio);
			ret = VM_FAULT_NOPAGE;
			break;
		}

		snapc = ceph_find_incompatible(folio);
		if (!snapc) {
			bool was_dirty = folio_test_dirty(folio);

			/* success.  we'll keep the folio locked. */
			folio_mark_dirty(folio);
			ceph_folio_dirty_whole(folio);
			/*
			 * Not of a folio pinned already (GUP): what was
			 * stored through the pin since it was cleaned is
			 * in it, and would be taken for unchanged.
			 */
			if (!was_dirty && keep_base &&
			    !folio_maybe_dma_pinned(folio))
				ceph_folio_keep_base(folio);
			ret = VM_FAULT_LOCKED;
			break;
		}

		folio_unlock(folio);

		if (snapc == ERR_PTR(-EAGAIN)) {
			/* dropped: fault the current data in again */
			ret = VM_FAULT_NOPAGE;
			break;
		}
		if (IS_ERR(snapc)) {
			/* -ENOMEM from ceph_write_kept(): not a SIGBUS */
			ret = vmf_error(PTR_ERR(snapc));
			break;
		}

		ceph_queue_writeback(inode);
		err = wait_event_killable(ci->i_cap_wq,
				context_is_writeable_or_written(inode, snapc));
		ceph_put_snap_context(snapc);
	} while (err == 0);

	if (ret == VM_FAULT_LOCKED) {
		int dirty;
		spin_lock(&ci->i_ceph_lock);
		dirty = __ceph_mark_dirty_caps(ci, CEPH_CAP_FILE_WR,
					       &prealloc_cf);
		spin_unlock(&ci->i_ceph_lock);
		if (dirty)
			__mark_inode_dirty(inode, dirty);
	}

	doutc(cl, "%llx.%llx %llu~%zd dropping cap refs on %s ret %x\n",
	      ceph_vinop(inode), off, len, ceph_cap_string(got), ret);
	ceph_put_cap_refs_async(ci, got);
out_free:
	ceph_restore_sigs(&oldset);
	sb_end_pagefault(inode->i_sb);
	ceph_free_cap_flush(prealloc_cf);
	if (err < 0)
		ret = vmf_error(err);
	return ret;
}

#ifdef CONFIG_CEPH_FS_INLINE_DATA
void ceph_fill_inline_data(struct inode *inode, struct folio *locked_folio,
			   char	*data, size_t len)
{
	struct ceph_client *cl = ceph_inode_to_client(inode);
	struct address_space *mapping = inode->i_mapping;
	struct folio *folio;

	if (locked_folio) {
		folio = locked_folio;
	} else {
		if (i_size_read(inode) == 0)
			return;
		folio = __filemap_get_folio(mapping, 0,
				FGP_LOCK | FGP_ACCESSED | FGP_CREAT,
				mapping_gfp_constraint(mapping, ~__GFP_FS));
		if (IS_ERR(folio))
			return;
		if (folio_test_uptodate(folio)) {
			folio_unlock(folio);
			folio_put(folio);
			return;
		}
	}

	doutc(cl, "%p %llx.%llx len %zu locked_folio %p\n", inode,
	      ceph_vinop(inode), len, locked_folio);

	if (len > folio_size(folio)) {
		pr_warn_ratelimited_client(cl, "oversized inline data %zu\n",
					   len);
		len = folio_size(folio);
	}

	if (len > 0)
		memcpy_to_folio(folio, 0, data, len);

	if (folio != locked_folio) {
		if (len < folio_size(folio))
			folio_zero_segment(folio, len, folio_size(folio));

		if (len > 0)
			folio_mark_uptodate(folio);

		folio_unlock(folio);
		folio_put(folio);
	}
}

int ceph_uninline_data(struct file *file)
{
	struct inode *inode = file_inode(file);
	struct ceph_inode_info *ci = ceph_inode(inode);
	struct ceph_fs_client *fsc = ceph_inode_to_fs_client(inode);
	struct ceph_client *cl = fsc->client;
	struct ceph_osd_request *req = NULL;
	struct ceph_cap_flush *prealloc_cf = NULL;
	struct folio *folio = NULL;
	struct ceph_snap_context *snapc = NULL;
	u64 inline_version = CEPH_INLINE_NONE;
	struct page *pages[1];
	u32 alloc_hint_flags;
	int err = 0;
	u64 len;

	spin_lock(&ci->i_ceph_lock);
	inline_version = ceph_inline_version(ci);
	spin_unlock(&ci->i_ceph_lock);

	doutc(cl, "%llx.%llx inline_version %llu\n", ceph_vinop(inode),
	      inline_version);

	if (ceph_inode_is_shutdown(inode)) {
		err = -EIO;
		goto out;
	}

	if (inline_version == CEPH_INLINE_NONE)
		return 0;

	prealloc_cf = ceph_alloc_cap_flush();
	if (!prealloc_cf)
		return -ENOMEM;

	if (inline_version == 1) /* initial version, no data */
		goto out_uninline;

	down_read(&fsc->mdsc->snap_rwsem);
	spin_lock(&ci->i_ceph_lock);
	if (__ceph_have_pending_cap_snap(ci)) {
		struct ceph_cap_snap *capsnap =
				list_last_entry(&ci->i_cap_snaps,
						struct ceph_cap_snap,
						ci_item);
		snapc = ceph_get_snap_context(capsnap->context);
	} else {
		if (!ci->i_head_snapc) {
			ci->i_head_snapc = ceph_get_snap_context(
				ci->i_snap_realm->cached_context);
		}
		snapc = ceph_get_snap_context(ci->i_head_snapc);
	}
	spin_unlock(&ci->i_ceph_lock);
	up_read(&fsc->mdsc->snap_rwsem);

	folio = read_mapping_folio(inode->i_mapping, 0, file);
	if (IS_ERR(folio)) {
		err = PTR_ERR(folio);
		goto out;
	}

	folio_lock(folio);

	len = i_size_read(inode);
	if (len > folio_size(folio))
		len = folio_size(folio);

	req = ceph_osdc_new_request(&fsc->client->osdc, &ci->i_layout,
				    ceph_vino(inode), 0, &len, 0, 1,
				    CEPH_OSD_OP_CREATE, CEPH_OSD_FLAG_WRITE,
				    snapc, 0, 0, false);
	if (IS_ERR(req)) {
		err = PTR_ERR(req);
		goto out_unlock;
	}

	req->r_mtime = inode_get_mtime(inode);
	ceph_osdc_start_request(&fsc->client->osdc, req);
	err = ceph_osdc_wait_request(&fsc->client->osdc, req);
	ceph_osdc_put_request(req);
	if (err < 0)
		goto out_unlock;

	alloc_hint_flags = READ_ONCE(fsc->mount_options->alloc_hint_flags);
	req = ceph_osdc_new_request(&fsc->client->osdc, &ci->i_layout,
				    ceph_vino(inode), 0, &len, 1,
				    alloc_hint_flags ? 4 : 3,
				    CEPH_OSD_OP_WRITE, CEPH_OSD_FLAG_WRITE,
				    snapc, ci->i_truncate_seq,
				    ci->i_truncate_size, false);
	if (IS_ERR(req)) {
		err = PTR_ERR(req);
		goto out_unlock;
	}

	pages[0] = folio_page(folio, 0);
	osd_req_op_extent_osd_data_pages(req, 1, pages, len, 0, false, false);

	{
		__le64 xattr_buf = cpu_to_le64(inline_version);
		err = osd_req_op_xattr_init(req, 0, CEPH_OSD_OP_CMPXATTR,
					    "inline_version", &xattr_buf,
					    sizeof(xattr_buf),
					    CEPH_OSD_CMPXATTR_OP_GT,
					    CEPH_OSD_CMPXATTR_MODE_U64);
		if (err)
			goto out_put_req;
	}

	{
		char xattr_buf[32];
		int xattr_len = snprintf(xattr_buf, sizeof(xattr_buf),
					 "%llu", inline_version);
		err = osd_req_op_xattr_init(req, 2, CEPH_OSD_OP_SETXATTR,
					    "inline_version",
					    xattr_buf, xattr_len, 0, 0);
		if (err)
			goto out_put_req;
	}

	if (alloc_hint_flags)
		osd_req_op_alloc_hint_init(req, 3, 0, 0, alloc_hint_flags);

	req->r_mtime = inode_get_mtime(inode);
	ceph_osdc_start_request(&fsc->client->osdc, req);
	err = ceph_osdc_wait_request(&fsc->client->osdc, req);

	ceph_update_write_metrics(&fsc->mdsc->metric, req->r_start_latency,
				  req->r_end_latency, len, err);

out_uninline:
	if (!err) {
		int dirty;

		/* Set to CAP_INLINE_NONE and dirty the caps */
		down_read(&fsc->mdsc->snap_rwsem);
		spin_lock(&ci->i_ceph_lock);
		ceph_set_inline_version(ci, CEPH_INLINE_NONE);
		dirty = __ceph_mark_dirty_caps(ci, CEPH_CAP_FILE_WR, &prealloc_cf);
		spin_unlock(&ci->i_ceph_lock);
		up_read(&fsc->mdsc->snap_rwsem);
		if (dirty)
			__mark_inode_dirty(inode, dirty);
	}
out_put_req:
	ceph_osdc_put_request(req);
	if (err == -ECANCELED)
		err = 0;
out_unlock:
	if (folio) {
		folio_unlock(folio);
		folio_put(folio);
	}
out:
	ceph_put_snap_context(snapc);
	ceph_free_cap_flush(prealloc_cf);
	doutc(cl, "%llx.%llx inline_version %llu = %d\n",
	      ceph_vinop(inode), inline_version, err);
	return err;
}
#endif /* CONFIG_CEPH_FS_INLINE_DATA */

static const struct vm_operations_struct ceph_vmops = {
	.fault		= ceph_filemap_fault,
	.page_mkwrite	= ceph_page_mkwrite,
};

int ceph_mmap_prepare(struct vm_area_desc *desc)
{
	struct address_space *mapping = desc->file->f_mapping;

	if (!mapping->a_ops->read_folio)
		return -ENOEXEC;
	desc->vm_ops = &ceph_vmops;
	return 0;
}

enum {
	POOL_READ	= 1,
	POOL_WRITE	= 2,
};

static int __ceph_pool_perm_get(struct ceph_inode_info *ci,
				s64 pool, struct ceph_string *pool_ns)
{
	struct ceph_fs_client *fsc = ceph_inode_to_fs_client(&ci->netfs.inode);
	struct ceph_mds_client *mdsc = fsc->mdsc;
	struct ceph_client *cl = fsc->client;
	struct ceph_osd_request *rd_req = NULL, *wr_req = NULL;
	struct rb_node **p, *parent;
	struct ceph_pool_perm *perm;
	struct page **pages;
	size_t pool_ns_len;
	int err = 0, err2 = 0, have = 0;

	down_read(&mdsc->pool_perm_rwsem);
	p = &mdsc->pool_perm_tree.rb_node;
	while (*p) {
		perm = rb_entry(*p, struct ceph_pool_perm, node);
		if (pool < perm->pool)
			p = &(*p)->rb_left;
		else if (pool > perm->pool)
			p = &(*p)->rb_right;
		else {
			int ret = ceph_compare_string(pool_ns,
						perm->pool_ns,
						perm->pool_ns_len);
			if (ret < 0)
				p = &(*p)->rb_left;
			else if (ret > 0)
				p = &(*p)->rb_right;
			else {
				have = perm->perm;
				break;
			}
		}
	}
	up_read(&mdsc->pool_perm_rwsem);
	if (*p)
		goto out;

	if (pool_ns)
		doutc(cl, "pool %lld ns %.*s no perm cached\n", pool,
		      (int)pool_ns->len, pool_ns->str);
	else
		doutc(cl, "pool %lld no perm cached\n", pool);

	down_write(&mdsc->pool_perm_rwsem);
	p = &mdsc->pool_perm_tree.rb_node;
	parent = NULL;
	while (*p) {
		parent = *p;
		perm = rb_entry(parent, struct ceph_pool_perm, node);
		if (pool < perm->pool)
			p = &(*p)->rb_left;
		else if (pool > perm->pool)
			p = &(*p)->rb_right;
		else {
			int ret = ceph_compare_string(pool_ns,
						perm->pool_ns,
						perm->pool_ns_len);
			if (ret < 0)
				p = &(*p)->rb_left;
			else if (ret > 0)
				p = &(*p)->rb_right;
			else {
				have = perm->perm;
				break;
			}
		}
	}
	if (*p) {
		up_write(&mdsc->pool_perm_rwsem);
		goto out;
	}

	rd_req = ceph_osdc_alloc_request(&fsc->client->osdc, NULL,
					 1, false, GFP_KERNEL);
	if (!rd_req) {
		err = -ENOMEM;
		goto out_unlock;
	}

	rd_req->r_flags = CEPH_OSD_FLAG_READ;
	osd_req_op_init(rd_req, 0, CEPH_OSD_OP_STAT, 0);
	rd_req->r_base_oloc.pool = pool;
	if (pool_ns)
		rd_req->r_base_oloc.pool_ns = ceph_get_string(pool_ns);
	ceph_oid_printf(&rd_req->r_base_oid, "%llx.00000000", ceph_ino(&ci->netfs.inode));

	err = ceph_osdc_alloc_messages(rd_req, GFP_KERNEL);
	if (err)
		goto out_unlock;

	wr_req = ceph_osdc_alloc_request(&fsc->client->osdc, NULL,
					 1, false, GFP_KERNEL);
	if (!wr_req) {
		err = -ENOMEM;
		goto out_unlock;
	}

	wr_req->r_flags = CEPH_OSD_FLAG_WRITE;
	osd_req_op_init(wr_req, 0, CEPH_OSD_OP_CREATE, CEPH_OSD_OP_FLAG_EXCL);
	ceph_oloc_copy(&wr_req->r_base_oloc, &rd_req->r_base_oloc);
	ceph_oid_copy(&wr_req->r_base_oid, &rd_req->r_base_oid);

	err = ceph_osdc_alloc_messages(wr_req, GFP_KERNEL);
	if (err)
		goto out_unlock;

	/* one page should be large enough for STAT data */
	pages = ceph_alloc_page_vector(1, GFP_NOFS);
	if (IS_ERR(pages)) {
		err = PTR_ERR(pages);
		goto out_unlock;
	}

	osd_req_op_raw_data_in_pages(rd_req, 0, pages, PAGE_SIZE,
				     0, false, true);
	ceph_osdc_start_request(&fsc->client->osdc, rd_req);

	wr_req->r_mtime = inode_get_mtime(&ci->netfs.inode);
	ceph_osdc_start_request(&fsc->client->osdc, wr_req);

	err = ceph_osdc_wait_request(&fsc->client->osdc, rd_req);
	err2 = ceph_osdc_wait_request(&fsc->client->osdc, wr_req);

	if (err >= 0 || err == -ENOENT)
		have |= POOL_READ;
	else if (err != -EPERM) {
		if (err == -EBLOCKLISTED)
			fsc->blocklisted = true;
		goto out_unlock;
	}

	if (err2 == 0 || err2 == -EEXIST)
		have |= POOL_WRITE;
	else if (err2 != -EPERM) {
		if (err2 == -EBLOCKLISTED)
			fsc->blocklisted = true;
		err = err2;
		goto out_unlock;
	}

	pool_ns_len = pool_ns ? pool_ns->len : 0;
	perm = kmalloc_flex(*perm, pool_ns, pool_ns_len + 1);
	if (!perm) {
		err = -ENOMEM;
		goto out_unlock;
	}

	perm->pool = pool;
	perm->perm = have;
	perm->pool_ns_len = pool_ns_len;
	if (pool_ns_len > 0)
		memcpy(perm->pool_ns, pool_ns->str, pool_ns_len);
	perm->pool_ns[pool_ns_len] = 0;

	rb_link_node(&perm->node, parent, p);
	rb_insert_color(&perm->node, &mdsc->pool_perm_tree);
	err = 0;
out_unlock:
	up_write(&mdsc->pool_perm_rwsem);

	ceph_osdc_put_request(rd_req);
	ceph_osdc_put_request(wr_req);
out:
	if (!err)
		err = have;
	if (pool_ns)
		doutc(cl, "pool %lld ns %.*s result = %d\n", pool,
		      (int)pool_ns->len, pool_ns->str, err);
	else
		doutc(cl, "pool %lld result = %d\n", pool, err);
	return err;
}

int ceph_pool_perm_check(struct inode *inode, int need)
{
	struct ceph_client *cl = ceph_inode_to_client(inode);
	struct ceph_inode_info *ci = ceph_inode(inode);
	struct ceph_string *pool_ns;
	s64 pool;
	int ret;
	unsigned long flags;

	/* Only need to do this for regular files */
	if (!S_ISREG(inode->i_mode))
		return 0;

	if (ceph_in_snap(inode)) {
		/*
		 * Pool permission check needs to write to the first object.
		 * But for snapshot, head of the first object may have already
		 * been deleted. Skip check to avoid creating orphan object.
		 */
		return 0;
	}

	if (ceph_test_mount_opt(ceph_inode_to_fs_client(inode),
				NOPOOLPERM))
		return 0;

	spin_lock(&ci->i_ceph_lock);
	flags = ci->i_ceph_flags;
	pool = ci->i_layout.pool_id;
	spin_unlock(&ci->i_ceph_lock);
check:
	if (flags & CEPH_I_POOL_PERM) {
		if ((need & CEPH_CAP_FILE_RD) && !(flags & CEPH_I_POOL_RD)) {
			doutc(cl, "pool %lld no read perm\n", pool);
			return -EPERM;
		}
		if ((need & CEPH_CAP_FILE_WR) && !(flags & CEPH_I_POOL_WR)) {
			doutc(cl, "pool %lld no write perm\n", pool);
			return -EPERM;
		}
		return 0;
	}

	pool_ns = ceph_try_get_string(ci->i_layout.pool_ns);
	ret = __ceph_pool_perm_get(ci, pool, pool_ns);
	ceph_put_string(pool_ns);
	if (ret < 0)
		return ret;

	spin_lock(&ci->i_ceph_lock);
	if (pool == ci->i_layout.pool_id &&
	    pool_ns == rcu_dereference_raw(ci->i_layout.pool_ns)) {
		set_bit(CEPH_I_POOL_PERM_BIT, &ci->i_ceph_flags);
		if (ret & POOL_READ)
			set_bit(CEPH_I_POOL_RD_BIT, &ci->i_ceph_flags);
		if (ret & POOL_WRITE)
			set_bit(CEPH_I_POOL_WR_BIT, &ci->i_ceph_flags);
	} else {
		pool = ci->i_layout.pool_id;
	}
	/* Re-read flags under the lock so check: sees the updated bits. */
	flags = ci->i_ceph_flags;
	spin_unlock(&ci->i_ceph_lock);
	goto check;
}

void ceph_pool_perm_destroy(struct ceph_mds_client *mdsc)
{
	struct ceph_pool_perm *perm;
	struct rb_node *n;

	while (!RB_EMPTY_ROOT(&mdsc->pool_perm_tree)) {
		n = rb_first(&mdsc->pool_perm_tree);
		perm = rb_entry(n, struct ceph_pool_perm, node);
		rb_erase(n, &mdsc->pool_perm_tree);
		kfree(perm);
	}
}
