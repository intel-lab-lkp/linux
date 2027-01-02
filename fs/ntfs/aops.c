// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * NTFS kernel address space operations and page cache handling.
 *
 * Copyright (c) 2001-2014 Anton Altaparmakov and Tuxera Inc.
 * Copyright (c) 2002 Richard Russon
 * Copyright (c) 2025 LG Electronics Co., Ltd.
 */

#include <linux/sched/mm.h>
#include <linux/swap.h>
#include <linux/writeback.h>

#include "attrib.h"
#include "mft.h"
#include "ntfs.h"
#include "debug.h"
#include "iomap.h"

static void ntfs_iomap_read_end_io(struct bio *bio)
{
	int error = blk_status_to_errno(bio->bi_status);
	struct folio_iter iter;

	bio_for_each_folio_all(iter, bio) {
		struct folio *folio = iter.folio;
		struct ntfs_inode *ni = NTFS_I(folio->mapping->host);
		s64 init_size;
		loff_t pos = folio_pos(folio);

		init_size = ni->initialized_size;
		if (pos + iter.offset < init_size &&
		    pos + iter.offset + iter.length > init_size)
			folio_zero_segment(folio, offset_in_folio(folio, init_size),
					   iter.offset + iter.length);

		iomap_finish_folio_read(folio, iter.offset, iter.length, error);
	}
	bio_put(bio);
}

static void ntfs_iomap_bio_submit_read(const struct iomap_iter *iter,
		struct iomap_read_folio_ctx *ctx)
{
	iomap_bio_submit_read_endio(iter, ctx, ntfs_iomap_read_end_io);
}

static const struct iomap_read_ops ntfs_iomap_bio_read_ops = {
	.read_folio_range	= iomap_bio_read_folio_range,
	.submit_read		= ntfs_iomap_bio_submit_read,
};

/*
 * ntfs_read_folio - Read data for a folio from the device
 * @file:	open file to which the folio @folio belongs or NULL
 * @folio:	page cache folio to fill with data
 *
 * This function handles reading data into the page cache. It first checks
 * for specific ntfs attribute type like encryption and compression.
 *
 * - If the attribute is encrypted, access is denied (-EACCES) because
 *   decryption is not supported in this path.
 * - If the attribute is non-resident and compressed, the read operation is
 *   delegated to ntfs_read_compressed_block().
 * - For normal resident or non-resident attribute, it utilizes the generic
 *   iomap infrastructure via iomap_bio_read_folio() to perform the I/O.
 *
 * Return: 0 on success, or -errno on error.
 */
static int ntfs_read_folio(struct file *file, struct folio *folio)
{
	struct ntfs_inode *ni = NTFS_I(folio->mapping->host);
	struct iomap_read_folio_ctx ctx = {
		.cur_folio = folio,
		.ops = &ntfs_iomap_bio_read_ops,
	};

	/*
	 * Only $DATA attributes can be encrypted and only unnamed $DATA
	 * attributes can be compressed.  Index root can have the flags set but
	 * this means to create compressed/encrypted files, not that the
	 * attribute is compressed/encrypted.  Note we need to check for
	 * AT_INDEX_ALLOCATION since this is the type of both directory and
	 * index inodes.
	 */
	if (ni->type != AT_INDEX_ALLOCATION) {
		/*
		 * EFS-encrypted files are not supported.
		 * (decryption/encryption is not implemented yet)
		 */
		if (NInoEncrypted(ni)) {
			folio_unlock(folio);
			return -EOPNOTSUPP;
		}
		if (NInoWofCompressed(ni)) {
#ifdef CONFIG_NTFS_FS_WOF_COMPRESSION
			return ntfs_read_wof_compressed_block(folio);
#else
			folio_unlock(folio);
			return -EOPNOTSUPP;
#endif
		}
		/* Compressed data streams are handled in compress.c. */
		if (NInoNonResident(ni) && NInoCompressed(ni))
			return ntfs_read_compressed_block(folio);
	}

	iomap_read_folio(ntfs_read_iomap_next, &ctx, NULL);
	return 0;
}

