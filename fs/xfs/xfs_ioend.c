// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2016-2026 Christoph Hellwig.
 * All Rights Reserved.
 */
#include "xfs_platform.h"
#include "xfs_shared.h"
#include "xfs_format.h"
#include "xfs_log_format.h"
#include "xfs_trans_resv.h"
#include "xfs_mount.h"
#include "xfs_inode.h"
#include "xfs_bmap.h"
#include "xfs_iomap.h"
#include "xfs_trace.h"
#include "xfs_bmap_util.h"
#include "xfs_reflink.h"
#include "xfs_zone_alloc.h"
#include "xfs_ioend.h"
#include "xfs_error.h"
#include "xfs_errortag.h"
#include <linux/bio-integrity.h>

static void
xfs_dio_bounce_end_io(
	struct bio		*bio)
{
	struct iomap_ioend	*ioend = iomap_ioend_from_bio(bio);
	int			error = blk_status_to_errno(bio->bi_status);
	struct bio		*orig_bio = bio->bi_private;

	if ((ioend->io_flags & IOMAP_IOEND_INTEGRITY) && !bio->bi_status)
		error = iomap_ioend_integrity_verify(ioend);
	iomap_bounce_read_end_io(ioend, orig_bio, error);
}

static void
xfs_bounce_submit_ioend(
	struct iomap_ioend	*ioend)
{
	if (ioend->io_flags & IOMAP_IOEND_INTEGRITY)
		fs_bio_integrity_alloc(&ioend->io_bio);
	ioend->io_bio.bi_end_io = xfs_dio_bounce_end_io;
	bio_set_flag(&ioend->io_bio, BIO_COMPLETE_IN_TASK);
	submit_bio(&ioend->io_bio);
}

static void
xfs_end_bio_bounced(
	struct bio		*bio)
{
	struct iomap_ioend	*ioend = iomap_ioend_from_bio(bio);

	/*
	 * Just complete the original ioends as all verification is done by the
	 * end_io handlers for the clone bio(s).
	 */
	xfs_reflink_read_done(XFS_I(ioend->io_inode), ioend);
	iomap_finish_ioends(ioend, blk_status_to_errno(bio->bi_status));
}

static void
xfs_read_bounce_and_resubmit(
	struct iomap_ioend	*ioend)
{
	struct bio		*bio = &ioend->io_bio;
	struct xfs_inode	*ip = XFS_I(ioend->io_inode);
	unsigned int		nofs_flag = memalloc_nofs_save();

	trace_xfs_bounce_reread(ip, ioend->io_offset, ioend->io_size);

	/*
	 * Free the bio integrity data for the original bio, as we'll allocate
	 * a new one for each sub-I/O, which could deadlock if we keep the
	 * integrity data for the original bio around.
	 */
	if (bio_integrity(bio))
		fs_bio_integrity_free(bio);

	/*
	 * Resubmit the bio through the iomap bounce machinery.  The original
	 * bio itself is not resubmitted to the block layer, but just used to
	 * track I/O completion of the cloned bios.
	 */
	bio_prepare_reissue(bio, xfs_inode_buftarg(ip)->bt_bdev);
	bio->bi_iter = (struct bvec_iter) {
		.bi_sector	= ioend->io_sector,
		.bi_size	= ioend->io_size,
		.bi_offset	= ioend->io_bvec_offset,
	};
	bio->bi_end_io = xfs_end_bio_bounced;
	iomap_bounce_read(ioend, bdev_logical_block_size(bio->bi_bdev),
			xfs_bounce_submit_ioend);
	memalloc_nofs_restore(nofs_flag);
}

static void
xfs_end_io_read(
	struct bio		*bio)
{
	struct iomap_ioend	*ioend = iomap_ioend_from_bio(bio);
	struct xfs_inode	*ip = XFS_I(ioend->io_inode);
	struct xfs_mount	*mp = ip->i_mount;
	int			error = blk_status_to_errno(bio->bi_status);

	if (!error && (ioend->io_flags & IOMAP_IOEND_INTEGRITY)) {
		error = iomap_ioend_integrity_verify(ioend);
		if ((ioend->io_flags & IOMAP_IOEND_DIRECT) &&
		    READ_ONCE(mp->m_read_bounce) == XFS_READ_BOUNCE_LAZY) {
			/*
			 * We only really need to retry for guard tag errors,
			 * but right now we can't distinguish them from other
			 * (i.e, reftag) errors.
			 */
			if (error ||
			    XFS_TEST_ERROR(mp, XFS_ERRTAG_BOUNCE_REREAD)) {
				xfs_read_bounce_and_resubmit(ioend);
				return;
			}
		}
	}

