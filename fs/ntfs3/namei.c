// SPDX-License-Identifier: GPL-2.0
/*
 *
 * Copyright (C) 2019-2021 Paragon Software GmbH, All rights reserved.
 *
 */

#include <linux/fs.h>
#include <linux/nls.h>
#include <linux/ctype.h>
#include <linux/posix_acl.h>

#include "debug.h"
#include "ntfs.h"
#include "ntfs_fs.h"
#include <trace/events/ntfs3.h>

/*
 * fill_name_de - Format NTFS_DE in @buf.
 */
int fill_name_de(struct ntfs_sb_info *sbi, void *buf, const struct qstr *name,
		 const struct cpu_str *uni)
{
	int err;
	struct NTFS_DE *e = buf;
	u16 data_size, real_size, aligned_size;
	struct ATTR_FILE_NAME *fname = (struct ATTR_FILE_NAME *)(e + 1);

#ifndef CONFIG_NTFS3_64BIT_CLUSTER
	e->ref.high = fname->home.high = 0;
#endif
	if (uni) {
#ifdef __BIG_ENDIAN
		int ulen = uni->len;
		__le16 *uname = fname->name;
		const u16 *name_cpu = uni->name;

		while (ulen--)
			*uname++ = cpu_to_le16(*name_cpu++);
#else
		memcpy(fname->name, uni->name, uni->len * sizeof(u16));
#endif
		fname->name_len = uni->len;

	} else {
		struct cpu_str *cpu = (struct cpu_str *)&fname->name_len;
		int i;

		/*
		 * Convert input string to unicode. The colon of an ADS is
		 * found in the host byte order only.
		 */
		err = ntfs_nls_to_utf16(sbi, name->name, name->len, cpu,
					NTFS_NAME_LEN, UTF16_HOST_ENDIAN);
		if (err < 0)
			return err;

		/* The name of an ADS is not a name for a directory entry. */
		if (cpu->ads_len)
			return -EINVAL;

		for (i = 0; i < err; i++)
			fname->name[i] = cpu_to_le16(cpu->name[i]);
	}

	fname->type = FILE_NAME_POSIX;
	data_size = fname_full_size(fname);

	real_size = data_size + sizeof(struct NTFS_DE);
	aligned_size = ALIGN(data_size, 8) + sizeof(struct NTFS_DE);
	if (aligned_size > real_size)
		memset(Add2Ptr(buf, real_size), 0, aligned_size - real_size);

	e->size = cpu_to_le16(aligned_size);
	e->key_size = cpu_to_le16(data_size);
	e->flags = 0;
	e->res = 0;

	return 0;
}

/*
 * ntfs_is_ads_name - Is the name of @dentry made from the one of @file?
 *
 * "f:s" is, for "f". The caller holds d_lock of @dentry.
 */
static bool ntfs_is_ads_name(const struct dentry *dentry,
			     const struct dentry *file)
{
	const char *name = dentry->d_name.name;
	const char *colon;
	size_t len;

	/* A colon in front belongs to the name of the file. */
	colon = memchr(name + 1, ':', dentry->d_name.len - 1);
	if (!colon)
		return false;

	len = colon - name;
	if (dentry->d_flags & DCACHE_OP_COMPARE)
		return !dentry->d_op->d_compare(dentry, len, name,
						&file->d_name);

	return len == file->d_name.len && !memcmp(name, file->d_name.name, len);
}

/*
 * ntfs_forget_names - Drop the names of an ADS inode from the dcache.
 *
 * @file: name of the base file that goes away, or NULL for all names.
 *
 * With @file, this takes all names in its directory. If "g" is a link to "f"
 * there, "g:s" is only looked up again. But d_invalidate() detaches what is
 * mounted on a name, so leave a mount on "g:s" alone.
 */
