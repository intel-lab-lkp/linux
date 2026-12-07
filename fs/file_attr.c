// SPDX-License-Identifier: GPL-2.0
#include <linux/fs.h>
#include <linux/security.h>
#include <linux/fscrypt.h>
#include <linux/fsnotify.h>
#include <linux/fileattr.h>
#include <linux/export.h>
#include <linux/syscalls.h>
#include <linux/namei.h>

#include "internal.h"

/**
 * fileattr_fill_xflags - initialize fileattr with xflags
 * @fa:		fileattr pointer
 * @xflags:	FS_XFLAG_* flags
 *
 * Set ->fsx_xflags, ->fsx_valid and ->flags (translated xflags).
 */
void fileattr_fill_xflags(struct file_kattr *fa, u32 xflags)
{
	fa->fsx_valid = true;
	fa->fsx_xflags = xflags;
	if (fa->fsx_xflags & FS_XFLAG_IMMUTABLE)
		fa->flags |= FS_IMMUTABLE_FL;
	if (fa->fsx_xflags & FS_XFLAG_APPEND)
		fa->flags |= FS_APPEND_FL;
	if (fa->fsx_xflags & FS_XFLAG_SYNC)
		fa->flags |= FS_SYNC_FL;
	if (fa->fsx_xflags & FS_XFLAG_NOATIME)
		fa->flags |= FS_NOATIME_FL;
	if (fa->fsx_xflags & FS_XFLAG_NODUMP)
		fa->flags |= FS_NODUMP_FL;
	if (fa->fsx_xflags & FS_XFLAG_DAX)
		fa->flags |= FS_DAX_FL;
	if (fa->fsx_xflags & FS_XFLAG_PROJINHERIT)
		fa->flags |= FS_PROJINHERIT_FL;
	if (fa->fsx_xflags & FS_XFLAG_VERITY)
		fa->flags |= FS_VERITY_FL;
	if (fa->fsx_xflags & FS_XFLAG_CASEFOLD)
		fa->flags |= FS_CASEFOLD_FL;
	if (fa->fsx_xflags & FS_XFLAG_COMPR)
		fa->flags |= FS_COMPR_FL;
	if (fa->fsx_xflags & FS_XFLAG_ENCRYPT)
		fa->flags |= FS_ENCRYPT_FL;
}
EXPORT_SYMBOL(fileattr_fill_xflags);

/**
 * fileattr_fill_flags - initialize fileattr with flags
 * @fa:		fileattr pointer
 * @flags:	FS_*_FL flags
 *
 * Set ->flags, ->flags_valid and ->fsx_xflags (translated flags).
 */
void fileattr_fill_flags(struct file_kattr *fa, u32 flags)
{
	fa->flags_valid = true;
	fa->flags = flags;
	if (fa->flags & FS_SYNC_FL)
		fa->fsx_xflags |= FS_XFLAG_SYNC;
	if (fa->flags & FS_IMMUTABLE_FL)
		fa->fsx_xflags |= FS_XFLAG_IMMUTABLE;
	if (fa->flags & FS_APPEND_FL)
		fa->fsx_xflags |= FS_XFLAG_APPEND;
	if (fa->flags & FS_NODUMP_FL)
		fa->fsx_xflags |= FS_XFLAG_NODUMP;
	if (fa->flags & FS_NOATIME_FL)
		fa->fsx_xflags |= FS_XFLAG_NOATIME;
	if (fa->flags & FS_DAX_FL)
		fa->fsx_xflags |= FS_XFLAG_DAX;
	if (fa->flags & FS_PROJINHERIT_FL)
		fa->fsx_xflags |= FS_XFLAG_PROJINHERIT;
	if (fa->flags & FS_VERITY_FL)
		fa->fsx_xflags |= FS_XFLAG_VERITY;
	if (fa->flags & FS_CASEFOLD_FL)
		fa->fsx_xflags |= FS_XFLAG_CASEFOLD;
	if (fa->flags & FS_COMPR_FL)
		fa->fsx_xflags |= FS_XFLAG_COMPR;
	if (fa->flags & FS_ENCRYPT_FL)
		fa->fsx_xflags |= FS_XFLAG_ENCRYPT;
}
EXPORT_SYMBOL(fileattr_fill_flags);

