// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * iomap callack functions
 *
 * Copyright (c) 2025 LG Electronics Co., Ltd.
 */

#include <linux/sizes.h>
#include <linux/writeback.h>

#include "attrib.h"
#include "mft.h"
#include "ntfs.h"
#include "iomap.h"

/* iomap->flags: ->iomap_begin() turned a hole into this delalloc mapping */
#define NTFS_IOMAP_F_WAS_HOLE		IOMAP_F_PRIVATE

/*
 * The write in progress (the inode lock allows one at a time) has not written
 * [@start, @end) yet, but the range can be delalloc and below initialized_size.
 */
void ntfs_set_uncopied(struct ntfs_inode *ni, loff_t start, loff_t end)
{
	unsigned long flags;

	write_lock_irqsave(&ni->size_lock, flags);
	ni->uncopied_start = start;
	ni->uncopied_end = end;
	write_unlock_irqrestore(&ni->size_lock, flags);
}

/*
 * A delalloc cluster up to the one before @end may be dirty only in part, after
 * a failure or a store through a mapping past initialized_size.
 */
void ntfs_set_partial(struct ntfs_inode *ni, loff_t end)
{
	unsigned long flags;

	end = round_up(end, ni->vol->cluster_size);
	write_lock_irqsave(&ni->size_lock, flags);
	ni->partial_end = max(ni->partial_end, end);
	write_unlock_irqrestore(&ni->size_lock, flags);
}

/*
 * Return where a writeback mapping from @offset may end, at most @end.
 *
 * A delalloc cluster is dirty as a whole up to initialized_size, so writeback
 * can allocate a run of them at once and write what is dirty.  There are two
 * exceptions, where readers that do not take the inode lock (page faults,
 * splice()) would find the old contents of the new clusters.  Set @zero for
 * them, to zero the clusters on disk before the runlist shows them:
 *  - The write in progress has not copied into its clusters yet.  Stop before
 *    them.  iomap dirties a folio before ->put_folio() moves uncopied_start, so
 *    writeback can also start in one of them: map that one alone.
 *  - The cluster may be dirty only in part, see ntfs_set_partial().
 *
 * The caller holds the runlist lock for writing.
 */
static loff_t ntfs_writeback_limit(struct ntfs_inode *ni, loff_t offset,
				   loff_t end, bool *zero)
{
	u32 cs = ni->vol->cluster_size;
	unsigned long flags;
	loff_t start;

	read_lock_irqsave(&ni->size_lock, flags);
	if (ni->uncopied_start < ni->uncopied_end &&
	    offset < round_up(ni->uncopied_end, cs)) {
		start = round_down(ni->uncopied_start, cs);
		if (offset < start) {
			end = min(end, start);
		} else {
			end = min(end, round_down(offset, cs) + cs);
			*zero = true;
		}
	}
	if (offset < ni->partial_end) {
		end = min(end, ni->partial_end);
		*zero = true;
	}
	read_unlock_irqrestore(&ni->size_lock, flags);
	return end;
}

static void ntfs_iomap_put_folio_non_resident(struct inode *inode, loff_t pos,
					      unsigned int len, struct folio *folio,
					      bool copy)
{
	struct ntfs_inode *ni = NTFS_I(inode);
	unsigned long sector_size = 1UL << inode->i_blkbits;
	loff_t start_down, end_up, init;
	unsigned long flags;

	start_down = round_down(pos, sector_size);
	end_up = (pos + len - 1) | (sector_size - 1);
	init = ni->initialized_size;

	if (init >= start_down && init <= end_up) {
		if (init < pos) {
			loff_t offset = offset_in_folio(folio, pos + len);

			if (offset == 0)
				offset = folio_size(folio);
			folio_zero_segments(folio,
					    offset_in_folio(folio, init),
					    offset_in_folio(folio, pos),
					    offset,
					    folio_size(folio));

		} else  {
			loff_t offset = max_t(loff_t, pos + len, init);

			offset = offset_in_folio(folio, offset);
			if (offset == 0)
				offset = folio_size(folio);
			folio_zero_segment(folio,
					   offset,
					   folio_size(folio));
		}
	} else if (init <= pos) {
		loff_t offset = 0, offset2 = offset_in_folio(folio, pos + len);

		if ((init >> folio_shift(folio)) == (pos >> folio_shift(folio)))
			offset = offset_in_folio(folio, init);
		if (offset2 == 0)
			offset2 = folio_size(folio);
		folio_zero_segments(folio,
				    offset,
				    offset_in_folio(folio, pos),
				    offset2,
				    folio_size(folio));
	}
	/*
	 * [pos, pos + len) is copied and dirty.  Only the copy moves the
	 * range: zeroing runs inside ->iomap_begin() of the write too, before
	 * the copy reaches the cluster it zeroes.  Only the write that got here
	 * sets the range, so it can look without the lock whether there is one.
	 */
	if (copy && len && ni->uncopied_start < ni->uncopied_end) {
		write_lock_irqsave(&ni->size_lock, flags);
		if (ni->uncopied_start < ni->uncopied_end &&
		    pos <= ni->uncopied_start && ni->uncopied_start < pos + len)
			ni->uncopied_start = pos + len;
		write_unlock_irqrestore(&ni->size_lock, flags);
	}
	folio_unlock(folio);
	folio_put(folio);
}

/*
 * iomap_zero_range is called for an area beyond the initialized size,
 * garbage values can be read, so zeroing out is needed.
 */
static void __ntfs_iomap_put_folio(struct inode *inode, loff_t pos,
				   unsigned int len, struct folio *folio,
				   bool copy)
{
	if (NInoNonResident(NTFS_I(inode)))
		return ntfs_iomap_put_folio_non_resident(inode, pos,
							 len, folio, copy);
	folio_unlock(folio);
	folio_put(folio);
}

static void ntfs_iomap_put_folio(struct inode *inode, loff_t pos,
				 unsigned int len, struct folio *folio)
{
	__ntfs_iomap_put_folio(inode, pos, len, folio, false);
}

static void ntfs_iomap_put_copied_folio(struct inode *inode, loff_t pos,
					unsigned int len, struct folio *folio)
{
	__ntfs_iomap_put_folio(inode, pos, len, folio, true);
}