static void ntfs_forget_names(struct inode *inode, const struct dentry *file)
{
	struct dentry *alias, *prev = NULL;
	bool drop;

	spin_lock(&inode->i_lock);
	for_each_alias(alias, inode) {
		spin_lock(&alias->d_lock);
		drop = !d_unhashed(alias) &&
		       (!file || (alias->d_parent == file->d_parent &&
				  (!d_mountpoint(alias) ||
				   ntfs_is_ads_name(alias, file))));
		/* One that stays is only taken to drop the lock. */
		if (!drop && !need_resched()) {
			spin_unlock(&alias->d_lock);
			continue;
		}
		dget_dlock(alias);
		spin_unlock(&alias->d_lock);
		spin_unlock(&inode->i_lock);

		if (drop)
			d_invalidate(alias);
		/* The list goes on from @alias, so keep it until the next. */
		dput(prev);
		prev = alias;
		cond_resched();

		spin_lock(&inode->i_lock);
	}
	spin_unlock(&inode->i_lock);
	dput(prev);
}

/*
 * ntfs_drop_ads_names - Forget the names of the streams of a file.
 *
 * "f:s" is a dentry of its own beside "f". When "f" goes away, "f:s" has to go
 * too, or it still leads to the old file after another one gets the name "f".
 * The caller holds i_rwsem of the directory, so they cannot come back.
 */
static void ntfs_drop_ads_names(struct inode *inode, const struct dentry *file)
{
	struct ntfs_inode *ni;
	struct inode *ads, *prev = NULL;

	spin_lock(&inode->i_lock);
	list_for_each_entry(ni, &ntfs_i(inode)->ads_list, ads_list) {
		ads = &ni->vfs_inode;

		spin_lock_nested(&ads->i_lock, SINGLE_DEPTH_NESTING);
		/* One without a name is only taken to drop the lock. */
		if ((inode_state_read(ads) & (I_NEW | I_FREEING | I_WILL_FREE)) ||
		    (hlist_empty(&ads->i_dentry) && !need_resched())) {
			spin_unlock(&ads->i_lock);
			continue;
		}
		__iget(ads);
		spin_unlock(&ads->i_lock);
		spin_unlock(&inode->i_lock);

		ntfs_forget_names(ads, file);
		/* The list goes on from @ads, so keep it until the next. */
		iput(prev);
		prev = ads;
		cond_resched();

		spin_lock(&inode->i_lock);
	}
	spin_unlock(&inode->i_lock);
	iput(prev);
}

/*
 * ntfs_lookup - inode_operations::lookup
 */
static struct dentry *ntfs_lookup(struct inode *dir, struct dentry *dentry,
				  u32 flags)
{
	struct ntfs_inode *ni = ntfs_i(dir);
	struct cpu_str *uni = kmalloc(PATH_MAX, GFP_KERNEL);
	struct inode *inode;
	struct dentry *alias;
	bool ads;
	int err;

	trace_ntfs3_lookup(dir, dentry);

	if (!uni)
		return ERR_PTR(-ENOMEM);

	err = ntfs_nls_to_utf16(ni->mi.sbi, dentry->d_name.name,
				dentry->d_name.len, uni, NTFS_NAME_LEN,
				UTF16_HOST_ENDIAN);

	if (err < 0) {
		kfree(uni);
		return ERR_PTR(err);
	}

	ni_lock_dir(ni);
	inode = dir_search_flags(dir, uni, NULL, flags);
	ni_unlock(ni);

	ads = uni->ads_len;
	kfree(uni);

	/*
	 * Check for a null pointer
	 * If the MFT record of ntfs inode is not a base record, inode->i_op can be NULL.
	 * This causes null pointer dereference in d_splice_alias().
	 */
	if (!IS_ERR_OR_NULL(inode) && !inode->i_op) {
		iput(inode);
		return ERR_PTR(-EINVAL);
	}

	/*
	 * Do not hash the name of a missing stream. It can get one without a
	 * change of this name, by a rename or through another link of the file.
	 */
	if (!inode && ads)
		return NULL;

	alias = d_splice_alias(inode, dentry);

	/*
	 * The stream can have been removed through another link of the file
	 * after dir_search_flags(). See ntfs_forget_names().
	 */
	if (!IS_ERR_OR_NULL(inode) && ads && !IS_ERR(alias) &&
	    READ_ONCE(ntfs_i(inode)->ads_removed))
		d_drop(alias ?: dentry);

	return alias;
}

/*
 * ntfs_create - inode_operations::create
 */
static int ntfs_create(const struct mnt_idmap *idmap, struct inode *dir,
		       struct dentry *dentry, umode_t mode)
{
	return ntfs_create_inode(idmap, dir, dentry, NULL, S_IFREG | mode, 0,
				 NULL, 0, NULL);
}