static u32 flags_to_xflags(u32 flags)
{
	struct file_kattr tmp = {};

	fileattr_fill_flags(&tmp, flags);
	return tmp.fsx_xflags;
}

static u32 xflags_to_flags(u32 xflags)
{
	struct file_kattr tmp = {};

	fileattr_fill_xflags(&tmp, xflags);
	return tmp.flags;
}

/**
 * vfs_fileattr_get - retrieve miscellaneous file attributes
 * @dentry:	the object to retrieve from
 * @fa:		fileattr pointer
 *
 * Call i_op->fileattr_get() callback, if exists.
 *
 * Return: 0 on success, or a negative error on failure.
 */
int vfs_fileattr_get(struct dentry *dentry, struct file_kattr *fa)
{
	struct inode *inode = d_inode(dentry);
	int error;

	if (!inode->i_op->fileattr_get)
		return -ENOIOCTLCMD;

	error = security_inode_file_getattr(dentry, fa);
	if (error)
		return error;

	error = inode->i_op->fileattr_get(dentry, fa);
	if (error)
		return error;

	if (fa->has_masks) {
		fa->fsx_xflags_rw_mask &= FSX_FILEATTR_MASK;
		fa->fsx_xflags_ro_mask &= FSX_FILEATTR_MASK;
	}
	fa->fsx_xflags &= FSX_FILEATTR_MASK;

	return 0;
}
EXPORT_SYMBOL(vfs_fileattr_get);

static void fileattr_to_file_attr(const struct file_kattr *fa,
				  struct file_attr *fattr)
{
	memset(fattr, 0, sizeof(struct file_attr));
	/* Pass the masks to userspace if underlying fs uses them. */
	if (fa->has_masks) {
		fattr->fa_xflags_rw_mask = fa->fsx_xflags_rw_mask;
		fattr->fa_xflags_ro_mask = fa->fsx_xflags_ro_mask;
	}
	fattr->fa_xflags = fa->fsx_xflags;
	fattr->fa_extsize = fa->fsx_extsize;
	fattr->fa_nextents = fa->fsx_nextents;
	fattr->fa_projid = fa->fsx_projid;
	if (fa->fsx_projid)
		fattr->fa_xflags |= FS_XFLAG_PROJID;
	fattr->fa_cowextsize = fa->fsx_cowextsize;
}

/**
 * copy_fsxattr_to_user - copy fsxattr to userspace.
 * @fa:		fileattr pointer
 * @ufa:	fsxattr user pointer
 *
 * Return: 0 on success, or -EFAULT on failure.
 */
int copy_fsxattr_to_user(const struct file_kattr *fa, struct fsxattr __user *ufa)
{
	struct fsxattr xfa;
	__u32 mask = FSX_FSXATTR_MASK;

	memset(&xfa, 0, sizeof(xfa));
	xfa.fsx_xflags = fa->fsx_xflags & mask;
	xfa.fsx_extsize = fa->fsx_extsize;
	xfa.fsx_nextents = fa->fsx_nextents;
	xfa.fsx_projid = fa->fsx_projid;
	xfa.fsx_cowextsize = fa->fsx_cowextsize;

	if (copy_to_user(ufa, &xfa, sizeof(xfa)))
		return -EFAULT;

	return 0;
}
EXPORT_SYMBOL(copy_fsxattr_to_user);

static int file_attr_to_fileattr(const struct file_attr *fattr,
				 struct file_kattr *fa)
{
	bool use_masks = fa->use_masks && fa->has_masks;
	u64 mask = use_masks ? FSX_FILEATTR_MASK : FSX_FSXATTR_MASK;
	u64 rw_user_mask = fattr->fa_xflags_rw_mask;

	if (fattr->fa_xflags & ~mask)
		return -EINVAL;

	if (!use_masks) {
		fileattr_fill_xflags(fa, fattr->fa_xflags & ~FSX_RDONLY_MASK);
		fa->fsx_extsize = fattr->fa_extsize;
		fa->fsx_projid = fattr->fa_projid;
		fa->fsx_cowextsize = fattr->fa_cowextsize;
		return 0;
	}

	if (rw_user_mask & ~FSX_FILEATTR_MASK)
		return -EINVAL;