/* Never 0: a mapping with no cookie is not checked. */
static u64 ntfs_alloc_cookie(struct ntfs_inode *ni)
{
	return (u64)READ_ONCE(ni->alloc_seq) + 1;
}

/*
 * A buffered write maps a hole or delalloc run as delalloc and copies into
 * the page cache afterwards, without the locks a write fault or writeback
 * takes to allocate the clusters.  If one of them allocates them meanwhile
 * and the folio is written back and reclaimed, __iomap_write_begin() would
 * zero the parts of a block that the write does not cover instead of
 * reading what a write through a mapping put there.  Every allocation
 * bumps ni->alloc_seq; when it moved since the mapping was made, the
 * mapping is still good only if its clusters are all still delalloc.
 * A stale mapping ends like a short write (->iomap_end() releases what was
 * not copied) and the rest of the write is mapped again.
 */
static bool ntfs_iomap_valid(struct inode *inode, const struct iomap *iomap)
{
	struct ntfs_inode *ni = NTFS_I(inode);
	struct ntfs_volume *vol = ni->vol;
	struct runlist_element *rl;
	unsigned long flags;
	loff_t start;
	s64 vcn, end;
	bool valid = true;

	if (!iomap->validity_cookie ||
	    iomap->validity_cookie == ntfs_alloc_cookie(ni))
		return true;

	start = iomap->offset;
	/*
	 * Writeback may allocate the clusters this write has copied into
	 * already; only those from the one the copy is in on matter.  While
	 * the gap before the write is zeroed, the copy is not in this mapping.
	 */
	read_lock_irqsave(&ni->size_lock, flags);
	if (ni->uncopied_start < ni->uncopied_end &&
	    ni->uncopied_start > start &&
	    ni->uncopied_start < iomap->offset + iomap->length)
		start = ni->uncopied_start;
	read_unlock_irqrestore(&ni->size_lock, flags);
	vcn = ntfs_bytes_to_cluster(vol, start);
	end = ntfs_bytes_to_cluster(vol, round_up(iomap->offset + iomap->length,
						  vol->cluster_size));
	down_read(&ni->runlist.lock);
	rl = __ntfs_attr_find_vcn_nolock(&ni->runlist, vcn);
	if (IS_ERR(rl))
		valid = false;
	for (; valid && vcn < end; rl++) {
		if (!rl->length || rl->lcn != LCN_DELALLOC)
			valid = false;
		vcn = rl->vcn + rl->length;
	}
	up_read(&ni->runlist.lock);
	return valid;
}

const struct iomap_write_ops ntfs_iomap_folio_ops = {
	.put_folio = ntfs_iomap_put_folio,
	.iomap_valid = ntfs_iomap_valid,
};

/* For the copy of a buffered write, which moves its uncopied range. */
static const struct iomap_write_ops ntfs_iomap_copy_ops = {
	.put_folio = ntfs_iomap_put_copied_folio,
	.iomap_valid = ntfs_iomap_valid,
};

static int ntfs_read_iomap_begin_resident(struct inode *inode, loff_t offset, loff_t length,
		unsigned int flags, struct iomap *iomap, bool keep_mrec_lock)
{
	struct ntfs_inode *base_ni, *ni = NTFS_I(inode);
	struct ntfs_attr_search_ctx *ctx;
	loff_t i_size;
	u32 attr_len;
	int err = 0;
	char *kattr;

	base_ni = ntfs_base_inode(ni);
	mutex_lock(&base_ni->mrec_lock);

	ctx = ntfs_attr_get_search_ctx(base_ni, NULL);
	if (IS_ERR(ctx)) {
		err = PTR_ERR(ctx);
		ctx = NULL;
		goto out;
	}

	err = ntfs_attr_lookup(ni->type, ni->name, ni->name_len,
			CASE_SENSITIVE, 0, NULL, 0, ctx);
	if (unlikely(err))
		goto out;

	attr_len = le32_to_cpu(ctx->attr->data.resident.value_length);
	if (unlikely(attr_len > ni->initialized_size))
		attr_len = ni->initialized_size;
	i_size = i_size_read(inode);

	if (unlikely(attr_len > i_size)) {
		/* Race with shrinking truncate. */
		attr_len = i_size;
	}

	if (offset >= attr_len) {
		if (flags & IOMAP_REPORT)
			err = -ENOENT;
		else {
			iomap->type = IOMAP_HOLE;
			iomap->offset = offset;
			iomap->length = length;
		}
		goto out;
	}

	kattr = (u8 *)ctx->attr + le16_to_cpu(ctx->attr->data.resident.value_offset);

	iomap->type = IOMAP_INLINE;
	iomap->inline_data = kattr;
	iomap->offset = 0;
	iomap->length = attr_len;

out:
	if (ctx)
		ntfs_attr_put_search_ctx(ctx);

	if (!err && keep_mrec_lock &&
	    iomap->type == IOMAP_INLINE) {
		iomap->private = base_ni;
		return 0;
	}

	mutex_unlock(&base_ni->mrec_lock);

	return err;
}

/*
 * ntfs_read_iomap_begin_non_resident - map non-resident NTFS file data
 * @inode:		inode to map
 * @offset:		file offset to map
 * @length:		length of mapping
 * @flags:		IOMAP flags
 * @iomap:		iomap structure to fill
 * @need_unwritten:	true if UNWRITTEN extent type is needed
 *
 * Map a range of a non-resident NTFS file to an iomap extent.
 *
 * NTFS UNWRITTEN extent handling:
 * ================================
 * The concept of an unwritten extent in NTFS is slightly different from
 * that of other filesystems. NTFS conceptually manages only a single
 * continuous unwritten region, which is strictly defined based on
 * initialized_size.
 *
 * File offset layout:
 *   0                        initialized_size                   i_size(EOF)
 *   |----------#0----------|----------#1----------|----------#2----------|
 *   | Actual data          | Pre-allocated        | Pre-allocated        |
 *   | (user written)       | (within initialized) | (initialized ~ EOF)  |
 *   |----------------------|----------------------|----------------------|
 *   MAPPED                 MAPPED                 UNWRITTEN (conditionally)
 *
 * Region #0: User-written data, initialized and valid.
 * Region #1: Pre-allocated within initialized_size, must be zero-initialized
 *            by the filesystem before exposure to userspace.
 * Region #2: Pre-allocated beyond initialized_size, does not need initialization.
 *
 * The @need_unwritten parameter controls whether region #2 is mapped as
 * IOMAP_UNWRITTEN or IOMAP_MAPPED:
 * - For seek operations (SEEK_DATA/SEEK_HOLE): IOMAP_MAPPED is needed to
 *   prevent iomap_seek_data from incorrectly interpreting pre-allocated
 *   space as a hole. Since NTFS does not support multiple unwritten extents,
 *   all pre-allocated regions should be treated as data, not holes.
 * - For zero_range operations: IOMAP_MAPPED is needed to be zeroed out.
 *
 * Return: 0 on success, negative error code on failure.
 */