/*
 * ntfs_mknod - inode_operations::mknod
 */
static int ntfs_mknod(const struct mnt_idmap *idmap, struct inode *dir,
		      struct dentry *dentry, umode_t mode, dev_t rdev)
{
	return ntfs_create_inode(idmap, dir, dentry, NULL, mode, rdev, NULL, 0,
				 NULL);
}

/*
 * ntfs_link - inode_operations::link
 */
static int ntfs_link(struct dentry *ode, struct inode *dir, struct dentry *de)
{
	int err;
	struct inode *inode = d_inode(ode);
	struct ntfs_inode *ni = ntfs_i(inode);

	if (S_ISDIR(inode->i_mode))
		return -EPERM;

	if (!is_ni_base(ni)) {
		/* No link for ADS. */
		return -EOPNOTSUPP;
	}

	if (inode->i_nlink >= NTFS_LINK_MAX)
		return -EMLINK;

	ni_lock_dir(ntfs_i(dir));
	if (inode != dir)
		ni_lock(ni);

	inc_nlink(inode);
	ihold(inode);

	err = ntfs_link_inode(inode, de);

	if (!err) {
		inode_set_ctime_current(inode);
		inode_set_mtime_to_ts(dir, inode_set_ctime_current(dir));
		mark_inode_dirty(inode);
		mark_inode_dirty(dir);
		d_instantiate(de, inode);
	} else {
		drop_nlink(inode);
		iput(inode);
	}

	if (inode != dir)
		ni_unlock(ni);
	ni_unlock(ntfs_i(dir));

	return err;
}

/*
 * ntfs_unlink - inode_operations::unlink
 */
static int ntfs_unlink(struct inode *dir, struct dentry *dentry)
{
	struct ntfs_inode *dir_ni = ntfs_i(dir);
	struct inode *inode = d_inode(dentry);
	struct ntfs_inode *ni = ntfs_i(inode);
	int err;

	/* Avoid any operation if inode is bad. */
	if (unlikely(is_bad_ni(ni)))
		return -EINVAL;

	if (unlikely(ntfs3_forced_shutdown(dir->i_sb)))
		return -EIO;

	if (likely(is_ni_base(ni))) {
		ni_lock_dir(dir_ni);
		/* Remove general file/dir. */
		err = ntfs_unlink_inode(dir, dentry);
		ni_unlock(dir_ni);

		if (!err)
			ntfs_drop_ads_names(inode, dentry);
	} else {
		ni_lock(ni);
		/* Remove ADS. */
		if (ni->ads_removed)
			err = -ENOENT; /* By another name. */
		else
			err = ni_remove_attr(ni, ATTR_DATA, ni->file.ads.name,
					     ni->file.ads.len, false, NULL);
		if (!err)
			WRITE_ONCE(ni->ads_removed, 1);
		ni_unlock(ni);

		if (!err) {
			drop_nlink(inode);
			ntfs_forget_names(inode, NULL);
		}
	}

	return err;
}

/*
 * ntfs_symlink - inode_operations::symlink
 */
static int ntfs_symlink(const struct mnt_idmap *idmap, struct inode *dir,
			struct dentry *dentry, const char *symname)
{
	u32 size = strlen(symname);

	/* Avoid any operation if inode is bad. */
	if (unlikely(is_bad_ni(ntfs_i(dir))))
		return -EINVAL;

	if (unlikely(ntfs3_forced_shutdown(dir->i_sb)))
		return -EIO;

	return ntfs_create_inode(idmap, dir, dentry, NULL, S_IFLNK | 0777, 0,
				 symname, size, NULL);
}

/*
 * ntfs_mkdir - inode_operations::mkdir
 */
static struct dentry *ntfs_mkdir(const struct mnt_idmap *idmap,
				 struct inode *dir, struct dentry *dentry,
				 umode_t mode)
{
	return ERR_PTR(ntfs_create_inode(idmap, dir, dentry, NULL, mode, 0,
					 NULL, 0, NULL));
}

/*
 * ntfs_rmdir - inode_operations::rmdir
 */