	/*
	 * Pass xflags clamped to the rw_mask, so the rest of the code can
	 * assume that if a flag is not in fsx_xflags, it isn't being changed.
	 */
	fileattr_fill_xflags(fa, fattr->fa_xflags & rw_user_mask);
	fa->fsx_xflags_rw_mask = rw_user_mask;

	/*
	 * For value attributes, clearing the xflag bit in fa_xflags while
	 * selecting it in rw_mask requires the field value to be 0, to prevent
	 * accidental resets.
	 */
	if (fa->fsx_xflags & FSX_EXTSIZE_MASK)
		fa->fsx_extsize = fattr->fa_extsize;
	else if ((rw_user_mask & FSX_EXTSIZE_MASK) && fattr->fa_extsize)
		return -EINVAL;
	else
		fa->fsx_extsize = 0;

	if (fa->fsx_xflags & FS_XFLAG_PROJID)
		fa->fsx_projid = fattr->fa_projid;
	else if ((rw_user_mask & FS_XFLAG_PROJID) && fattr->fa_projid)
		return -EINVAL;
	else
		fa->fsx_projid = 0;

	if (fa->fsx_xflags & FS_XFLAG_COWEXTSIZE)
		fa->fsx_cowextsize = fattr->fa_cowextsize;
	else if ((rw_user_mask & FS_XFLAG_COWEXTSIZE) && fattr->fa_cowextsize)
		return -EINVAL;
	else
		fa->fsx_cowextsize = 0;

	return 0;
}

static int copy_fsxattr_from_user(struct file_kattr *fa,
				  struct fsxattr __user *ufa)
{
	struct fsxattr xfa;
	__u32 mask = FSX_FSXATTR_MASK;

	if (copy_from_user(&xfa, ufa, sizeof(xfa)))
		return -EFAULT;

	if (xfa.fsx_xflags & ~mask)
		return -EOPNOTSUPP;

	fileattr_fill_xflags(fa, xfa.fsx_xflags & ~FSX_RDONLY_MASK);
	fa->fsx_extsize = xfa.fsx_extsize;
	fa->fsx_nextents = xfa.fsx_nextents;
	fa->fsx_projid = xfa.fsx_projid;
	fa->fsx_cowextsize = xfa.fsx_cowextsize;

	return 0;
}

/*
 * Preserve flag bits/xflags values already present on the inode that can't be
 * set by each ioctl, thus they wouldn't be preserved during each ioctl's RMW
 * cycle.
 */
static void fileattr_set_preserve(struct file_kattr *fa,
				  const struct file_kattr *old_ma)
{
	if (fa->flags_valid) {
		/* FS_IOC_SETFLAGS */
		fa->fsx_xflags |= old_ma->fsx_xflags & ~FSX_COMMON;
		fa->fsx_xflags &= FSX_FSXATTR_MASK;
		fa->fsx_extsize = old_ma->fsx_extsize;
		fa->fsx_nextents = old_ma->fsx_nextents;
		fa->fsx_projid = old_ma->fsx_projid;
		fa->fsx_cowextsize = old_ma->fsx_cowextsize;
	} else {
		/* FS_IOC_FSSETXATTR or file_setattr without masks */
		fa->flags |= old_ma->flags & ~FS_COMMON_FL;
	}
}

/*
 * Convert FSSETXATTR input format without masks, coming from userspace, to
 * input format with masks, for filesystems that already support masks.
 */
