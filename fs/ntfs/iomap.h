/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Copyright (c) 2025 LG Electronics Co., Ltd.
 */

#ifndef _LINUX_NTFS_IOMAP_H
#define _LINUX_NTFS_IOMAP_H

#include <linux/pagemap.h>
#include <linux/iomap.h>

#include "volume.h"
#include "inode.h"

DECLARE_IOMAP_ITER_NEXT(ntfs_read_iomap_next);
DECLARE_IOMAP_ITER_NEXT(ntfs_seek_iomap_next);
DECLARE_IOMAP_ITER_NEXT(ntfs_page_mkwrite_iomap_next);
DECLARE_IOMAP_ITER_NEXT(ntfs_dio_iomap_next);
extern const struct iomap_writeback_ops ntfs_writeback_ops;
extern const struct iomap_write_ops ntfs_iomap_folio_ops;
void ntfs_set_uncopied(struct ntfs_inode *ni, loff_t start, loff_t end);
void ntfs_set_partial(struct ntfs_inode *ni, loff_t end);
ssize_t ntfs_file_buffered_write(struct kiocb *iocb, struct iov_iter *from);
extern int ntfs_dio_zero_range(struct inode *inode, loff_t offset, loff_t length);
int ntfs_zero_range_unkillable(struct inode *inode, loff_t pos, loff_t len);
#endif /* _LINUX_NTFS_IOMAP_H */