static int ntfs_rmdir(struct inode *dir, struct dentry *dentry)
{
	struct ntfs_inode *ni = ntfs_i(dir);
	int err;

	/* Avoid any operation if inode is bad. */
	if (unlikely(is_bad_ni(ni)))
		return -EINVAL;

	if (unlikely(ntfs3_forced_shutdown(dir->i_sb)))
		return -EIO;

	ni_lock_dir(ni);

	err = ntfs_unlink_inode(dir, dentry);

	ni_unlock(ni);

	return err;
}

/*
 * ntfs_remove_target - Take the name of the target of a rename away.
 *
 * @de is a buffer of PATH_MAX bytes. ni_remove_name_undo() needs it, @de2 and
 * @undo_step to put the name back. The caller changes i_nlink once the rename
 * has succeeded.
 */
static int ntfs_remove_target(struct ntfs_inode *dir_ni, struct ntfs_inode *ni,
			      const struct qstr *name, struct NTFS_DE *de,
			      struct NTFS_DE **de2, int *undo_step)
{
	struct ntfs_sb_info *sbi = ni->mi.sbi;
	struct inode *inode = &ni->vfs_inode;
	int err;

	if (ntfs_is_meta_file(sbi, ni->mi.rno))
		return -EINVAL;

	if (S_ISDIR(inode->i_mode) && !dir_is_empty(inode))
		return -ENOTEMPTY;

	err = fill_name_de(sbi, de, name, NULL);
	if (err < 0)
		return err;

	err = ni_remove_name(dir_ni, ni, de, de2, undo_step);
	if (err && !ni_remove_name_undo(dir_ni, ni, de, *de2, *undo_step))
		_ntfs_bad_inode(inode);

	return err;
}

/*
 * ntfs_rename - inode_operations::rename
 */
static int ntfs_rename(const struct mnt_idmap *idmap, struct inode *dir,
		       struct dentry *dentry, struct inode *new_dir,
		       struct dentry *new_dentry, u32 flags)
{
	int err;
	struct super_block *sb = dir->i_sb;
	struct ntfs_sb_info *sbi = sb->s_fs_info;
	struct ntfs_inode *dir_ni = ntfs_i(dir);
	struct ntfs_inode *new_dir_ni = ntfs_i(new_dir);
	struct inode *inode = d_inode(dentry);
	struct ntfs_inode *ni = ntfs_i(inode);
	struct inode *new_inode = d_inode(new_dentry);
	struct ntfs_inode *new_ni = new_inode ? ntfs_i(new_inode) : NULL;
	struct NTFS_DE *de, *new_de;
	struct NTFS_DE *target_de = NULL, *target_de2 = NULL;
	int undo_step = 0;
	bool is_same;
	/*
	 * de		- memory of PATH_MAX bytes:
	 * [0-1024)	- original name (dentry->d_name)
	 * [1024-2048)	- paired to original name, usually DOS variant of dentry->d_name
	 * [2048-3072)	- new name (new_dentry->d_name)
	 */
	static_assert(SIZEOF_ATTRIBUTE_FILENAME_MAX + SIZEOF_RESIDENT < 1024);
	static_assert(SIZEOF_ATTRIBUTE_FILENAME_MAX + sizeof(struct NTFS_DE) <
		      1024);
	static_assert(PATH_MAX >= 4 * 1024);

	if (!is_ni_base(ni)) {
		/* No rename for ADS. */
		return -EOPNOTSUPP;
	}

	/* Avoid any operation if inode is bad. */
	if (unlikely(is_bad_ni(ni) || (new_ni && is_bad_ni(new_ni))))
		return -EINVAL;

	if (unlikely(ntfs3_forced_shutdown(sb)))
		return -EIO;

	trace_ntfs3_rename(dir, dentry, new_dir, new_dentry);

	if (flags & ~RENAME_NOREPLACE)
		return -EINVAL;

	is_same = dentry->d_name.len == new_dentry->d_name.len &&
		  !memcmp(dentry->d_name.name, new_dentry->d_name.name,
			  dentry->d_name.len);

	if (is_same && dir == new_dir) {
		/* Nothing to do. */
		return 0;
	}

	if (ntfs_is_meta_file(sbi, inode->i_ino)) {
		/* Should we print an error? */
		return -EINVAL;
	}

	de = kmalloc(PATH_MAX, GFP_KERNEL);
	if (!de)
		return -ENOMEM;