static int fileattr_set_to_masks(struct file_kattr *fa,
				 const struct file_kattr *old_ma)
{
	u32 changed = 0;
	u32 new_rw_mask = 0;
	u32 new_xflags = 0;

	if (fa->flags_valid) {
		/*
		 * Assume that if the filesystem supports masks it supports its
		 * writable FS_*_FL flags via FS_XFLAG_* and fsx_xflags_rw_mask.
		 */
		changed = fa->flags ^ old_ma->flags;
		if (changed & ~xflags_to_flags(old_ma->fsx_xflags_rw_mask))
			return -EOPNOTSUPP;

		changed = flags_to_xflags(changed);
	} else { /* if (fa->fsx_valid) */
		changed = fa->fsx_xflags ^ old_ma->fsx_xflags;
		changed &= FSX_FSXATTR_SET_MASK;
	}

	new_xflags = fa->fsx_xflags;

	new_rw_mask = changed;

	if (fa->fsx_valid) {
		if (fa->fsx_extsize != old_ma->fsx_extsize)
			new_rw_mask |= new_xflags & FSX_EXTSIZE_MASK;

		if (fa->fsx_projid != old_ma->fsx_projid) {
			new_rw_mask |= FS_XFLAG_PROJID;
			if (fa->fsx_projid)
				new_xflags |= FS_XFLAG_PROJID;
		}

		if ((new_xflags & FS_XFLAG_COWEXTSIZE) &&
		    fa->fsx_cowextsize != old_ma->fsx_cowextsize)
			new_rw_mask |= FS_XFLAG_COWEXTSIZE;
	}

	/* Make sure we're only setting the wanted bits. */
	new_xflags &= new_rw_mask;

	/* Mask aware filesystems shouldn't use fa->flags, but just to be sure. */
	fa->flags = xflags_to_flags(new_xflags);

	fa->fsx_xflags = new_xflags;
	fa->fsx_xflags_rw_mask = new_rw_mask;
	fa->has_masks = true;
	fa->use_masks = true;

	fa->fsx_valid = true;
	fa->flags_valid = false;

	return 0;
}

/*
 * Convert input format with masks, coming from userspace, to FSSETXATTR input
 * format without masks, for filesystems that don't support masks yet.
 */
static int fileattr_set_from_masks(struct file_kattr *fa,
				   const struct file_kattr *old_ma)
{
	u32 rw_user_mask = fa->fsx_xflags_rw_mask;
	u32 new_xflags = fa->fsx_xflags;
	u32 new_flags = 0;

	if (rw_user_mask & ~FSX_FSXATTR_SET_MASK)
		return -EOPNOTSUPP;

	/* Do RMW. */
	new_xflags |= old_ma->fsx_xflags & ~rw_user_mask;

	/* RMW filesystems only expect writable fsxattr xflags. */
	new_xflags &= FSX_FSXATTR_SET_MASK;

	new_flags = xflags_to_flags(new_xflags);
	new_flags |= old_ma->flags & ~FS_COMMON_FL;

	/* User didn't turn on any flag for extsize. */
	if (!(fa->fsx_xflags & FSX_EXTSIZE_MASK)) {
		if ((rw_user_mask & FSX_EXTSIZE_MASK) &&
		    !(new_xflags & FSX_EXTSIZE_MASK)) {
			/*
			 * If the user wants to clear one of them and neither
			 * is set after the RMW above, clear fsx_extsize.
			 */
			fa->fsx_extsize = 0;
		} else {
			/*
			 * If the user doesn't want to clear either of them OR
			 * the other flag is still set after RMW, preserve the
			 * old value.
			 */
			fa->fsx_extsize = old_ma->fsx_extsize;
		}
	}

	if (!(rw_user_mask & FS_XFLAG_PROJID))
		fa->fsx_projid = old_ma->fsx_projid;
	else if (!(fa->fsx_xflags & FS_XFLAG_PROJID))
		fa->fsx_projid = 0;
	/* Strip PROJID now that we've used it, old format doesn't have it. */
	new_xflags &= ~FS_XFLAG_PROJID;

	if (!(rw_user_mask & FS_XFLAG_COWEXTSIZE))
		fa->fsx_cowextsize = old_ma->fsx_cowextsize;
	else if (!(new_xflags & FS_XFLAG_COWEXTSIZE))
		fa->fsx_cowextsize = 0;

	fa->flags = new_flags;
	fa->fsx_xflags = new_xflags;
	fa->fsx_xflags_rw_mask = 0;
	fa->has_masks = false;
	fa->use_masks = false;

	fa->fsx_valid = true;
	fa->flags_valid = false;

	return 0;
}

/*
 * Handle converting between FSSETXATTR and masks formats based on userspace and
 * filesystem support.
 * Preserve unchanged bits from old_ma.
 */