	xfs_reflink_read_done(ip, ioend);
	iomap_finish_ioends(ioend, error);
}

/*
 * Complete a read that only uses an ioend to keep track of it.  Unlike the
 * other end_io handlers, this one doesn't need task context.
 */
static void
xfs_end_bio_tracked(
	struct bio		*bio)
{
	struct iomap_ioend	*ioend = iomap_ioend_from_bio(bio);
	struct folio_iter	fi;

	xfs_reflink_read_done(XFS_I(ioend->io_inode), ioend);

	if (ioend->io_flags & IOMAP_IOEND_DIRECT) {
		iomap_dio_bio_end_io(bio);
		return;
	}

	/* Errors have to be reported from task context, though. */
	if (bio->bi_status && bio_complete_in_task(bio))
		return;
	bio_for_each_folio_all(fi, bio)
		iomap_finish_folio_read(fi.folio, fi.offset, fi.length,
				blk_status_to_errno(bio->bi_status));
	bio_put(bio);
}

static void
xfs_ioend_submit_read_bio(
	struct iomap_ioend	*ioend)
{
	struct bio		*bio = &ioend->io_bio;
	struct xfs_inode	*ip = XFS_I(ioend->io_inode);

	/* Only used for tracking? */
	if (!mapping_stable_writes(ioend->io_inode->i_mapping)) {
		bio->bi_end_io = xfs_end_bio_tracked;
		submit_bio(bio);
		return;
	}

	if ((ioend->io_flags & IOMAP_IOEND_DIRECT) &&
	    READ_ONCE(ip->i_mount->m_read_bounce) == XFS_READ_BOUNCE_ALWAYS) {
		bio->bi_end_io = xfs_end_bio_bounced;
		iomap_bounce_read(ioend, bdev_logical_block_size(bio->bi_bdev),
				xfs_bounce_submit_ioend);
		return;
	}

	if (ioend->io_flags & IOMAP_IOEND_INTEGRITY)
		fs_bio_integrity_alloc(bio);
	bio->bi_end_io = xfs_end_io_read;
	bio_set_flag(bio, BIO_COMPLETE_IN_TASK);
	submit_bio(bio);
}

/*
 * Find the blocks for a part of a tracked read.  Reduces @len if they aren't
 * contiguous.
 */
static int
xfs_ioend_map_read(
	struct xfs_inode	*ip,
	loff_t			offset,
	unsigned int		*len,
	sector_t		*sector)
{
	struct xfs_mount	*mp = ip->i_mount;
	xfs_fileoff_t		offset_fsb = XFS_B_TO_FSBT(mp, offset);
	xfs_fileoff_t		end_fsb = XFS_B_TO_FSB(mp, offset + *len);
	struct xfs_bmbt_irec	imap;
	int			nimaps = 1;
	unsigned int		lockmode;
	int			error;

	if (xfs_is_shutdown(mp))
		return -EIO;

	lockmode = xfs_ilock_data_map_shared(ip);
	error = xfs_bmapi_read(ip, offset_fsb, end_fsb - offset_fsb, &imap,
			&nimaps, 0);
	xfs_iunlock(ip, lockmode);
	if (error)
		return error;

	/*
	 * CoW only ever replaces written blocks with other written ones, and
	 * our callers hold a lock that keeps out everything else.  The only
	 * exception is the read that uprobes does, which can race with punching
	 * a hole.
	 */
	if (!xfs_bmap_is_written_extent(&imap))
		return -EIO;

	*len = min_t(loff_t, *len, XFS_FSB_TO_B(mp, imap.br_startoff +
				imap.br_blockcount) - offset);
	*sector = xfs_fsb_to_db(ip, imap.br_startblock) +
			BTOBBT(offset - XFS_FSB_TO_B(mp, offset_fsb));
	return 0;
}

/*
 * Read from blocks that aren't contiguous.
 *
 * That only happens if CoW has replaced them since the bio was built, so don't
 * bother doing this asynchronously.
 */