static int ntfs_read_iomap_begin_non_resident(struct inode *inode, loff_t offset,
		loff_t length, unsigned int flags, struct iomap *iomap,
		bool need_unwritten)
{
	struct ntfs_inode *ni = NTFS_I(inode);
	s64 vcn;
	s64 lcn;
	struct runlist_element *rl;
	struct ntfs_volume *vol = ni->vol;
	loff_t vcn_ofs;
	loff_t rl_length;

	vcn = ntfs_bytes_to_cluster(vol, offset);
	vcn_ofs = ntfs_bytes_to_cluster_off(vol, offset);

	down_write(&ni->runlist.lock);
	rl = ntfs_attr_vcn_to_rl(ni, vcn, &lcn);
	if (IS_ERR(rl)) {
		up_write(&ni->runlist.lock);
		return PTR_ERR(rl);
	}

	if (flags & IOMAP_REPORT) {
		if (lcn < LCN_HOLE) {
			up_write(&ni->runlist.lock);
			return -ENOENT;
		}
	} else if (lcn < LCN_ENOENT) {
		up_write(&ni->runlist.lock);
		return -EINVAL;
	}

	iomap->bdev = inode->i_sb->s_bdev;
	iomap->offset = offset;

	if (lcn <= LCN_DELALLOC) {
		if (lcn == LCN_DELALLOC) {
			iomap->type = IOMAP_DELALLOC;
			/*
			 * iomap_zero_range() writes through this mapping with
			 * ntfs_iomap_folio_ops: have ntfs_iomap_valid() catch
			 * writeback allocating the run meanwhile.
			 */
			iomap->validity_cookie = ntfs_alloc_cookie(ni);
		} else {
			iomap->type = IOMAP_HOLE;
		}
		iomap->addr = IOMAP_NULL_ADDR;
	} else {
		if (need_unwritten && offset >= ni->initialized_size)
			iomap->type = IOMAP_UNWRITTEN;
		else
			iomap->type = IOMAP_MAPPED;
		iomap->addr = ntfs_cluster_to_bytes(vol, lcn) + vcn_ofs;
	}

	rl_length = ntfs_cluster_to_bytes(vol, rl->length - (vcn - rl->vcn));

	if (rl_length == 0 && rl->lcn > LCN_DELALLOC) {
		ntfs_error(inode->i_sb,
				"runlist(vcn : %lld, length : %lld, lcn : %lld) is corrupted\n",
				rl->vcn, rl->length, rl->lcn);
		up_write(&ni->runlist.lock);
		return -EIO;
	}

	/*
	 * At or past the allocated size, ntfs_attr_vcn_to_rl() returns the
	 * end of the runlist and rl_length is not positive: map the rest as a
	 * hole.
	 */
	if (rl_length > 0 && length > rl_length - vcn_ofs)
		iomap->length = rl_length - vcn_ofs;
	else
		iomap->length = length;
	up_write(&ni->runlist.lock);

	if (!(flags & IOMAP_ZERO) &&
			iomap->type == IOMAP_MAPPED &&
			iomap->offset < ni->initialized_size &&
			iomap->offset + iomap->length > ni->initialized_size) {
		iomap->length = round_up(ni->initialized_size, 1 << inode->i_blkbits) -
			iomap->offset;
	}
	iomap->flags |= IOMAP_F_MERGED;

	return 0;
}

static int __ntfs_read_iomap_begin(struct inode *inode, loff_t offset, loff_t length,
		unsigned int flags, struct iomap *iomap, struct iomap *srcmap,
		bool need_unwritten, bool keep_mrec_lock)
{
	if (NInoNonResident(NTFS_I(inode)))
		return ntfs_read_iomap_begin_non_resident(inode, offset, length,
				flags, iomap, need_unwritten);
	return ntfs_read_iomap_begin_resident(inode, offset, length,
					     flags, iomap, keep_mrec_lock);
}

static int ntfs_read_iomap_begin(struct inode *inode, loff_t offset, loff_t length,
		unsigned int flags, struct iomap *iomap, struct iomap *srcmap)
{
	return __ntfs_read_iomap_begin(inode, offset, length, flags, iomap,
			srcmap, true, true);
}

static int ntfs_read_iomap_end(struct inode *inode, loff_t pos, loff_t length,
		ssize_t written, unsigned int flags, struct iomap *iomap)
{
	struct ntfs_inode *base_ni = iomap->private;

	if (base_ni)
		mutex_unlock(&base_ni->mrec_lock);
	return written;
}

DEFINE_IOMAP_ITER_NEXT_END(ntfs_read_iomap_next, ntfs_read_iomap_begin,
		ntfs_read_iomap_end);

static int ntfs_seek_iomap_begin(struct inode *inode, loff_t offset, loff_t length,
		unsigned int flags, struct iomap *iomap, struct iomap *srcmap)
{
	return __ntfs_read_iomap_begin(inode, offset, length, flags, iomap,
			srcmap, false, false);
}

DEFINE_IOMAP_ITER_NEXT(ntfs_seek_iomap_next, ntfs_seek_iomap_begin);

int ntfs_dio_zero_range(struct inode *inode, loff_t offset, loff_t length)
{
	if ((offset | length) & (SECTOR_SIZE - 1))
		return -EINVAL;

	return  blkdev_issue_zeroout(inode->i_sb->s_bdev,
				     offset >> SECTOR_SHIFT,
				     length >> SECTOR_SHIFT,
				     GFP_NOFS,
				     BLKDEV_ZERO_NOUNMAP);
}