static int fileattr_set_convert(struct file_kattr *fa,
				const struct file_kattr *old_ma)
{
	bool fs_has_masks = old_ma->has_masks && !old_ma->get_only_masks;

	/* Pass a masked request as-is if the filesystem supports masks. */
	if (fa->has_masks && fs_has_masks)
		return 0;

	if (fa->has_masks)
		return fileattr_set_from_masks(fa, old_ma);

	if (fs_has_masks)
		return fileattr_set_to_masks(fa, old_ma);

	fa->fsx_xflags_rw_mask = 0;

	/* Initialize missing bits from old_ma. */
	fileattr_set_preserve(fa, old_ma);
	return 0;
}

/*
 * Generic function to check FS_IOC_FSSETXATTR/FS_IOC_SETFLAGS values and reject
 * any invalid configurations.
 *
 * Note: must be called with inode lock held.
 */
static int fileattr_set_prepare(struct inode *inode,
			      const struct file_kattr *old_ma,
			      struct file_kattr *fa)
{
	u32 rw_user_mask = fa->has_masks ?
			   fa->fsx_xflags_rw_mask : FSX_FILEATTR_MASK;
	u32 changed = 0;
	int err;

	if (fa->has_masks && (rw_user_mask & ~old_ma->fsx_xflags_rw_mask))
		return -EOPNOTSUPP;

	changed = (fa->fsx_xflags ^ old_ma->fsx_xflags) & rw_user_mask;

	/*
	 * The IMMUTABLE and APPEND_ONLY flags can only be changed by
	 * the relevant capability.
	 */
	if (changed & (FS_XFLAG_APPEND | FS_XFLAG_IMMUTABLE) &&
	    !capable(CAP_LINUX_IMMUTABLE))
		return -EPERM;

	/* TODO: change this function and its signature to xflags */
	err = fscrypt_prepare_setflags(inode, old_ma->flags, fa->flags);
	if (err)
		return err;

	/*
	 * Project Quota ID state is only allowed to change from within the init
	 * namespace. Enforce that restriction only if we are trying to change
	 * the quota ID state. Everything else is allowed in user namespaces.
	 */
	if ((rw_user_mask & FS_XFLAG_PROJID) &&
	    old_ma->fsx_projid != fa->fsx_projid) {
		/* Caller is not allowed to change the project ID. */
		if (current_user_ns() != &init_user_ns)
			return -EINVAL;
		/*
		 * Caller is allowed to change the project ID. If it is being
		 * changed, make sure that the new value is valid.
		 */
		if (!projid_valid(make_kprojid(&init_user_ns, fa->fsx_projid)))
			return -EINVAL;
	}
	if ((changed & FS_XFLAG_PROJINHERIT) &&
	    current_user_ns() != &init_user_ns)
		return -EINVAL;

	/* Check extent size hints. */
	if ((fa->fsx_xflags & FS_XFLAG_EXTSIZE) && !S_ISREG(inode->i_mode))
		return -EINVAL;

	if ((fa->fsx_xflags & FS_XFLAG_EXTSZINHERIT) &&
			!S_ISDIR(inode->i_mode))
		return -EINVAL;

	if ((fa->fsx_xflags & FS_XFLAG_COWEXTSIZE) &&
	    !S_ISREG(inode->i_mode) && !S_ISDIR(inode->i_mode))
		return -EINVAL;

	/*
	 * It is only valid to set the DAX flag on regular files and
	 * directories on filesystems.
	 *
	 * DAX and fsverity are incompatible.
	 */
	if (fa->fsx_xflags & FS_XFLAG_DAX) {
		if (!(S_ISREG(inode->i_mode) || S_ISDIR(inode->i_mode)))
			return -EINVAL;
		if (old_ma->fsx_xflags & FS_XFLAG_VERITY)
			return -EINVAL;
	}

	/* Extent size hints of zero turn off the flags. */
	if (fa->fsx_extsize == 0)
		fa->fsx_xflags &= ~FSX_EXTSIZE_MASK;
	if (fa->fsx_cowextsize == 0)
		fa->fsx_xflags &= ~FS_XFLAG_COWEXTSIZE;
	if (fa->fsx_projid == 0)
		fa->fsx_xflags &= ~FS_XFLAG_PROJID;

	return 0;
}