static int
xfs_ioend_read_extents(
	struct iomap_ioend	*ioend)
{
	struct bio		*bio = &ioend->io_bio;
	loff_t			offset = ioend->io_offset;
	int			error = 0;

	while (!error && bio->bi_iter.bi_size) {
		struct iomap_ioend	part;
		unsigned int		len = bio->bi_iter.bi_size;
		sector_t		sector;

		error = xfs_ioend_map_read(XFS_I(ioend->io_inode), offset, &len,
				&sector);
		if (error)
			break;
		error = bio_init_clone(bio->bi_bdev, &part.io_bio, bio,
				GFP_NOFS);
		if (error)
			break;

		/* An ioend can't start in the middle of the bvec array. */
		part.io_bio.bi_io_vec += bio->bi_iter.bi_idx;
		part.io_bio.bi_iter.bi_idx = 0;
		part.io_bio.bi_iter.bi_sector = sector;
		part.io_bio.bi_iter.bi_size = len;
		part.io_bvec_offset = bio->bi_iter.bi_offset;
		part.io_sector = sector;
		part.io_size = len;

		if (ioend->io_flags & IOMAP_IOEND_INTEGRITY)
			fs_bio_integrity_alloc(&part.io_bio);
		error = submit_bio_wait(&part.io_bio);
		if (bio_integrity(&part.io_bio)) {
			if (!error)
				error = iomap_ioend_integrity_verify(&part);
			fs_bio_integrity_free(&part.io_bio);
		}
		bio_uninit(&part.io_bio);

		bio_advance(bio, len);
		offset += len;
	}
	return error;
}

static void
xfs_bounce_read_extents(
	struct iomap_ioend	*ioend)
{
	int			error = xfs_ioend_read_extents(ioend);

	iomap_bounce_read_end_io(ioend, ioend->io_bio.bi_private, error);
}

/*
 * Look up the blocks for a tracked read again, and submit it.
 */
static void
xfs_ioend_resubmit_read(
	struct iomap_ioend	*ioend)
{
	struct bio		*bio = &ioend->io_bio;
	unsigned int		len = ioend->io_size;
	int			error;

	error = xfs_ioend_map_read(XFS_I(ioend->io_inode), ioend->io_offset,
			&len, &ioend->io_sector);
	if (!error && len == ioend->io_size) {
		bio->bi_iter.bi_sector = ioend->io_sector;
		xfs_ioend_submit_read_bio(ioend);
		return;
	}

	/* The data is verified piece by piece, and that needs stable pages. */
	if (!error && (ioend->io_flags & IOMAP_IOEND_DIRECT)) {
		bio->bi_end_io = xfs_end_bio_bounced;
		iomap_bounce_read(ioend, bdev_logical_block_size(bio->bi_bdev),
				xfs_bounce_read_extents);
		return;
	}

	if (!error)
		error = xfs_ioend_read_extents(ioend);
	bio_endio_status(bio, errno_to_blk_status(error));
}

/*
 * Submit a read, and keep CoW from replacing the blocks until it is done.
 */
static void
xfs_ioend_submit_tracked_read(
	const struct iomap_iter	*iter,
	struct iomap_ioend	*ioend)
{
	struct xfs_inode	*ip = XFS_I(iter->inode);
	struct bio		*bio = &ioend->io_bio;
	bool			nowait = iter->flags & IOMAP_NOWAIT;
	unsigned int		nofs_flag;

	bio->bi_end_io = xfs_end_bio_tracked;

	/*
	 * CoW might have to wait for this read.  So don't leave it in a plug
	 * while the caller prepares more I/O, and don't rely on somebody
	 * polling for the completion.
	 */
	if (current->plug)
		blk_finish_plug(current->plug);
	bio_clear_polled(bio);

	if (!xfs_reflink_read_start(ip, ioend, nowait)) {
		bio_wouldblock_error(bio);
		return;
	}

	/*
	 * If the extents have changed since the iomap was looked up, we might
	 * have the wrong blocks.
	 */
	nofs_flag = memalloc_nofs_save();
	if (iter->iomap.validity_cookie ==
	    xfs_iomap_inode_sequence(ip, iter->iomap.flags))
		xfs_ioend_submit_read_bio(ioend);
	else if (nowait)
		bio_wouldblock_error(bio);
	else
		xfs_ioend_resubmit_read(ioend);
	memalloc_nofs_restore(nofs_flag);
}

