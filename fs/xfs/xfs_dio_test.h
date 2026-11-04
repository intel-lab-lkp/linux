/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __XFS_DIO_TEST_H__
#define __XFS_DIO_TEST_H__

struct inode;
struct dentry;

enum xfs_dio_test_event {
	XFS_DIO_TEST_BATCH_LEADER,
	XFS_DIO_TEST_BATCH_FOLLOWER,
	XFS_DIO_TEST_BATCH_COLLECT,
	XFS_DIO_TEST_BATCH_ZERO,
	XFS_DIO_TEST_WAIT_UNLOCKED,
	XFS_DIO_TEST_WRITE_CHECKS,
	XFS_DIO_TEST_WRITE_ADMIT,
	XFS_DIO_TEST_WRITE_REJECT,
	XFS_DIO_TEST_UNALIGNED_RECHECK,
	XFS_DIO_TEST_REMAP_ACTIVE,
	XFS_DIO_TEST_REMAP_UPGRADE,
	XFS_DIO_TEST_NR_EVENTS,
};

#ifdef CONFIG_XFS_DIO_TEST
void xfs_dio_test_init(struct dentry *parent);
void xfs_dio_test_event(struct inode *inode, enum xfs_dio_test_event event,
		unsigned long value);
#else
static inline void xfs_dio_test_init(struct dentry *parent) { }
static inline void xfs_dio_test_event(struct inode *inode,
		enum xfs_dio_test_event event, unsigned long value) { }
#endif
#endif