/**
 * vfs_fileattr_set - change miscellaneous file attributes
 * @idmap:	idmap of the mount
 * @dentry:	the object to change
 * @fa:		fileattr pointer
 *
 * After verifying permissions, call i_op->fileattr_set() callback, if
 * exists.
 *
 * Verifying attributes involves retrieving current attributes with
 * i_op->fileattr_get(), this also allows initializing attributes that have
 * not been set by the caller to current values.  Inode lock is held
 * thoughout to prevent racing with another instance.
 *
 * Return: 0 on success, or a negative error on failure.
 */
int vfs_fileattr_set(const struct mnt_idmap *idmap, struct dentry *dentry,
		     struct file_kattr *fa)
{
	struct inode *inode = d_inode(dentry);
	struct file_kattr old_ma = {};
	int err;

	if (!inode->i_op->fileattr_set)
		return -ENOIOCTLCMD;

	if (!inode_owner_or_capable(idmap, inode))
		return -EPERM;

	if (fa->use_masks && !fa->has_masks)
		return -EINVAL;

	/* This comes from an older call or caller wanted VER0 semantics */
	if (!fa->use_masks)
		fa->has_masks = false;

	if (fa->has_masks && !fa->fsx_xflags_rw_mask)
		return -EINVAL;

	inode_lock(inode);
	err = vfs_fileattr_get(dentry, &old_ma);
	if (err)
		goto out;

	err = fileattr_set_convert(fa, &old_ma);
	if (err)
		goto out;

	err = fileattr_set_prepare(inode, &old_ma, fa);
	if (err)
		goto out;
	err = security_inode_file_setattr(dentry, fa);
	if (err)
		goto out;
	err = inode->i_op->fileattr_set(idmap, dentry, fa);
	if (err)
		goto out;
	fsnotify_xattr(dentry);

out:
	inode_unlock(inode);
	return err;
}
EXPORT_SYMBOL(vfs_fileattr_set);

int ioctl_getflags(struct file *file, unsigned int __user *argp)
{
	struct file_kattr fa = { .flags_valid = true }; /* hint only */
	int err;

	err = vfs_fileattr_get(file->f_path.dentry, &fa);
	if (!err)
		err = put_user(fa.flags, argp);
	return err;
}

int ioctl_setflags(struct file *file, unsigned int __user *argp)
{
	const struct mnt_idmap *idmap = file_mnt_idmap(file);
	struct dentry *dentry = file->f_path.dentry;
	struct file_kattr fa = {};
	unsigned int flags;
	int err;

	err = get_user(flags, argp);
	if (!err) {
		err = mnt_want_write_file(file);
		if (!err) {
			fileattr_fill_flags(&fa, flags);
			err = vfs_fileattr_set(idmap, dentry, &fa);
			mnt_drop_write_file(file);
		}
	}
	return err;
}

int ioctl_fsgetxattr(struct file *file, void __user *argp)
{
	struct file_kattr fa = { .fsx_valid = true }; /* hint only */
	int err;

	err = vfs_fileattr_get(file->f_path.dentry, &fa);
	if (!err)
		err = copy_fsxattr_to_user(&fa, argp);

	return err;
}

int ioctl_fssetxattr(struct file *file, void __user *argp)
{
	const struct mnt_idmap *idmap = file_mnt_idmap(file);
	struct dentry *dentry = file->f_path.dentry;
	struct file_kattr fa = {};
	int err;

	err = copy_fsxattr_from_user(&fa, argp);
	if (!err) {
		err = mnt_want_write_file(file);
		if (!err) {
			err = vfs_fileattr_set(idmap, dentry, &fa);
			mnt_drop_write_file(file);
		}
	}
	return err;
}

