/* SPDX-License-Identifier: GPL-2.0 */

#ifndef _LINUX_FILEATTR_H
#define _LINUX_FILEATTR_H

/* Version UAPI's struct file_attr based on size */
#define FILE_ATTR_SIZE_VER0 24
#define FILE_ATTR_SIZE_VER1 40
#define FILE_ATTR_SIZE_LATEST FILE_ATTR_SIZE_VER1

/*
 * FS_COMMON_FL/FSX_COMMON are preserved through an RMW cycle via either UAPI
 * flavor. They must NOT include flags that are read-write via one API flavor
 * and read-only in another (e.g. CASEFOLD, COMPR).
 */
#define FS_COMMON_FL \
	(FS_SYNC_FL | FS_IMMUTABLE_FL | FS_APPEND_FL | \
	 FS_NODUMP_FL |	FS_NOATIME_FL | FS_DAX_FL | \
	 FS_PROJINHERIT_FL | FS_VERITY_FL | FS_ENCRYPT_FL)

#define FSX_COMMON \
	(FS_XFLAG_SYNC | FS_XFLAG_IMMUTABLE | FS_XFLAG_APPEND | \
	 FS_XFLAG_NODUMP | FS_XFLAG_NOATIME | FS_XFLAG_DAX | \
	 FS_XFLAG_PROJINHERIT | FS_XFLAG_VERITY | FS_XFLAG_ENCRYPT)

/*
 * Read-only xflags via FS_IOC_FS[GS]ETXATTR and file_[gs]etattr().
 * The respective flags may still be read-write via FS_IOC_SETFLAGS.
 */
#define FSX_RDONLY_MASK \
	(FS_XFLAG_PREALLOC | FS_XFLAG_HASATTR | FS_XFLAG_VERITY | \
	 FS_XFLAG_CASEFOLD | FS_XFLAG_CASENONPRESERVING | FS_XFLAG_ENCRYPT | \
	 FS_XFLAG_COMPR)

/* Flags to indicate valid value of fsx_ fields */
#define FSX_VALUES_MASK \
	(FS_XFLAG_EXTSIZE | FS_XFLAG_COWEXTSIZE)

/* Flags for directories */
#define FSX_DIRONLY_MASK \
	(FS_XFLAG_RTINHERIT | FS_XFLAG_NOSYMLINKS | FS_XFLAG_EXTSZINHERIT)

/* Misc settable flags */
#define FSX_MISC_MASK \
	(FS_XFLAG_REALTIME | FS_XFLAG_NODEFRAG | FS_XFLAG_FILESTREAM)

/* Flags for fa/fsx_extsize value fields */
#define FSX_EXTSIZE_MASK \
	(FS_XFLAG_EXTSIZE | FS_XFLAG_EXTSZINHERIT)

/* Flags supported by FS_IOC_FS[GS]ETXATTR and VER0 file_[gs]etattr() */
#define FSX_FSXATTR_MASK \
	(FSX_COMMON | FSX_RDONLY_MASK | FSX_VALUES_MASK | \
	 FSX_DIRONLY_MASK | FSX_MISC_MASK)

/*
 * Writable xflags for filesystems that don't support masks.
 * The VFS converts masked requests to FS_IOC_FSSETXATTR format, which lacks
 * FS_XFLAG_PROJID and uses only file_kattr.fsx_projid instead.
 * Include FS_XFLAG_PROJID here so masked callers can use it to select project
 * ID changes on unmasked filesystems.
 */
#define FSX_FSXATTR_SET_MASK \
	((FSX_FSXATTR_MASK & ~FSX_RDONLY_MASK) | FS_XFLAG_PROJID)

/* All xflags supported by VER1+ file_[gs]etattr() with AT_FILEATTR_MASKS */
#define FSX_FILEATTR_MASK \
	(FSX_FSXATTR_MASK | FS_XFLAG_PROJID)

/*
 * Merged interface for miscellaneous file attributes.  'flags' originates from
 * ext* and 'fsx_flags' from xfs.  There's some overlap between the two, which
 * is handled by the VFS helpers, so filesystems are free to implement just one
 * or both of these sub-interfaces.
 */