/*
 * ntfs_bmap - map logical file block to physical device block
 * @mapping:	address space mapping to which the block to be mapped belongs
 * @block:	logical block to map to its physical device block
 *
 * For regular, non-resident files (i.e. not compressed and not encrypted), map
 * the logical @block belonging to the file described by the address space
 * mapping @mapping to its physical device block.
 *
 * The size of the block is equal to the @s_blocksize field of the super block
 * of the mounted file system which is guaranteed to be smaller than or equal
 * to the cluster size thus the block is guaranteed to fit entirely inside the
 * cluster which means we do not need to care how many contiguous bytes are
 * available after the beginning of the block.
 *
 * Return the physical device block if the mapping succeeded or 0 if the block
 * is sparse or there was an error.
 *
 * Note: This is a problem if someone tries to run bmap() on $Boot system file
 * as that really is in block zero but there is nothing we can do.  bmap() is
 * just broken in that respect (just like it cannot distinguish sparse from
 * not available or error).
 */
static sector_t ntfs_bmap(struct address_space *mapping, sector_t block)
{
	s64 ofs, size;
	loff_t i_size;
	s64 lcn;
	unsigned long blocksize, flags;
	struct ntfs_inode *ni = NTFS_I(mapping->host);
	struct ntfs_volume *vol = ni->vol;
	unsigned int delta;
	unsigned char blocksize_bits;

	ntfs_debug("Entering for mft_no 0x%llx, logical block 0x%llx.",
			ni->mft_no, (unsigned long long)block);
	if (ni->type != AT_DATA || !NInoNonResident(ni) || NInoEncrypted(ni) ||
	    NInoWofCompressed(ni) || NInoMstProtected(ni)) {
		ntfs_error(vol->sb, "BMAP does not make sense for %s attributes, returning 0.",
				(ni->type != AT_DATA) ? "non-data" :
				(!NInoNonResident(ni) ? "resident" :
				(NInoWofCompressed(ni) ? "WOF-compressed" :
				"encrypted")));
		return 0;
	}
	/* None of these can happen. */
	blocksize = vol->sb->s_blocksize;
	blocksize_bits = vol->sb->s_blocksize_bits;
	ofs = (s64)block << blocksize_bits;
	read_lock_irqsave(&ni->size_lock, flags);
	size = ni->initialized_size;
	i_size = i_size_read(VFS_I(ni));
	read_unlock_irqrestore(&ni->size_lock, flags);
	/*
	 * If the offset is outside the initialized size or the block straddles
	 * the initialized size then pretend it is a hole unless the
	 * initialized size equals the file size.
	 */
	if (unlikely(ofs >= size || (ofs + blocksize > size && size < i_size)))
		goto hole;
	down_read(&ni->runlist.lock);
	lcn = ntfs_attr_vcn_to_lcn_nolock(ni, ntfs_bytes_to_cluster(vol, ofs),
			false);
	up_read(&ni->runlist.lock);
	if (unlikely(lcn < LCN_HOLE)) {
		/*
		 * Step down to an integer to avoid gcc doing a long long
		 * comparision in the switch when we know @lcn is between
		 * LCN_HOLE and LCN_EIO (i.e. -1 to -5).
		 *
		 * Otherwise older gcc (at least on some architectures) will
		 * try to use __cmpdi2() which is of course not available in
		 * the kernel.
		 */
		switch ((int)lcn) {
		case LCN_ENOENT:
			/*
			 * If the offset is out of bounds then pretend it is a
			 * hole.
			 */
			goto hole;
		case LCN_ENOMEM:
			ntfs_error(vol->sb,
				"Not enough memory to complete mapping for inode 0x%llx. Returning 0.",
				ni->mft_no);
			break;
		default:
			ntfs_error(vol->sb,
				"Failed to complete mapping for inode 0x%llx.  Run chkdsk. Returning 0.",
				ni->mft_no);
			break;
		}
		return 0;
	}
	if (lcn < 0) {
		/* It is a hole. */
hole:
		ntfs_debug("Done (returning hole).");
		return 0;
	}
	/*
	 * The block is really allocated and fullfils all our criteria.
	 * Convert the cluster to units of block size and return the result.
	 */
	delta = ofs & vol->cluster_size_mask;
	if (unlikely(sizeof(block) < sizeof(lcn))) {
		block = lcn = (ntfs_cluster_to_bytes(vol, lcn) + delta) >>
				blocksize_bits;
		/* If the block number was truncated return 0. */
		if (unlikely(block != lcn)) {
			ntfs_error(vol->sb,
				"Physical block 0x%llx is too large to be returned, returning 0.",
				(long long)lcn);
			return 0;
		}
	} else
		block = (ntfs_cluster_to_bytes(vol, lcn) + delta) >>
				blocksize_bits;
	ntfs_debug("Done (returning block 0x%llx).", (unsigned long long)lcn);
	return block;
}