/*
 * Zero the part of a new delalloc cluster that the buffered write does not
 * cover, in the page cache, so that writeback writes the whole cluster.
 * Writeback can allocate the delalloc run while this runs (the folios
 * zeroed first are dirty), so the zeroing must not depend on the mapping
 * staying delalloc: iomap_zero_range() zeroes delalloc and mapped ranges
 * alike.  The caller holds the invalidate lock, which keeps page faults
 * from putting data into the cluster meanwhile.  A fatal signal must not
 * stop the zeroing part way: the cluster would stay delalloc with only its
 * first folios zeroed, and a later write into it would not zero the rest.
 */
static int ntfs_zero_range(struct inode *inode, loff_t offset, loff_t length)
{
	return ntfs_zero_range_unkillable(inode, offset, length);
}

/*
 * Zero cluster @vcn of a new delalloc run with ntfs_zero_range(), up to the
 * end of the file.
 *
 * That can still fail part way (ENOMEM).  When it fails below
 * initialized_size, drop the folios it zeroed, so that the cluster is not
 * left zeroed in part.  They hold nothing but zeroes of the former hole.
 * If writeback has allocated the cluster since, it zeroed the cluster on disk
 * (ntfs_writeback_limit()), so nothing is lost either.
 * Past initialized_size nothing has to be dropped: whoever raises that size
 * zeroes up to it.
 */
static int ntfs_zero_new_cluster(struct inode *inode, s64 vcn)
{
	struct ntfs_inode *ni = NTFS_I(inode);
	u32 cs = ni->vol->cluster_size;
	loff_t start = ntfs_cluster_to_bytes(ni->vol, vcn);
	loff_t end = min_t(loff_t, start + cs, i_size_read(inode));
	loff_t init;
	int err;

	if (end <= start)
		return 0;
	init = clamp_t(loff_t, round_up(ni->initialized_size, PAGE_SIZE),
		       start, end);
	if (init > start) {
		err = ntfs_zero_range(inode, start, init - start);
		if (err) {
			/* one folio is zeroed whole or not at all */
			if (cs > PAGE_SIZE)
				truncate_pagecache_range(inode, start,
							 start + cs - 1);
			return err;
		}
	}
	if (end > init)
		return ntfs_zero_range(inode, init, end - init);
	return 0;
}

static void __ntfs_write_delalloc_release(struct inode *inode, loff_t pos,
					  loff_t length, ssize_t written,
					  unsigned int flags,
					  struct iomap *iomap);

static int ntfs_write_simple_iomap_begin_non_resident(struct inode *inode, loff_t offset,
						      loff_t length, struct iomap *iomap)
{
	struct ntfs_inode *ni = NTFS_I(inode);
	struct ntfs_inode *mrec_ni = ntfs_inode_is_named_stream(ni) ?
			ntfs_base_inode(ni) : ni;
	struct ntfs_volume *vol = ni->vol;
	loff_t vcn_ofs, rl_length;
	struct runlist_element *rl, *rlc;
	bool is_retry = false;
	int err = 0, map_err = 0;
	unsigned long flags;
	s64 vcn, lcn;
	s64 max_clu_count =
		ntfs_bytes_to_cluster(vol, round_up(length, vol->cluster_size));

	vcn = ntfs_bytes_to_cluster(vol, offset);
	vcn_ofs = ntfs_bytes_to_cluster_off(vol, offset);

	down_read(&ni->runlist.lock);
	rl = ni->runlist.rl;
	if (!rl) {
		up_read(&ni->runlist.lock);
		err = ntfs_map_runlist(ni, vcn);
		if (err) {
			mutex_unlock(&mrec_ni->mrec_lock);
			return -ENOENT;
		}
		down_read(&ni->runlist.lock);
		rl = ni->runlist.rl;
	}
	up_read(&ni->runlist.lock);

	down_write(&ni->runlist.lock);
remap_rl:
	/* Seek to element containing target vcn. */
	rl = __ntfs_attr_find_vcn_nolock(&ni->runlist, vcn);
	if (IS_ERR(rl)) {
		up_write(&ni->runlist.lock);
		mutex_unlock(&mrec_ni->mrec_lock);
		return -EIO;
	}
	lcn = ntfs_rl_vcn_to_lcn(rl, vcn);

	if (lcn <= LCN_RL_NOT_MAPPED && is_retry == false) {
		is_retry = true;
		map_err = ntfs_map_runlist_nolock(ni, vcn, NULL);
		if (!map_err) {
			rl = ni->runlist.rl;
			goto remap_rl;
		}
	}

	/*
	 * As in ntfs_attr_vcn_to_rl(): a runlist fragment that could not be
	 * mapped is not a hole.  Treating it as one would put a delalloc
	 * extent over clusters that are allocated on disk but unknown to us.
	 */
	if (lcn == LCN_RL_NOT_MAPPED) {
		up_write(&ni->runlist.lock);
		mutex_unlock(&mrec_ni->mrec_lock);
		return map_err == -ENOMEM ? -ENOMEM : -EIO;
	}

	max_clu_count = min(max_clu_count, rl->length - (vcn - rl->vcn));
	if (max_clu_count == 0) {
		ntfs_error(inode->i_sb,
				"runlist(vcn : %lld, length : %lld) is corrupted\n",
				rl->vcn, rl->length);
		up_write(&ni->runlist.lock);
		mutex_unlock(&mrec_ni->mrec_lock);
		return -EIO;
	}

	iomap->bdev = inode->i_sb->s_bdev;
	iomap->offset = offset;

	if (lcn <= LCN_DELALLOC) {
		if (lcn < LCN_DELALLOC) {
			max_clu_count =
				ntfs_reserve_clusters(vol, max_clu_count, true);
			if (max_clu_count < 0) {
				err = max_clu_count;
				up_write(&ni->runlist.lock);
				mutex_unlock(&mrec_ni->mrec_lock);
				return err;
			}
		}

		iomap->type = IOMAP_DELALLOC;
		iomap->addr = IOMAP_NULL_ADDR;

		if (lcn <= LCN_HOLE) {
			size_t new_rl_count;

			rlc = kmalloc(sizeof(struct runlist_element) * 2,
					GFP_NOFS);
			if (!rlc) {
				ntfs_release_dirty_clusters(vol, max_clu_count);
				up_write(&ni->runlist.lock);
				mutex_unlock(&mrec_ni->mrec_lock);
				return -ENOMEM;
			}

			rlc->vcn = vcn;
			rlc->lcn = LCN_DELALLOC;
			rlc->length = max_clu_count;

			rlc[1].vcn = vcn + max_clu_count;
			rlc[1].lcn = LCN_RL_NOT_MAPPED;
			rlc[1].length = 0;

			rl = ntfs_runlists_merge(&ni->runlist, rlc, 0,
					&new_rl_count);
			if (IS_ERR(rl)) {
				ntfs_error(vol->sb, "Failed to merge runlists");
				ntfs_release_dirty_clusters(vol, max_clu_count);
				up_write(&ni->runlist.lock);
				mutex_unlock(&mrec_ni->mrec_lock);
				kfree(rlc);
				return PTR_ERR(rl);
			}

			ni->runlist.rl = rl;
			ni->runlist.count = new_rl_count;
			/* No delalloc cluster is left that could be partial. */
			if (!ni->i_dealloc_clusters) {
				write_lock_irqsave(&ni->size_lock, flags);
				ni->partial_end = 0;
				write_unlock_irqrestore(&ni->size_lock, flags);
			}
			ni->i_dealloc_clusters += max_clu_count;
		}
		iomap->validity_cookie = ntfs_alloc_cookie(ni);

		rl_length = ntfs_cluster_to_bytes(vol, max_clu_count);
		if (length > rl_length - vcn_ofs)
			iomap->length = rl_length - vcn_ofs;
		else
			iomap->length = length;
		/*
		 * Before writeback can see the new delalloc clusters.  The range
		 * can end after this mapping: a later part of the write can
		 * have a delalloc cluster that is dirty only in part.
		 */
		ntfs_set_uncopied(ni, offset, max_t(loff_t, ni->uncopied_end,
						    offset + iomap->length));
		up_write(&ni->runlist.lock);
		mutex_unlock(&mrec_ni->mrec_lock);

		iomap->flags = 0;
		if (lcn <= LCN_HOLE) {
			loff_t end = offset + length;

			/*
			 * The whole mapping was a hole before this write.  Only
			 * then are its delalloc clusters new: ->iomap_end()
			 * punches out what such a write did not copy.
			 */
			iomap->flags |= IOMAP_F_NEW | NTFS_IOMAP_F_WAS_HOLE;

			if (vcn_ofs || ((vol->cluster_size > iomap->length) &&
					end < ni->initialized_size))
				err = ntfs_zero_new_cluster(inode, vcn);
			if (!err && max_clu_count > 1 &&
			    (iomap->length & vol->cluster_size_mask &&
			     end < ni->initialized_size))
				err = ntfs_zero_new_cluster(inode, vcn +
							    max_clu_count - 1);

			if (err) {
				/* It is zeroed folio by folio. */
				if (vol->cluster_size > PAGE_SIZE)
					ntfs_set_partial(ni, offset +
							 iomap->length);
				/* Nothing will be copied. */
				__ntfs_write_delalloc_release(inode, offset,
							      iomap->length, 0,
							      IOMAP_WRITE,
							      iomap);
				return err;
			}
		}
	} else {
		up_write(&ni->runlist.lock);
		mutex_unlock(&mrec_ni->mrec_lock);

		iomap->type = IOMAP_MAPPED;
		iomap->addr = ntfs_cluster_to_bytes(vol, lcn) + vcn_ofs;

		rl_length = ntfs_cluster_to_bytes(vol, max_clu_count);
		if (length > rl_length - vcn_ofs)
			iomap->length = rl_length - vcn_ofs;
		else
			iomap->length = length;
	}

	return 0;
}

