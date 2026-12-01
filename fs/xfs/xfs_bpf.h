/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2025 Western Digital Corporation or its affiliates.
 */
#ifndef __XFS_BPF_H__
#define __XFS_BPF_H__

#include <linux/fs.h>

struct xfs_mount;

#ifdef CONFIG_FS_DP_BPF
void xfs_bpf_file_open(
	struct inode *inode,
	struct file *file);
int xfs_ioc_set_dp_ops(struct file *filp, void __user *arg);
int xfs_ioc_get_dp_ops(struct file *filp, void __user *arg);
void xfs_bpf_unmount(struct xfs_mount *mp);
#else
static inline void xfs_bpf_file_open(struct inode *inode, struct file *file) { }
static inline int xfs_ioc_set_dp_ops(struct file *filp, void __user *arg)
{
	return -EOPNOTSUPP;
}
static inline int xfs_ioc_get_dp_ops(struct file *filp, void __user *arg)
{
	return -EOPNOTSUPP;
}
static inline void xfs_bpf_unmount(struct xfs_mount *mp) { }
#endif

#endif /* __XFS_BPF_H__ */
