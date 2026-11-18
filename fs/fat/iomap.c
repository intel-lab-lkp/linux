// SPDX-License-Identifier: GPL-2.0-only
/*
 * FAT iomap support
 *
 * Copyright (C) 2026 Matheus Alves de Almeida
 */

#include <linux/highmem.h>
#include <linux/pagemap.h>

#include "fat.h"

static int __fat_iomap_begin(struct inode *inode, loff_t offset, loff_t length,
			     unsigned int flags, struct iomap *iomap)
{
	struct super_block *sb = inode->i_sb;
	struct msdos_sb_info *sbi = MSDOS_SB(sb);
	int start_cluster, end_cluster, nr_cluster, ret;
	loff_t curr_size = i_size_read(inode);
	loff_t aligned_offset;

	iomap->flags = 0;
	start_cluster = offset >> sbi->cluster_bits;
	aligned_offset = (u64)start_cluster << sbi->cluster_bits;

	/*
	 * Return IOMAP_HOLE if we are beyond any kind of disk allocation, or
	 * past EOF unless writing or reporting.
	 */
	if (inode_get_bytes(inode) <= offset ||
	    (curr_size <= aligned_offset &&
	     !(flags & (IOMAP_WRITE | IOMAP_REPORT)))) {
		iomap->addr = IOMAP_NULL_ADDR;
		iomap->offset = offset;
		iomap->length = length;
		iomap->type = IOMAP_HOLE;
		return 0;
	}

	/* Keep the same behavior of syncing metadata on direct writes */
	if (flags & IOMAP_WRITE)
		iomap->flags |= IOMAP_F_DIRTY;

	/*
	 * We need to separate normal data clusters and
	 * uninitialized FALLOC_FL_KEEP_SIZE clusters.
	 */
	if (curr_size <= aligned_offset) {
		iomap->type = IOMAP_UNWRITTEN;
		length = min(offset - aligned_offset + length,
			     inode_get_bytes(inode) - aligned_offset);
	} else {
		iomap->type = IOMAP_MAPPED;
		length = min(offset - aligned_offset + length,
			     curr_size - aligned_offset);
	}

	end_cluster = (aligned_offset + length - 1) >> sbi->cluster_bits;
	nr_cluster = end_cluster - start_cluster + 1;
	ret = fat_get_cont_clusters(inode, start_cluster, &nr_cluster);
	if (ret < 0)
		return ret;

	iomap->addr = (u64)fat_clus_to_blknr(sbi, ret) << sb->s_blocksize_bits;
	iomap->offset = aligned_offset;
	iomap->length = (u64)nr_cluster << sbi->cluster_bits;
	iomap->flags |= IOMAP_F_MERGED;
	iomap->bdev = sb->s_bdev;

	return 0;
}

static int fat_iomap_begin(struct inode *inode, loff_t offset,
			   loff_t length, unsigned int flags,
			   struct iomap *iomap, struct iomap *srcmap)
{
	return __fat_iomap_begin(inode, offset, length, flags, iomap);
}

DEFINE_IOMAP_ITER_NEXT(fat_iomap_next, fat_iomap_begin);

static int fat_iomap_end_write(struct inode *inode, loff_t offset,
			       loff_t length, ssize_t written,
			       unsigned int flags, struct iomap *iomap)
{
	struct msdos_inode_info *mi = MSDOS_I(inode);

	if (written > 0) {
		mi->mmu_private = max(mi->mmu_private, offset + written);
		if (!(mi->i_attrs & ATTR_ARCH)) {
			mi->i_attrs |= ATTR_ARCH;
			mark_inode_dirty(inode);
		}
	}

	if (iomap->flags & IOMAP_F_SIZE_CHANGED)
		mark_inode_dirty(inode);

	return 0;
}

static int fat_iomap_begin_write(struct inode *inode, loff_t offset,
				 loff_t length, unsigned int flags,
				 struct iomap *iomap, struct iomap *srcmap)
{
	loff_t curr_size = i_size_read(inode);
	loff_t old_alloc = inode_get_bytes(inode);
	int err;

	/* Only support extending writes that start at EOF */
	if (WARN_ONCE(offset > curr_size, "Write starting past EOF"))
		return -EOPNOTSUPP;

	if (offset == curr_size) {
		/*
		 * TODO: allocate multiple blocks while allowing
		 * short writes
		 */
		err = fat_preallocate(inode, offset + 1);
		if (err)
			goto err_truncate;
	}

	err = __fat_iomap_begin(inode, offset, length, flags, iomap);
	if (err)
		goto err_truncate;

	return 0;
err_truncate:
	if (err != -ENOSPC || inode_get_bytes(inode) > old_alloc)
		fat_truncate_blocks(inode, old_alloc);
	return err;
}

DEFINE_IOMAP_ITER_NEXT_END(fat_iomap_next_write, fat_iomap_begin_write,
			   fat_iomap_end_write);

static int fat_iomap_begin_bmap(struct inode *inode, loff_t offset,
				loff_t length, unsigned int flags,
				struct iomap *iomap, struct iomap *srcmap)
{
	int err;

	err = __fat_iomap_begin(inode, offset, length, flags, iomap);
	if (err)
		return err;
	/*
	 * iomap_bmap() only returns blocks in an IOMAP_MAPPED range.
	 * As the old ->bmap() returned KEEP_SIZE blocks, keep that behavior.
	 */
	if (iomap->type == IOMAP_UNWRITTEN)
		iomap->type = IOMAP_MAPPED;
	return 0;
}

DEFINE_IOMAP_ITER_NEXT(fat_iomap_next_bmap, fat_iomap_begin_bmap);

static int fat_dio_write_end_io(struct kiocb *iocb, ssize_t size, int error,
				unsigned int flags)
{
	struct inode *inode = file_inode(iocb->ki_filp);

	if (error)
		return error;

	if (size && i_size_read(inode) < iocb->ki_pos + size) {
		i_size_write(inode, iocb->ki_pos + size);
		mark_inode_dirty(inode);
	}

	return 0;
}

const struct iomap_dio_ops fat_iomap_write_dio_ops = {
	.end_io = fat_dio_write_end_io
};

static ssize_t fat_writeback_range(struct iomap_writepage_ctx *wpc,
				   struct folio *folio, u64 offset,
				   unsigned int len, u64 end_pos)
{
	if (offset < wpc->iomap.offset ||
	    offset >= wpc->iomap.offset + wpc->iomap.length) {
		int err;

		err = __fat_iomap_begin(wpc->inode, offset, len, 0,
					&wpc->iomap);
		if (err)
			return err;
	}

	return iomap_add_to_ioend(wpc, folio, offset, end_pos, len);
}

const struct iomap_writeback_ops fat_writeback_ops = {
	.writeback_range = fat_writeback_range,
	.writeback_submit = iomap_ioend_writeback_submit,
};