#define NTFS_IOMAP_FLAGS_BEGIN		BIT(1)
#define NTFS_IOMAP_FLAGS_DIO		BIT(2)
#define	NTFS_IOMAP_FLAGS_MKWRITE	BIT(3)
#define	NTFS_IOMAP_FLAGS_WRITEBACK	BIT(4)

static int ntfs_write_da_iomap_begin_non_resident(struct inode *inode,
		loff_t offset, loff_t length, unsigned int flags,
		struct iomap *iomap, int ntfs_iomap_flags)
{
	struct ntfs_inode *ni = NTFS_I(inode);
	struct ntfs_inode *mrec_ni = ntfs_inode_is_named_stream(ni) ?
			ntfs_base_inode(ni) : ni;
	struct ntfs_volume *vol = ni->vol;
	loff_t vcn_ofs, rl_length;
	s64 vcn, start_lcn, lcn_count;
	bool balloc = false, update_mp, zero_new, dio_append = false;
	int err;
	s64 max_clu_count =
		ntfs_bytes_to_cluster(vol, round_up(length, vol->cluster_size));

	vcn = ntfs_bytes_to_cluster(vol, offset);
	vcn_ofs = ntfs_bytes_to_cluster_off(vol, offset);

	update_mp = ntfs_iomap_flags & (NTFS_IOMAP_FLAGS_DIO | NTFS_IOMAP_FLAGS_MKWRITE) ||
			NInoAttr(ni) || ni->mft_no < FILE_first_user;
	/*
	 * A write fault into a hole dirties only the faulting folio: the rest
	 * of a cluster that the folio does not cover has to be zeroed on disk
	 * before other readers can map the cluster.  Not so if only the end of
	 * the file cuts @length and the folio has the whole cluster.
	 */
	zero_new = ntfs_iomap_flags & NTFS_IOMAP_FLAGS_MKWRITE &&
		   (offset | length) & vol->cluster_size_mask &&
		   (vol->cluster_size > PAGE_SIZE ||
		    offset + length < i_size_read(inode));
	/*
	 * Direct I/O does not fill holes: the new clusters would be in the
	 * runlist, readable by buffered reads, page faults and splice(),
	 * before the data reaches them.  ntfs_dio_write_iter() writes the
	 * rest of the request through the page cache instead.  It can still
	 * allocate a delalloc run whose folios are gone (writeback failed to
	 * allocate it), so zero what it allocates before the runlist shows it.
	 * A direct append allocates its clusters: they are past the end of the
	 * file for readers until ->end_io() raises the sizes.
	 */
	if (ntfs_iomap_flags & NTFS_IOMAP_FLAGS_DIO) {
		/* As iomap does for allocated clusters, but also for holes. */
		if ((offset | length) &
		    (bdev_logical_block_size(inode->i_sb->s_bdev) - 1)) {
			mutex_unlock(&mrec_ni->mrec_lock);
			return -EINVAL;
		}
		dio_append = round_down(offset, vol->cluster_size) >=
			     i_size_read(inode);
		zero_new = !dio_append;
	}
	down_write(&ni->runlist.lock);
	if (ntfs_iomap_flags & NTFS_IOMAP_FLAGS_WRITEBACK) {
		length = ntfs_writeback_limit(ni, offset, offset + length,
					      &zero_new) - offset;
		max_clu_count = ntfs_bytes_to_cluster(vol, length +
						      vol->cluster_size - 1);
	}
	/* The zeroing holds the locks, so do not zero too much. */
	if (zero_new)
		max_clu_count = min_t(s64, max_clu_count,
				      max(SZ_16M >> vol->cluster_size_bits, 1));
	err = ntfs_attr_map_cluster(ni, vcn, &start_lcn, &lcn_count,
			max_clu_count, &balloc, update_mp,
			ntfs_iomap_flags & (NTFS_IOMAP_FLAGS_WRITEBACK |
					    NTFS_IOMAP_FLAGS_DIO) && !dio_append,
			zero_new);
	/*
	 * iomap leaves the folio clean, while the cluster stays delalloc: a
	 * later write to one block of it does not bring the others back.
	 */
	if (err && ntfs_iomap_flags & NTFS_IOMAP_FLAGS_WRITEBACK)
		ntfs_set_partial(ni, round_up(offset + 1,
				mapping_max_folio_size(inode->i_mapping)));
	up_write(&ni->runlist.lock);
	mutex_unlock(&mrec_ni->mrec_lock);
	if (err)
		return err;
	/*
	 * ntfs_dio_write_iter() falls back to a buffered write.  It does not
	 * start a NOWAIT write that has a hole.
	 */
	if (ntfs_iomap_flags & NTFS_IOMAP_FLAGS_DIO && start_lcn == LCN_HOLE)
		return -ENOTBLK;