static void ntfs_readahead(struct readahead_control *rac)
{
	struct address_space *mapping = rac->mapping;
	struct inode *inode = mapping->host;
	struct ntfs_inode *ni = NTFS_I(inode);
	struct iomap_read_folio_ctx ctx = {
		.ops = &ntfs_iomap_bio_read_ops,
		.rac = rac,
	};

	/*
	 * Resident files are not cached in the page cache, readahead is not
	 * implemented for compressed files, and ntfs_read_folio() refuses
	 * encrypted files because decryption is not implemented.
	 */
	if (!NInoNonResident(ni) || NInoEncrypted(ni) || NInoCompressed(ni) ||
	    NInoWofCompressed(ni))
		return;
	iomap_readahead(ntfs_read_iomap_next, &ctx, NULL);
}

/*
 * Write the mft records of @dir and wait, the base record last.  The index root
 * can be in an extent record.  Then it can reach the disk before the others.
 */
static int ntfs_write_split_records(struct ntfs_inode *dir)
{
	struct ntfs_inode *ni, *mft_ni = NTFS_I(dir->vol->mft_ino);
	struct mft_record *m;
	int i, err;

	down_read(&mft_ni->runlist.lock);
	mutex_lock(&dir->extent_lock);
	err = ntfs_get_block_mft_record(mft_ni, dir);
	for (i = 0; !err && i < dir->nr_extents; i++)
		err = ntfs_get_block_mft_record(mft_ni,
						dir->ext.extent_ntfs_inos[i]);
	up_read(&mft_ni->runlist.lock);
	/* The caller holds the mrec_lock of @dir, which covers its extents. */
	for (i = dir->nr_extents - 1; !err && i >= -1; i--) {
		ni = i < 0 ? dir : dir->ext.extent_ntfs_inos[i];
		/*
		 * A record that was never mapped is unchanged.  Reading it here
		 * would take the runlist.lock of $MFT inside extent_lock.
		 */
		if (i >= 0 && !ni->folio)
			continue;
		m = map_mft_record(ni);
		err = PTR_ERR_OR_ZERO(m);
		if (err)
			break;
		/* An earlier write can have failed, which leaves it clean. */
		NInoSetDirty(ni);
		err = write_mft_record(ni, m, 1);
		unmap_mft_record(ni);
	}
	mutex_unlock(&dir->extent_lock);
	return err;
}

/*
 * A split cuts an index block.  The way to the other half of its entries begins
 * in the mft record and can go on through other index blocks.  So after a split
 * write the record, then all dirty blocks, or these entries can be lost.  If
 * the record fails, the blocks must stay in memory.  mrec_lock keeps new splits
 * out meanwhile.  Readers need it too, so drop it to wait for the blocks.  A
 * block that the disk refuses is lost, as in any page cache write.
 */