	/* Translate dentry->d_name into unicode form. */
	err = fill_name_de(sbi, de, &dentry->d_name, NULL);
	if (err < 0)
		goto out;

	if (is_same) {
		/* Reuse 'de'. */
		new_de = de;
	} else {
		/* Translate new_dentry->d_name into unicode form. */
		new_de = Add2Ptr(de, 2048);
		err = fill_name_de(sbi, new_de, &new_dentry->d_name, NULL);
		if (err < 0)
			goto out;
	}

	if (new_ni) {
		/*
		 * A stream is not a target. While "f:s" is open, its name
		 * outlives a remount without "ads", and the stream shares
		 * the ni_lock of its file, which may be @ni.
		 */
		if (!is_ni_base(new_ni)) {
			err = -EINVAL;
			goto out;
		}

		target_de = kzalloc(PATH_MAX, GFP_KERNEL);
		if (!target_de) {
			err = -ENOMEM;
			goto out;
		}
	}

	ni_lock_dir(dir_ni);
	ni_lock(ni);
	if (dir_ni != new_dir_ni)
		ni_lock_dir2(new_dir_ni);

	if (new_ni) {
		/*
		 * Target name exists. Remove it, and keep the target locked
		 * until the new name is in place or the old one is back.
		 */
		ni_lock_target(new_ni);
		err = ntfs_remove_target(new_dir_ni, new_ni,
					 &new_dentry->d_name, target_de,
					 &target_de2, &undo_step);
		if (err)
			goto out_unlock;
	}

	err = ni_rename(dir_ni, new_dir_ni, ni, de, new_de);
	if (!err) {
		simple_rename_timestamp(dir, dentry, new_dir, new_dentry);
		if (new_inode) {
			drop_nlink(new_inode);
			if (new_inode->i_nlink)
				mark_inode_dirty(new_inode);
		}
		mark_inode_dirty(inode);
		mark_inode_dirty(dir);
		if (dir != new_dir)
			mark_inode_dirty(new_dir);

		if (IS_DIRSYNC(dir))
			ntfs_sync_inode(dir);

		if (IS_DIRSYNC(new_dir))
			ntfs_sync_inode(new_dir);
	} else if (new_ni && !ni_remove_name_undo(new_dir_ni, new_ni, target_de,
						  target_de2, undo_step)) {
		/* The target must survive a rename that failed. */
		_ntfs_bad_inode(new_inode);
	}

out_unlock:
	if (new_ni) {
		if (err && ni_is_dirty(new_inode))
			mark_inode_dirty(new_inode);
		if (err && ni_is_dirty(new_dir))
			mark_inode_dirty(new_dir);
		ni_unlock(new_ni);
	}
	if (dir_ni != new_dir_ni)
		ni_unlock(new_dir_ni);
	ni_unlock(ni);
	ni_unlock(dir_ni);

	if (!err) {
		if (new_inode)
			ntfs_drop_ads_names(new_inode, new_dentry);
		ntfs_drop_ads_names(inode, dentry);
	}
out:
	kfree(target_de);
	kfree(de);
	return err;
}

struct dentry *ntfs3_get_parent(struct dentry *child)
{
	struct inode *inode = d_inode(child);
	struct ntfs_inode *ni = ntfs_i(inode);

	struct ATTR_LIST_ENTRY *le = NULL;
	struct ATTRIB *attr = NULL;
	struct ATTR_FILE_NAME *fname;

	while ((attr = ni_find_attr(ni, attr, &le, ATTR_NAME, NULL, 0, NULL,
				    NULL))) {
		fname = resident_data_ex(attr, SIZEOF_ATTRIBUTE_FILENAME);
		if (!fname)
			continue;

		return d_obtain_alias(
			ntfs_iget5(inode->i_sb, &fname->home, NULL));
	}

	return ERR_PTR(-ENOENT);
}

/*
 * dentry_operations::d_hash
 */