	iomap->bdev = inode->i_sb->s_bdev;
	iomap->offset = offset;

	rl_length = ntfs_cluster_to_bytes(vol, lcn_count);
	if (length > rl_length - vcn_ofs)
		iomap->length = rl_length - vcn_ofs;
	else
		iomap->length = length;

	if (start_lcn == LCN_HOLE)
		iomap->type = IOMAP_HOLE;
	else
		iomap->type = IOMAP_MAPPED;
	if (balloc == true)
		iomap->flags = IOMAP_F_NEW;

	iomap->addr = ntfs_cluster_to_bytes(vol, start_lcn) + vcn_ofs;

	if (ntfs_iomap_flags & NTFS_IOMAP_FLAGS_MKWRITE &&
	    iomap->offset + iomap->length > ni->initialized_size) {
		/* The cluster of the old size may be delalloc and not full. */
		if (ni->initialized_size & vol->cluster_size_mask)
			ntfs_set_partial(ni, ni->initialized_size);
		err = ntfs_attr_set_initialized_size(ni,
				iomap->offset + iomap->length);
	}

	return err;
}

/* On success the caller holds mrec_lock while using inline_data. */
static int ntfs_map_resident_data_for_write(struct inode *inode,
		struct iomap *iomap)
{
	struct ntfs_inode *ni = NTFS_I(inode);
	struct ntfs_inode *base_ni = ntfs_base_inode(ni);
	struct ntfs_attr_search_ctx *ctx;
	struct attr_record *a;
	u32 attr_len;
	int err;

	mutex_lock(&base_ni->mrec_lock);
	ctx = ntfs_attr_get_search_ctx(base_ni, NULL);
	if (IS_ERR(ctx)) {
		err = PTR_ERR(ctx);
		goto unlock;
	}

	err = ntfs_attr_lookup(ni->type, ni->name, ni->name_len,
			CASE_SENSITIVE, 0, NULL, 0, ctx);
	if (err) {
		if (err == -ENOENT)
			err = -EIO;
		goto put_ctx;
	}

	a = ctx->attr;
	if (a->non_resident) {
		err = -EIO;
		goto put_ctx;
	}
	attr_len = le32_to_cpu(a->data.resident.value_length);
	if (!attr_len || (iomap->length && attr_len != iomap->length)) {
		err = -EIO;
		goto put_ctx;
	}

	iomap->type = IOMAP_INLINE;
	iomap->inline_data = (u8 *)a + le16_to_cpu(a->data.resident.value_offset);
	iomap->offset = 0;
	iomap->length = attr_len;

	/* Writeback takes mrec_lock before writing the record. */
	mark_mft_record_dirty(ctx->ntfs_ino);
put_ctx:
	ntfs_attr_put_search_ctx(ctx);
	if (!err)
		return 0;
unlock:
	mutex_unlock(&base_ni->mrec_lock);

	return err;
}

static struct folio *ntfs_resident_write_get_folio(struct iomap_iter *iter,
		loff_t pos, unsigned int len)
{
	struct folio *folio = iomap_get_folio(iter, pos, len);
	int err;

	if (IS_ERR(folio))
		return folio;

	/*
	 * iomap prefaults the source before this callback and copies with
	 * faults disabled afterwards.
	 * Take mrec_lock after the folio lock, as on the read path.
	 */
	err = ntfs_map_resident_data_for_write(iter->inode, &iter->iomap);
	if (err) {
		folio_unlock(folio);
		folio_put(folio);
		return ERR_PTR(err);
	}
	return folio;
}

static void ntfs_resident_write_put_folio(struct inode *inode, loff_t pos,
		unsigned int copied, struct folio *folio)
{
	struct ntfs_inode *base_ni = ntfs_base_inode(NTFS_I(inode));

	mutex_unlock(&base_ni->mrec_lock);
	folio_unlock(folio);
	folio_put(folio);
}

static const struct iomap_write_ops ntfs_resident_write_ops = {
	.get_folio = ntfs_resident_write_get_folio,
	.put_folio = ntfs_resident_write_put_folio,
};