SYSCALL_DEFINE5(file_getattr, int, dfd, const char __user *, filename,
		struct file_attr __user *, ufattr, size_t, usize,
		unsigned int, at_flags)
{
	struct path filepath __free(path_put) = {};
	unsigned int lookup_flags = 0;
	struct file_attr fattr;
	struct file_kattr fa = { .fsx_valid = true }; /* hint only */
	int error;

	BUILD_BUG_ON(sizeof(struct file_attr) < FILE_ATTR_SIZE_VER0);
	BUILD_BUG_ON(sizeof(struct file_attr) != FILE_ATTR_SIZE_LATEST);

	if ((at_flags &
	     ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH | AT_FILEATTR_MASKS)) != 0)
		return -EINVAL;

	if (!(at_flags & AT_SYMLINK_NOFOLLOW))
		lookup_flags |= LOOKUP_FOLLOW;

	if (usize > PAGE_SIZE)
		return -E2BIG;

	if (usize != FILE_ATTR_SIZE_VER0 && usize < FILE_ATTR_SIZE_VER1)
		return -EINVAL;

	if ((at_flags & AT_FILEATTR_MASKS) && usize < FILE_ATTR_SIZE_VER1)
		return -EINVAL;

	CLASS(filename_maybe_null, name)(filename, at_flags);
	if (!name && dfd >= 0) {
		CLASS(fd, f)(dfd);
		if (fd_empty(f))
			return -EBADF;

		filepath = fd_file(f)->f_path;
		path_get(&filepath);
	} else {
		error = filename_lookup(dfd, name, lookup_flags, &filepath,
					NULL);
		if (error)
			return error;
	}

	error = vfs_fileattr_get(filepath.dentry, &fa);
	if (error == -ENOIOCTLCMD || error == -ENOTTY)
		error = -EOPNOTSUPP;
	if (error)
		return error;

	fileattr_to_file_attr(&fa, &fattr);
	/*
	 * Caller doesn't know about masks, so it also doesn't know about
	 * xflags added in or after VER1.
	 * Zero out the masks and strip VER1+ xflags.
	 */
	if (!(at_flags & AT_FILEATTR_MASKS)) {
		fattr.fa_xflags &= FSX_FSXATTR_MASK;
		fattr.fa_xflags_rw_mask = 0;
		fattr.fa_xflags_ro_mask = 0;
	}

	error = copy_struct_to_user(ufattr, usize, &fattr,
				    sizeof(struct file_attr), NULL);

	return error;
}

SYSCALL_DEFINE5(file_setattr, int, dfd, const char __user *, filename,
		struct file_attr __user *, ufattr, size_t, usize,
		unsigned int, at_flags)
{
	struct path filepath __free(path_put) = {};
	unsigned int lookup_flags = 0;
	struct file_attr fattr;
	struct file_kattr fa = {};
	int error;

	BUILD_BUG_ON(sizeof(struct file_attr) < FILE_ATTR_SIZE_VER0);
	BUILD_BUG_ON(sizeof(struct file_attr) != FILE_ATTR_SIZE_LATEST);

	if ((at_flags &
	     ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH | AT_FILEATTR_MASKS)) != 0)
		return -EINVAL;

	if (!(at_flags & AT_SYMLINK_NOFOLLOW))
		lookup_flags |= LOOKUP_FOLLOW;

	if (usize > PAGE_SIZE)
		return -E2BIG;

	if (usize != FILE_ATTR_SIZE_VER0 && usize < FILE_ATTR_SIZE_VER1)
		return -EINVAL;

	if ((at_flags & AT_FILEATTR_MASKS) && usize < FILE_ATTR_SIZE_VER1)
		return -EINVAL;

	error = copy_struct_from_user(&fattr, sizeof(struct file_attr), ufattr,
				      usize);
	if (error)
		return error;

	if (!(at_flags & AT_FILEATTR_MASKS) &&
	    (fattr.fa_xflags_rw_mask || fattr.fa_xflags_ro_mask))
		return -EINVAL;

	if (at_flags & AT_FILEATTR_MASKS) {
		fa.has_masks = true;
		fa.use_masks = true;
	}

	error = file_attr_to_fileattr(&fattr, &fa);
	if (error)
		return error;

	CLASS(filename_maybe_null, name)(filename, at_flags);
	if (!name && dfd >= 0) {
		CLASS(fd, f)(dfd);
		if (fd_empty(f))
			return -EBADF;

		filepath = fd_file(f)->f_path;
		path_get(&filepath);
	} else {
		error = filename_lookup(dfd, name, lookup_flags, &filepath,
					NULL);
		if (error)
			return error;
	}

	error = mnt_want_write(filepath.mnt);
	if (!error) {
		error = vfs_fileattr_set(mnt_idmap(filepath.mnt),
					 filepath.dentry, &fa);
		if (error == -ENOIOCTLCMD || error == -ENOTTY)
			error = -EOPNOTSUPP;
		mnt_drop_write(filepath.mnt);
	}

	return error;
}