static int ntfs_index_writepages(struct iomap_writepage_ctx *wpc)
{
	struct inode *vi = wpc->inode;
	struct writeback_control *wbc = wpc->wbc;
	struct ntfs_inode *dir = NTFS_I(vi)->ext.base_ntfs_ino;
	struct writeback_control all = {
		.sync_mode	= WB_SYNC_ALL,
		.nr_to_write	= LONG_MAX,
		.range_end	= LLONG_MAX,
	};
	u64 splits;
	errseq_t since = 0;
	int err;

	mutex_lock_nested(&dir->mrec_lock, NTFS_INODE_MUTEX_PARENT);
	splits = dir->index_splits;
	if (splits == dir->index_splits_done) {
		err = iomap_writepages(wpc);
		goto unlock;
	}
	/*
	 * Nothing to send.  Another pass sent it, and who needs it waits.  Or
	 * the disk refused it, which also leaves it clean: then the splits are
	 * not on disk.
	 */
	if (!mapping_tagged(vi->i_mapping, PAGECACHE_TAG_DIRTY)) {
		err = 0;
		goto unlock;
	}
	err = ntfs_write_split_records(dir);
	if (err) {
		/* The blocks stay dirty, so a retry after -ENOMEM has them. */
		if (err != -ENOMEM)
			NVolSetErrors(dir->vol);
		goto unlock;
	}
	/* Mark older errors as seen: only errors of this pass count here. */
	errseq_check_and_advance(&vi->i_mapping->wb_err, &since);
	wbc_attach_fdatawrite_inode(&all, vi);
	wpc->wbc = &all;
	err = iomap_writepages(wpc);
	wbc_detach_inode(&all);
	wbc->nr_to_write -= LONG_MAX - all.nr_to_write;
	mutex_unlock(&dir->mrec_lock);
	/* Others can clear the error flags that this returns, so ignore them. */
	filemap_fdatawait_keep_errors(vi->i_mapping);
	err = err ?: errseq_check_and_advance(&vi->i_mapping->wb_err, &since);
	mutex_lock_nested(&dir->mrec_lock, NTFS_INODE_MUTEX_PARENT);
	/* A split that came in meanwhile is not covered. */
	if (!err)
		dir->index_splits_done = max(dir->index_splits_done, splits);
	else
		NVolSetErrors(dir->vol);
unlock:
	mutex_unlock(&dir->mrec_lock);
	return err;
}

static int ntfs_writepages(struct address_space *mapping,
		struct writeback_control *wbc)
{
	struct inode *inode = mapping->host;
	struct ntfs_inode *ni = NTFS_I(inode);
	struct iomap_writepage_ctx wpc = {
		.inode		= mapping->host,
		.wbc		= wbc,
		.ops		= &ntfs_writeback_ops,
	};
	bool need_iput = false;
	int ret;

	ret = ntfs_emergency_state(ni->vol);
	if (ret)
		return ret;

	if (!NInoNonResident(ni))
		return 0;

	/*
	 * EFS-encrypted files are not supported.
	 * (decryption/encryption is not implemented yet)
	 */
	if (NInoEncrypted(ni)) {
		ntfs_debug("Encrypted I/O not supported");
		return -EOPNOTSUPP;
	}

	/*
	 * Prevent eviction in writeback to avoid deadlock in
	 * ntfs_drop_big_inode().
	 *
	 * Not for a $DATA attribute inode: it can be unhashed while under
	 * writeback, and then our iput() would evict it and wait for the
	 * writeback we are running.
	 */
	if (((ni->type == AT_DATA && !NInoAttr(ni)) ||
	     ni->type == AT_INDEX_ALLOCATION) &&
	    igrab(inode))
		need_iput = true;

	/* Without the reference the index is being freed: no order then. */
	if (ni->type == AT_INDEX_ALLOCATION && need_iput)
		ret = ntfs_index_writepages(&wpc);
	else
		ret = iomap_writepages(&wpc);

	if (need_iput)
		iput(inode);

	return ret;
}