static int ntfs_write_iomap_begin_non_resident(struct inode *inode, loff_t offset,
					       loff_t length, unsigned int flags,
					       struct iomap *iomap, int ntfs_iomap_flags)
{
	struct ntfs_inode *ni = NTFS_I(inode);
	struct ntfs_inode *mrec_ni = ntfs_inode_is_named_stream(ni) ?
			ntfs_base_inode(ni) : ni;

	if (ntfs_iomap_flags & NTFS_IOMAP_FLAGS_BEGIN) {
		/* Otherwise, the write fills its clusters and zeroes nothing. */
		bool lock = (offset | length) & ni->vol->cluster_size_mask;
		int err;

		/*
		 * A hole becomes delalloc here and the rest of its partial
		 * clusters is zeroed after the locks below are dropped: keep
		 * page faults, which could write into those clusters, out
		 * until then.
		 */
		if (lock)
			filemap_invalidate_lock(inode->i_mapping);
		mutex_lock(&mrec_ni->mrec_lock);
		err = ntfs_write_simple_iomap_begin_non_resident(inode, offset,
								 length, iomap);
		if (lock)
			filemap_invalidate_unlock(inode->i_mapping);
		return err;
	}

	mutex_lock(&mrec_ni->mrec_lock);
	return ntfs_write_da_iomap_begin_non_resident(inode, offset, length,
						      flags, iomap,
						      ntfs_iomap_flags);
}

static int __ntfs_write_iomap_begin(struct inode *inode, loff_t offset,
				    loff_t length, unsigned int flags,
				    struct iomap *iomap, int ntfs_iomap_flags)
{
	struct ntfs_inode *ni = NTFS_I(inode);

	if (NVolShutdown(ni->vol))
		return -EIO;

	if (NInoNonResident(ni))
		return ntfs_write_iomap_begin_non_resident(inode, offset, length,
				flags, iomap, ntfs_iomap_flags);

	if (ntfs_iomap_flags & NTFS_IOMAP_FLAGS_BEGIN) {
		/* Map the resident data later, in ->get_folio(). */
		if (offset >= ni->data_size)
			return -EIO;
		iomap->type = IOMAP_INLINE;
		iomap->offset = 0;
		iomap->length = ni->data_size;
		return 0;
	}
	return ntfs_map_resident_data_for_write(inode, iomap);
}

static int ntfs_write_iomap_begin(struct inode *inode, loff_t offset,
				  loff_t length, unsigned int flags,
				  struct iomap *iomap, struct iomap *srcmap)
{
	return __ntfs_write_iomap_begin(inode, offset, length, flags, iomap,
			NTFS_IOMAP_FLAGS_BEGIN);
}

static void ntfs_write_delalloc_punch(struct inode *inode, loff_t offset,
				      loff_t length, struct iomap *iomap)
{
	struct ntfs_inode *ni = NTFS_I(inode);
	struct ntfs_inode *mrec_ni = ntfs_inode_is_named_stream(ni) ?
			ntfs_base_inode(ni) : ni;
	struct ntfs_volume *vol = ni->vol;
	/* Clusters that still hold some dirty data stay delalloc. */
	loff_t start = round_up(offset, vol->cluster_size);
	loff_t end = round_down(offset + length, vol->cluster_size);

	if (start >= end)
		return;

	mutex_lock(&mrec_ni->mrec_lock);
	down_write(&ni->runlist.lock);
	ntfs_attr_punch_delalloc(ni, ntfs_bytes_to_cluster(vol, start),
				 ntfs_bytes_to_cluster(vol, end - start));
	up_write(&ni->runlist.lock);
	mutex_unlock(&mrec_ni->mrec_lock);
}

/*
 * A buffered write that failed or came up short leaves delalloc clusters that
 * no dirty folio covers.  Writeback never allocates them, so punch them out.
 */
static void __ntfs_write_delalloc_release(struct inode *inode, loff_t pos,
					  loff_t length, ssize_t written,
					  unsigned int flags,
					  struct iomap *iomap)
{
	struct ntfs_volume *vol = NTFS_I(inode)->vol;
	loff_t start_byte, end_byte;

	/*
	 * Delalloc is reserved per cluster, which can be larger than the
	 * block size iomap_last_written_block() would round to.
	 */
	if (written)
		start_byte = round_up(pos + written, vol->cluster_size);
	else
		start_byte = round_down(pos, vol->cluster_size);
	end_byte = round_up(pos + length, vol->cluster_size);
	if (start_byte >= end_byte)
		return;

	iomap_write_delalloc_release(inode, start_byte, end_byte, flags, iomap,
				     ntfs_write_delalloc_punch);
}

/* True if the cluster at byte @pos is still a delalloc run. */
static bool ntfs_pos_is_delalloc(struct inode *inode, loff_t pos)
{
	struct ntfs_inode *ni = NTFS_I(inode);
	s64 vcn = ntfs_bytes_to_cluster(ni->vol, pos);
	struct runlist_element *rl;
	s64 lcn;

	down_read(&ni->runlist.lock);
	rl = __ntfs_attr_find_vcn_nolock(&ni->runlist, vcn);
	lcn = IS_ERR(rl) ? LCN_EINVAL : ntfs_rl_vcn_to_lcn(rl, vcn);
	up_read(&ni->runlist.lock);
	return lcn == LCN_DELALLOC;
}

/*
 * Make writeback write all of [start, end), the rest of a cluster that was a
 * hole and that a short buffered write filled only in part.  While the
 * cluster is still delalloc, nothing but the write and its zeroing of the
 * cluster's edges has put data there (a write fault would have allocated
 * it), so zero the range: iomap_zero_range() dirties just the blocks it
 * zeroes.  Once a write fault or writeback has allocated the cluster, what
 * an mmap write put there since may be on the disk only, and zeroing would
 * overwrite it: then the blocks of the range in folios in the page cache are
 * marked dirty as they are.  Either way the other clean blocks of a folio
 * stay clean: they may be holes, or delalloc clusters the write did not
 * reach, which the caller punches out.  The caller holds the invalidate lock.
 */