void
xfs_ioend_submit_read(
	const struct iomap_iter	*iter,
	struct bio		*bio)
{
	struct iomap_ioend	*ioend = iomap_ioend_from_bio(bio);

	if (xfs_reflink_tracks_reads(XFS_I(iter->inode)))
		xfs_ioend_submit_tracked_read(iter, ioend);
	else
		xfs_ioend_submit_read_bio(ioend);
}

/*
 * Read the part of a block that a buffered write doesn't overwrite.
 */
int
xfs_ioend_read_folio_range(
	const struct iomap_iter	*iter,
	struct folio		*folio,
	loff_t			pos,
	size_t			len)
{
	const struct iomap	*srcmap = iomap_iter_srcmap(iter);
	struct xfs_inode	*ip = XFS_I(iter->inode);
	struct iomap_ioend	ioend = {
		.io_list	= LIST_HEAD_INIT(ioend.io_list),
		.io_flags	= iomap_ioend_flags(srcmap),
		.io_inode	= iter->inode,
		.io_offset	= pos,
		.io_size	= len,
	};
	struct bio_vec		bvec;
	unsigned int		nofs_flag;
	int			error;

	if (!xfs_reflink_tracks_reads(ip))
		return iomap_bio_read_folio_range_sync(iter, folio, pos, len);

	bio_init(&ioend.io_bio, srcmap->bdev, &bvec, 1, REQ_OP_READ);
	bio_add_folio_nofail(&ioend.io_bio, folio, len,
			offset_in_folio(folio, pos));

	xfs_reflink_read_start(ip, &ioend, false);
	nofs_flag = memalloc_nofs_save();
	error = xfs_ioend_read_extents(&ioend);
	memalloc_nofs_restore(nofs_flag);
	xfs_reflink_read_done(ip, &ioend);

	bio_uninit(&ioend.io_bio);
	return error;
}

static void
xfs_end_ioend_write_zoned(
	struct iomap_ioend	*ioend)
{
	struct xfs_inode	*ip = XFS_I(ioend->io_inode);
	struct xfs_open_zone	*oz = ioend->io_private;
	struct iomap_ioend	*tmp;
	int			error = -EIO;

	ASSERT(!(ioend->io_flags & IOMAP_IOEND_SHARED));

	if (xfs_is_shutdown(ip->i_mount))
		goto done;

	/*
	 * Zoned writes update the in-core open zone accounting before I/O
	 * submission.  A failed write leaves that state inconsistent, so shut
	 * down the filesystem instead of letting later writers wait forever for
	 * open zone space to become available.
	 */
	error = blk_status_to_errno(ioend->io_bio.bi_status);
	if (unlikely(error)) {
		xfs_force_shutdown(ip->i_mount, SHUTDOWN_META_IO_ERROR);
		goto done;
	}

	error = xfs_zoned_end_io(ip, ioend->io_offset, ioend->io_size,
			ioend->io_sector, oz, NULLFSBLOCK);
	if (error)
		goto done;

	if (!(ioend->io_flags & IOMAP_IOEND_DIRECT) &&
	    xfs_ioend_is_append(ioend))
		error = xfs_setfilesize(ip, ioend->io_offset, ioend->io_size);
done:
	/*
	 * Put the open zone references for all ioends merged into this one in
	 * addition to the main one they were merged into.  If the submission
	 * failed before xfs_zone_alloc_and_submit got called, there is no open
	 * zone and at least in theory that could also happen for merged ioends.
	 */
	list_for_each_entry(tmp, &ioend->io_list, io_list) {
		if (tmp->io_private)
			xfs_open_zone_put(tmp->io_private);
	}
	if (oz)
		xfs_open_zone_put(oz);
	iomap_finish_ioends(ioend, error);
}

static void
xfs_end_ioend_write(
	struct iomap_ioend	*ioend)
{
	struct xfs_inode	*ip = XFS_I(ioend->io_inode);
	struct xfs_mount	*mp = ip->i_mount;
	xfs_off_t		offset = ioend->io_offset;
	size_t			size = ioend->io_size;
	int			error;

	/*
	 * Just clean up the in-memory structures if the fs has been shut down.
	 */
	if (xfs_is_shutdown(mp)) {
		error = -EIO;
		goto done;
	}