static int ntfs_d_hash(const struct dentry *dentry, struct qstr *name)
{
	struct ntfs_sb_info *sbi;
	const char *n = name->name;
	unsigned int len = name->len;
	unsigned long hash;
	struct cpu_str *uni;
	unsigned int c;
	int err;

	/* First try fast implementation. */
	hash = init_name_hash(dentry);

	for (;;) {
		if (!len--) {
			name->hash = end_name_hash(hash);
			return 0;
		}

		c = *n++;
		if (c >= 0x80)
			break;

		hash = partial_name_hash(toupper(c), hash);
	}

	/*
	 * Try slow way with current upcase table
	 */
	uni = kmalloc(PATH_MAX, GFP_NOWAIT);
	if (!uni)
		return -ENOMEM;

	sbi = dentry->d_sb->s_fs_info;

	err = ntfs_nls_to_utf16(sbi, name->name, name->len, uni, NTFS_NAME_LEN,
				UTF16_HOST_ENDIAN);
	if (err < 0)
		goto out;

	if (!err) {
		err = -EINVAL;
		goto out;
	}

	hash = ntfs_names_hash(uni->name, uni->len, sbi->upcase,
			       init_name_hash(dentry));
	name->hash = end_name_hash(hash);
	err = 0;

out:
	kfree(uni);
	return err;
}

/*
 * dentry_operations::d_compare
 */
static int ntfs_d_compare(const struct dentry *dentry, unsigned int len1,
			  const char *str, const struct qstr *name)
{
	struct ntfs_sb_info *sbi;
	int ret;
	const char *n1 = str;
	const char *n2 = name->name;
	unsigned int len2 = name->len;
	unsigned int lm = min(len1, len2);
	unsigned char c1, c2;
	struct cpu_str *uni1;
	struct le_str *uni2;

	/* First try fast implementation. */
	for (;;) {
		if (!lm--)
			return len1 != len2;

		if ((c1 = *n1++) == (c2 = *n2++))
			continue;

		if (c1 >= 0x80 || c2 >= 0x80)
			break;

		if (toupper(c1) != toupper(c2))
			return 1;
	}

	/*
	 * Try slow way with current upcase table
	 */
	sbi = dentry->d_sb->s_fs_info;
	uni1 = kmalloc(PATH_MAX, GFP_NOWAIT);
	if (!uni1)
		return -ENOMEM;

	ret = ntfs_nls_to_utf16(sbi, str, len1, uni1, NTFS_NAME_LEN,
				UTF16_HOST_ENDIAN);
	if (ret < 0)
		goto out;

	if (!ret) {
		ret = -EINVAL;
		goto out;
	}

	uni2 = Add2Ptr(uni1, 2048);

	ret = ntfs_nls_to_utf16(sbi, name->name, name->len,
				(struct cpu_str *)uni2, NTFS_NAME_LEN,
				UTF16_LITTLE_ENDIAN);
	if (ret < 0)
		goto out;

	if (!ret) {
		ret = -EINVAL;
		goto out;
	}

	ret = !ntfs_cmp_names_cpu(uni1, uni2, sbi->upcase, false) ? 0 : 1;

out:
	kfree(uni1);
	return ret;
}

// clang-format off
const struct inode_operations ntfs_dir_inode_operations = {
	.lookup		= ntfs_lookup,
	.create		= ntfs_create,
	.link		= ntfs_link,
	.unlink		= ntfs_unlink,
	.symlink	= ntfs_symlink,
	.mkdir		= ntfs_mkdir,
	.rmdir		= ntfs_rmdir,
	.mknod		= ntfs_mknod,
	.rename		= ntfs_rename,
	.get_inode_acl	= ntfs_get_acl,
	.set_acl	= ntfs_set_acl,
	.setattr	= ntfs_setattr,
	.getattr	= ntfs_getattr,
	.listxattr	= ntfs_listxattr,
	.fiemap		= ntfs_fiemap,
	.fileattr_get	= ntfs_fileattr_get,
	.fileattr_set	= ntfs_fileattr_set,
};

const struct inode_operations ntfs_special_inode_operations = {
	.setattr	= ntfs_setattr,
	.getattr	= ntfs_getattr,
	.listxattr	= ntfs_listxattr,
	.get_inode_acl	= ntfs_get_acl,
	.set_acl	= ntfs_set_acl,
	.fileattr_get	= ntfs_fileattr_get,
	.fileattr_set	= ntfs_fileattr_set,
};

const struct dentry_operations ntfs_dentry_ops = {
	.d_hash		= ntfs_d_hash,
	.d_compare	= ntfs_d_compare,
};

// clang-format on