static int ntfs_dirty_cluster_tail(struct inode *inode, loff_t start,
				   loff_t end)
{
	struct folio *folio;
	loff_t next;

	lockdep_assert_held_write(&inode->i_mapping->invalidate_lock);
	/* [start, end) is part of a single cluster */
	if (ntfs_pos_is_delalloc(inode, start))
		return ntfs_zero_range_unkillable(inode, start, end - start);

	for (; start < end; start = next) {
		folio = filemap_lock_folio(inode->i_mapping,
					   start >> PAGE_SHIFT);
		if (IS_ERR(folio)) {
			next = min_t(u64, round_up((u64)start + 1, PAGE_SIZE),
				     end);
			continue;
		}
		next = min_t(u64, folio_pos(folio) + folio_size(folio), end);
		if (folio_test_uptodate(folio))
			iomap_dirty_folio_range(folio,
						offset_in_folio(folio, start),
						next - start);
		folio_unlock(folio);
		folio_put(folio);
	}
	return 0;
}

static void ntfs_write_delalloc_release(struct inode *inode, loff_t pos,
					loff_t length, ssize_t written,
					unsigned int flags, struct iomap *iomap)
{
	struct ntfs_volume *vol = NTFS_I(inode)->vol;
	loff_t stop = pos + written;

	filemap_invalidate_lock(inode->i_mapping);
	/*
	 * A copy that stopped inside a cluster which was a hole leaves the
	 * rest of that cluster neither written nor zeroed, but writeback
	 * allocates the whole cluster and writes only the dirty blocks, so
	 * the old contents of the cluster would show through.
	 */
	if (written && iomap->flags & NTFS_IOMAP_F_WAS_HOLE) {
		loff_t start = pos + written;
		loff_t end = min_t(loff_t, round_up(start, vol->cluster_size),
				   i_size_read(inode));
		int err = 0;

		if (end > start)
			err = ntfs_dirty_cluster_tail(inode, start, end);
		if (err) {
			ntfs_error(vol->sb,
				   "Failed to zero [%lld, %lld) of inode 0x%llx after a short write: %d",
				   start, end, NTFS_I(inode)->mft_no, err);
			NVolSetErrors(vol);
			ntfs_set_partial(NTFS_I(inode), start);
			/* the write returns the bytes copied; let fsync() see it */
			mapping_set_error(inode->i_mapping, err);
		}
	}
	__ntfs_write_delalloc_release(inode, pos, length, written, flags,
				      iomap);
	/*
	 * A copy that stopped before the first byte of a cluster can still
	 * have dirtied the folio there: iomap does so when the source page
	 * went away after it was faulted in.  The cluster then stays delalloc
	 * with only that folio dirty.
	 */
	if (vol->cluster_size > PAGE_SIZE &&
	    !(stop & vol->cluster_size_mask) &&
	    ntfs_pos_is_delalloc(inode, stop))
		ntfs_set_partial(NTFS_I(inode), stop + 1);
	filemap_invalidate_unlock(inode->i_mapping);
}

/*
 * ->iomap_end of a buffered write.  A resident write maps its record in
 * ->get_folio() and drops mrec_lock in ->put_folio(), so there is nothing
 * to unlock here.
 */
static int ntfs_buffered_write_iomap_end(struct inode *inode, loff_t pos,
					 loff_t length, ssize_t written,
					 unsigned int flags, struct iomap *iomap)
{
	if (iomap->type == IOMAP_DELALLOC && iomap->flags & IOMAP_F_NEW &&
	    !(flags & IOMAP_FAULT) && written < length)
		ntfs_write_delalloc_release(inode, pos, length, written, flags,
					    iomap);
	return written;
}

static int ntfs_write_iomap_end(struct inode *inode, loff_t pos, loff_t length,
				ssize_t written, unsigned int flags,
				struct iomap *iomap)
{
	if (iomap->type == IOMAP_INLINE) {
		struct ntfs_inode *base_ni = ntfs_base_inode(NTFS_I(inode));

		mutex_unlock(&base_ni->mrec_lock);
	}
	return written;
}

static DEFINE_IOMAP_ITER_NEXT_END(ntfs_write_iomap_next, ntfs_write_iomap_begin,
		ntfs_buffered_write_iomap_end);

ssize_t ntfs_file_buffered_write(struct kiocb *iocb, struct iov_iter *from)
{
	const struct iomap_write_ops *ops = &ntfs_iomap_copy_ops;
	struct inode *inode = file_inode(iocb->ki_filp);

	/* The inode lock serializes changes to residency. */
	if (!NInoNonResident(NTFS_I(inode)))
		ops = &ntfs_resident_write_ops;
	return iomap_file_buffered_write(iocb, from, ntfs_write_iomap_next, ops,
					 NULL);
}

static int ntfs_page_mkwrite_iomap_begin(struct inode *inode, loff_t offset,
				  loff_t length, unsigned int flags,
				  struct iomap *iomap, struct iomap *srcmap)
{
	return __ntfs_write_iomap_begin(inode, offset, length, flags, iomap,
			NTFS_IOMAP_FLAGS_MKWRITE);
}

DEFINE_IOMAP_ITER_NEXT_END(ntfs_page_mkwrite_iomap_next,
		ntfs_page_mkwrite_iomap_begin, ntfs_write_iomap_end);

static int ntfs_dio_iomap_begin(struct inode *inode, loff_t offset,
				  loff_t length, unsigned int flags,
				  struct iomap *iomap, struct iomap *srcmap)
{
	return __ntfs_write_iomap_begin(inode, offset, length, flags, iomap,
			NTFS_IOMAP_FLAGS_DIO);
}

DEFINE_IOMAP_ITER_NEXT_END(ntfs_dio_iomap_next, ntfs_dio_iomap_begin,
		ntfs_write_iomap_end);

static ssize_t ntfs_writeback_range(struct iomap_writepage_ctx *wpc,
		struct folio *folio, u64 offset, unsigned int len, u64 end_pos)
{
	if (offset < wpc->iomap.offset ||
	    offset >= wpc->iomap.offset + wpc->iomap.length) {
		int error;

		error = __ntfs_write_iomap_begin(wpc->inode, offset,
				NTFS_I(wpc->inode)->allocated_size - offset,
				IOMAP_WRITE, &wpc->iomap,
				NTFS_IOMAP_FLAGS_WRITEBACK);
		if (error)
			return error;
	}

	return iomap_add_to_ioend(wpc, folio, offset, end_pos, len);
}

const struct iomap_writeback_ops ntfs_writeback_ops = {
	.writeback_range	= ntfs_writeback_range,
	.writeback_submit	= iomap_ioend_writeback_submit,
};