static int ntfs_swap_activate(struct swap_info_struct *sis,
		struct file *swap_file, sector_t *span)
{
	if (NInoWofCompressed(NTFS_I(file_inode(swap_file))))
		return -EOPNOTSUPP;

	return iomap_swapfile_activate(sis, swap_file, span,
			ntfs_read_iomap_next);
}

static struct folio *__ntfs_read_metadata_folio(struct address_space *mapping,
						pgoff_t index)
{
	struct folio *folio;
	int err;

	folio = filemap_get_folio(mapping, index);
	if (!IS_ERR(folio)) {
		if (folio_test_uptodate(folio))
			goto out;
		folio_put(folio);
	}
repeat:
	folio = __filemap_get_folio(mapping, index, FGP_LOCK | FGP_CREAT,
				    mapping_gfp_mask(mapping));
	if (IS_ERR(folio))
		return folio;
	/* $MFT updates clear uptodate under the folio lock, so check it locked. */
	if (folio_test_uptodate(folio))
		goto unlock;

	/* ->read_folio() unlocks the folio when the read completes. */
	err = mapping->a_ops->read_folio(NULL, folio);
	if (err) {
		folio_put(folio);
		if (err == AOP_TRUNCATED_PAGE)
			goto repeat;
		return ERR_PTR(err);
	}
	folio_lock(folio);
	if (folio->mapping != mapping) {
		/* Truncated while the read was in flight. */
		folio_unlock(folio);
		folio_put(folio);
		goto repeat;
	}
	if (!folio_test_uptodate(folio)) {
		folio_unlock(folio);
		folio_put(folio);
		return ERR_PTR(-EIO);
	}
unlock:
	folio_unlock(folio);
out:
	folio_mark_accessed(folio);
	return folio;
}

/**
 * ntfs_read_metadata_folio - read a metadata folio, ignoring fatal signals
 * @mapping:	address space of the metadata inode or block device
 * @index:	page cache index to read
 *
 * Like read_mapping_folio(), but the wait for the read cannot be interrupted,
 * so a fatal signal cannot fail a metadata read in the middle of an update.
 * The caller must not hold the lock of the folio at @index.
 *
 * Return: the uptodate folio with a reference held, or an ERR_PTR().
 */
struct folio *ntfs_read_metadata_folio(struct address_space *mapping,
				       pgoff_t index)
{
	unsigned int nofs_flags;
	struct folio *folio;

	/*
	 * Callers can hold an mrec_lock. Reclaim takes one when it evicts an
	 * inode whose mft record is still dirty, so keep the allocations of
	 * the read out of the filesystem.
	 */
	nofs_flags = memalloc_nofs_save();
	folio = __ntfs_read_metadata_folio(mapping, index);
	memalloc_nofs_restore(nofs_flags);
	return folio;
}

const struct address_space_operations ntfs_aops = {
	.read_folio		= ntfs_read_folio,
	.readahead		= ntfs_readahead,
	.writepages		= ntfs_writepages,
	.dirty_folio		= iomap_dirty_folio,
	.bmap			= ntfs_bmap,
	.migrate_folio		= filemap_migrate_folio,
	.is_partially_uptodate	= iomap_is_partially_uptodate,
	.error_remove_folio	= generic_error_remove_folio,
	.release_folio		= iomap_release_folio,
	.invalidate_folio	= iomap_invalidate_folio,
	.swap_activate          = ntfs_swap_activate,
};

const struct address_space_operations ntfs_mft_aops = {
	.read_folio		= ntfs_read_folio,
	.readahead		= ntfs_readahead,
	.writepages		= ntfs_mft_writepages,
	.dirty_folio		= iomap_dirty_folio,
	.bmap			= ntfs_bmap,
	.migrate_folio		= filemap_migrate_folio,
	.is_partially_uptodate	= iomap_is_partially_uptodate,
	.error_remove_folio	= generic_error_remove_folio,
	.release_folio		= iomap_release_folio,
	.invalidate_folio	= iomap_invalidate_folio,
};
