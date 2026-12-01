// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2025 Western Digital Corporation or its affiliates.
 */

#include <linux/capability.h>
#include <linux/fs.h>
#include <linux/fileattr.h>
#include <linux/fs_dp.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include "xfs_platform.h"
#include "xfs_shared.h"
#include "xfs_format.h"
#include "xfs_trans_resv.h"
#include "xfs_mount.h"
#include "xfs_inode.h"
#include "xfs_ioctl.h"
#include "xfs_bpf.h"

/* Protect xfs_mount->m_dp_ops. */
static DEFINE_MUTEX(xfs_dp_set_lock);

/* Make @mp use @ops, whose reference it takes over, or no ops if NULL. */
static void
xfs_dp_ops_set(
	struct xfs_mount	*mp,
	struct fs_dp_ops	*ops)
{
	struct fs_dp_ops *old;

	mutex_lock(&xfs_dp_set_lock);
	old = rcu_replace_pointer(mp->m_dp_ops, ops, lockdep_is_held(&xfs_dp_set_lock));
	mutex_unlock(&xfs_dp_set_lock);
	if (old) {
		/* Synchronize with xfs_bpf_file_open(). */
		synchronize_rcu();
		fs_dp_ops_put(old);
	}
}

/* Make @mp use @ops for files of @projid, taking over its reference. */
static int
xfs_dp_ops_set_projid(
	struct xfs_mount	*mp,
	prid_t			projid,
	struct fs_dp_ops	*ops)
{
	struct fs_dp_ops	*old;

	mutex_lock(&xfs_dp_set_lock);
	if (ops)
		old = xa_store(&mp->m_dp_ops_by_projid, projid, ops, GFP_KERNEL);
	else
		old = xa_erase(&mp->m_dp_ops_by_projid, projid);
	mutex_unlock(&xfs_dp_set_lock);

	if (xa_is_err(old)) {
		if (ops)
			fs_dp_ops_put(ops);
		return xa_err(old);
	}
	if (old) {
		/* Synchronize with xfs_bpf_file_open(). */
		synchronize_rcu();
		fs_dp_ops_put(old);
	}
	return 0;
}

void
xfs_bpf_file_open(
	struct inode	*inode,
	struct file	*file)
{
	struct xfs_mount	*mp = XFS_M(inode->i_sb);
	struct fs_dp_file_open_res res = {
		.i_write_hint	= READ_ONCE(inode->i_write_hint),
	};
	struct file_kattr	fa = {};
	struct fs_dp_ops	*ops;
	struct dentry		*parent;
	unsigned long		parent_ino;

	if (!(file->f_mode & FMODE_WRITE))
		return;
	if (!rcu_access_pointer(mp->m_dp_ops) && xa_empty(&mp->m_dp_ops_by_projid))
		return;

	xfs_fileattr_get(file->f_path.dentry, &fa);

	parent = dget_parent(file->f_path.dentry);
	parent_ino = d_inode(parent)->i_ino;
	dput(parent);

	rcu_read_lock();
	/* A per-project-ID policy overrides the mount-wide one. */
	ops = xa_load(&mp->m_dp_ops_by_projid, fa.fsx_projid);
	if (!ops)
		ops = rcu_dereference(mp->m_dp_ops);
	if (ops)
		ops->file_open(file, parent_ino, &fa, &res);
	rcu_read_unlock();

	if (res.i_write_hint >= WRITE_LIFE_HINT_NR)
		return;
	WRITE_ONCE(inode->i_write_hint, res.i_write_hint);
}

int
xfs_ioc_set_dp_ops(
	struct file		*filp,
	void __user		*arg)
{
	struct xfs_mount	*mp = XFS_M(file_inode(filp)->i_sb);
	struct xfs_dp_ops_name	dn;
	struct fs_dp_ops	*ops = NULL;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (copy_from_user(&dn, arg, sizeof(dn)))
		return -EFAULT;
	if ((dn.flags & ~XFS_DP_OPS_F_PROJID) ||
	    memchr_inv(dn.pad, 0, sizeof(dn.pad)) ||
	    !memchr(dn.name, 0, sizeof(dn.name)))
		return -EINVAL;
	/*
	 * Binding to the whole file system is only allowed via its root
	 * directory. A per-project-ID binding uses the file's own project ID,
	 * so any file of the file system will do.
	 */
	if (!(dn.flags & XFS_DP_OPS_F_PROJID) &&
	    filp->f_path.dentry != mp->m_super->s_root)
		return -EINVAL;

	if (dn.name[0]) {
		ops = fs_dp_ops_get(dn.name);
		if (!ops)
			return -ENOENT;
	}
	if (dn.flags & XFS_DP_OPS_F_PROJID)
		return xfs_dp_ops_set_projid(mp,
				XFS_I(file_inode(filp))->i_projid, ops);
	xfs_dp_ops_set(mp, ops);
	return 0;
}

int
xfs_ioc_get_dp_ops(
	struct file		*filp,
	void __user		*arg)
{
	struct xfs_mount	*mp = XFS_M(file_inode(filp)->i_sb);
	struct xfs_dp_ops_name	dn;
	struct fs_dp_ops	*ops;

	if (copy_from_user(&dn, arg, sizeof(dn)))
		return -EFAULT;
	if ((dn.flags & ~XFS_DP_OPS_F_PROJID) ||
	    memchr_inv(dn.pad, 0, sizeof(dn.pad)))
		return -EINVAL;
	/* The whole file system, via its root directory, unless F_PROJID. */
	if (!(dn.flags & XFS_DP_OPS_F_PROJID) &&
	    filp->f_path.dentry != mp->m_super->s_root)
		return -EINVAL;

	memset(dn.name, 0, sizeof(dn.name));
	rcu_read_lock();
	if (dn.flags & XFS_DP_OPS_F_PROJID)
		ops = xa_load(&mp->m_dp_ops_by_projid,
			      XFS_I(file_inode(filp))->i_projid);
	else
		ops = rcu_dereference(mp->m_dp_ops);
	if (ops)
		strscpy(dn.name, ops->name);
	rcu_read_unlock();

	if (copy_to_user(arg, &dn, sizeof(dn)))
		return -EFAULT;
	return 0;
}

/* Stop using the data placement ops when unmounting. */
void
xfs_bpf_unmount(
	struct xfs_mount	*mp)
{
	struct fs_dp_ops	*ops;
	unsigned long		projid;

	xfs_dp_ops_set(mp, NULL);

	xa_for_each(&mp->m_dp_ops_by_projid, projid, ops)
		fs_dp_ops_put(ops);
	xa_destroy(&mp->m_dp_ops_by_projid);
}
