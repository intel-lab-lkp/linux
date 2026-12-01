/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * Copyright (C) 2024 Unisoc Technologies Co., Ltd.
 */

#ifndef _UAPI_LINUX_EXFAT_H
#define _UAPI_LINUX_EXFAT_H
#include <linux/types.h>
#include <linux/ioctl.h>

/*
 * exfat-specific ioctl commands
 */

#define EXFAT_IOC_SHUTDOWN _IOR('X', 125, __u32)
#define EXFAT_IOC_MAGIC    0xEF
#define EXFAT_IOC_COMBINE  _IOW(EXFAT_IOC_MAGIC, 0x10, struct exfat_combine_args)

/*
 * Flags used by EXFAT_IOC_SHUTDOWN
 */

#define EXFAT_GOING_DOWN_DEFAULT	0x0	/* default with full sync */
#define EXFAT_GOING_DOWN_FULLSYNC	0x1     /* going down with full sync*/
#define EXFAT_GOING_DOWN_NOSYNC         0x2     /* going down */

/*
 * Argument for EXFAT_IOC_COMBINE.
 *
 * The ioctl is issued on the destination file.  The clusters of @src_fd
 * are appended to the destination without copying any data, and the
 * source is left as an empty file, so that only metadata is changed.
 * The caller unlinks the source afterwards if it is not needed; if the
 * name of the source has to keep referring to the same file until then,
 * the caller has to prevent concurrent renames.
 *
 * Clusters can only be appended at a cluster boundary, so the size of the
 * destination has to be a multiple of the cluster size, which stat(2)
 * reports in st_blksize, and the destination has to be written up to its
 * size, with no range left uninitialized by truncate(2) or fallocate(2).
 * Otherwise the call fails with EINVAL.  User space pads the destination
 * before the call with whatever its file format allows.
 *
 * An unlinked destination is refused (ENOENT); an unlinked source is
 * accepted.  An empty source leaves the destination unchanged.
 *
 * Errors are reported even when the device fails only after the
 * destination was updated.  The clusters may then already belong to the
 * destination, with the source empty, still to be written as empty, or
 * still referencing them as well; callers can tell from the sizes of the
 * two files.  When the device fails a write once the FAT or an entry was
 * changed, the two files may share clusters on disk: the volume is then
 * treated as after any other filesystem error (see the errors= mount
 * option, read-only by default), and stays marked dirty until fsck.exfat
 * has run.  Otherwise a failed call leaves both files unchanged.  If it
 * fails because data of either file could not be written back, that data
 * may be lost, as after a failed fsync(2); the error is reported once, and
 * a later call does not report it again.
 *
 * A crash during the call may leave both files referencing the appended
 * clusters, or the cluster chain of the destination linked to them while
 * its size does not cover them yet.  fsck.exfat resolves this without
 * losing data, but neither file may be truncated or removed before fsck
 * has run: that can free clusters the other file still uses.  On a volume
 * that was not cleanly unmounted, the call fails with EUCLEAN until
 * fsck.exfat has run.  After a crash, an empty source next to a
 * destination that already contains its data means that the call
 * completed and only the unlink is left.
 */
struct exfat_combine_args {
	__s32 src_fd;	/* file whose clusters are moved */
	__u32 flags;	/* must be zero */
};

#endif /* _UAPI_LINUX_EXFAT_H */