	/*
	 * Clean up all COW blocks and underlying data fork delalloc blocks on
	 * I/O error. The delalloc punch is required because this ioend was
	 * mapped to blocks in the COW fork and the associated pages are no
	 * longer dirty. If we don't remove delalloc blocks here, they become
	 * stale and can corrupt free space accounting on unmount.
	 */
	error = blk_status_to_errno(ioend->io_bio.bi_status);
	if (unlikely(error)) {
		if (ioend->io_flags & IOMAP_IOEND_SHARED) {
			xfs_reflink_cancel_cow_range(ip, offset, size, true);
			xfs_bmap_punch_delalloc_range(ip, XFS_DATA_FORK, offset,
					offset + size, NULL);
		}
		goto done;
	}

	/*
	 * Success: commit the COW or unwritten blocks if needed.
	 */
	if (ioend->io_flags & IOMAP_IOEND_SHARED)
		error = xfs_reflink_end_cow(ip, offset, size);
	else if (ioend->io_flags & IOMAP_IOEND_UNWRITTEN)
		error = xfs_iomap_write_unwritten(ip, offset, size, false, 0);

	if (!error &&
	    !(ioend->io_flags & IOMAP_IOEND_DIRECT) &&
	    xfs_ioend_is_append(ioend))
		error = xfs_setfilesize(ip, offset, size);
done:
	iomap_finish_ioends(ioend, error);
}

/*
 * Finish all pending IO completions that require transactional modifications.
 *
 * We try to merge physical and logically contiguous ioends before completion to
 * minimise the number of transactions we need to perform during IO completion.
 * Both unwritten extent conversion and COW remapping need to iterate and modify
 * one physical extent at a time, so we gain nothing by merging physically
 * discontiguous extents here.
 *
 * The ioend chain length that we can be processing here is largely unbound in
 * length and we may have to perform significant amounts of work on each ioend
 * to complete it. Hence we have to be careful about holding the CPU for too
 * long in this loop.
 */
void
xfs_end_io(
	struct work_struct	*work)
{
	struct xfs_inode	*ip =
		container_of(work, struct xfs_inode, i_ioend_work);
	struct iomap_ioend	*ioend;
	struct list_head	tmp;
	unsigned int		nofs_flag;
	unsigned long		flags;

	spin_lock_irqsave(&ip->i_ioend_lock, flags);
	list_replace_init(&ip->i_ioend_list, &tmp);
	spin_unlock_irqrestore(&ip->i_ioend_lock, flags);

	iomap_sort_ioends(&tmp);

	/*
	 * We can allocate memory here while doing writeback on behalf of
	 * memory reclaim.  To avoid memory allocation deadlocks set the
	 * task-wide nofs context for the following operations.
	 */
	nofs_flag = memalloc_nofs_save();
	while ((ioend = list_first_entry_or_null(&tmp, struct iomap_ioend,
			io_list))) {
		list_del_init(&ioend->io_list);
		iomap_ioend_try_merge(ioend, &tmp);
		if (xfs_is_zoned_inode(ip))
			xfs_end_ioend_write_zoned(ioend);
		else
			xfs_end_ioend_write(ioend);
		cond_resched();
	}
	memalloc_nofs_restore(nofs_flag);
}

void
xfs_end_bio(
	struct bio		*bio)
{
	struct iomap_ioend	*ioend = iomap_ioend_from_bio(bio);
	struct xfs_inode	*ip = XFS_I(ioend->io_inode);
	struct xfs_mount	*mp = ip->i_mount;
	unsigned long		flags;

	/*
	 * For Appends record the actually written block number and set the
	 * boundary flag if needed.
	 */
	if (IS_ENABLED(CONFIG_XFS_RT) && bio_is_zone_append(bio)) {
		ioend->io_sector = bio->bi_iter.bi_sector;
		xfs_mark_rtg_boundary(ioend);
	}

	spin_lock_irqsave(&ip->i_ioend_lock, flags);
	if (list_empty(&ip->i_ioend_list))
		WARN_ON_ONCE(!queue_work(mp->m_unwritten_workqueue,
					 &ip->i_ioend_work));
	list_add_tail(&ioend->io_list, &ip->i_ioend_list);
	spin_unlock_irqrestore(&ip->i_ioend_lock, flags);
}