struct file_kattr {
	u32	flags;		/* flags (FS_IOC_GETFLAGS/FS_IOC_SETFLAGS) */
	/* struct fsxattr: */
	u32	fsx_xflags;	/* xflags field value (get/set) */
	u32	fsx_xflags_rw_mask; /* supported writable xflags (get) /
				       flags to set (set) */
	u32	fsx_xflags_ro_mask; /* supported read-only xflags (get) */
	u32	fsx_extsize;	/* extsize field value (get/set)*/
	u32	fsx_nextents;	/* nextents field value (get)	*/
	u32	fsx_projid;	/* project identifier (get/set) */
	u32	fsx_cowextsize;	/* CoW extsize field value (get/set)*/
	/* selectors: */
	bool	flags_valid:1;
	bool	fsx_valid:1;
	bool	has_masks:1;	/* struct has valid masks (get/set) */
	bool	use_masks:1;	/* in-kernel callers need to set this to use
				   masks (set) */
	bool	get_only_masks:1;/* Transitional: filesystem doesn't support
				    masked requests on set, but supports
				    reporting its rw and/or ro masks on get so
				    callers can use them if they want to */
};

int copy_fsxattr_to_user(const struct file_kattr *fa, struct fsxattr __user *ufa);

void fileattr_fill_xflags(struct file_kattr *fa, u32 xflags);
void fileattr_fill_flags(struct file_kattr *fa, u32 flags);

/**
 * fileattr_fsx_ok - check if fileattr flags and values are supported
 * @fa:		pointer to the input request
 * @supported:	bitmask of supported FS_XFLAG_* xflags
 *
 * Used in ->fileattr_set() by filesystems that support setting xflags but do
 * not support masks.
 *
 * Return: false if @fa contains xflags not present in @supported or if any
 * value field is non-zero while its xflag is not in @supported, true
 * otherwise.
 */
static inline bool fileattr_fsx_ok(const struct file_kattr *fa,
				   const u32 supported)
{
	if (fa->fsx_xflags & ~supported)
		return false;

	if (fa->fsx_extsize && !(supported & FSX_EXTSIZE_MASK))
		return false;

	if (fa->fsx_projid && !(supported & FS_XFLAG_PROJID))
		return false;

	if (fa->fsx_cowextsize && !(supported & FS_XFLAG_COWEXTSIZE))
		return false;

	return true;
}

/**
 * fileattr_fsx_masks_ok - check if fileattr masks and values are valid and
 * supported
 * @fa:		pointer to the input request
 * @allowed_rw:	bitmask of supported writable FS_XFLAG_* flags
 * @allowed_ro:	bitmask of supported read-only FS_XFLAG_* flags
 *
 * Used in ->fileattr_set() by filesystems that support masks on set, instead
 * of fileattr_fsx_ok().
 * See Documentation/filesystems/fileattr.rst for the full filesystem contract.
 *
 * Return: true if @fa satisfies mask invariants, only requests modifying flags
 * in @allowed_rw and only contains supported xflags/values, false otherwise.
 */
static inline bool fileattr_fsx_masks_ok(const struct file_kattr *fa,
					 const u32 allowed_rw,
					 const u32 allowed_ro)
{
	if (WARN_ON_ONCE(!fa->fsx_valid || !fa->has_masks))
		return false;

	if (WARN_ON_ONCE((fa->fsx_xflags & allowed_rw) &
			 ~fa->fsx_xflags_rw_mask))
		return false;

	if (fa->fsx_xflags_rw_mask & ~allowed_rw)
		return false;

	return fileattr_fsx_ok(fa, allowed_rw | allowed_ro);
}

/**
 * fileattr_has_fsx - check for extended flags/attributes
 * @fa:		fileattr pointer
 *
 * Used in ->fileattr_set() by filesystems that support setting FS_*_FL flags
 * but only FSX_COMMON xflags.
 *
 * Return: true if any attributes are present that are not represented in
 * ->flags.
 */
static inline bool fileattr_has_fsx(const struct file_kattr *fa)
{
	return fa->fsx_valid && !fileattr_fsx_ok(fa, FSX_COMMON);
}

int vfs_fileattr_get(struct dentry *dentry, struct file_kattr *fa);
int vfs_fileattr_set(const struct mnt_idmap *idmap, struct dentry *dentry,
		     struct file_kattr *fa);
int ioctl_getflags(struct file *file, unsigned int __user *argp);
int ioctl_setflags(struct file *file, unsigned int __user *argp);
int ioctl_fsgetxattr(struct file *file, void __user *argp);
int ioctl_fssetxattr(struct file *file, void __user *argp);

#endif /* _LINUX_FILEATTR_H */
