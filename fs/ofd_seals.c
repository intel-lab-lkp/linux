// SPDX-License-Identifier: GPL-2.0
/*
 * Seals on an open file description.
 *
 * A seal takes one kind of control over an open file away from everybody who
 * holds it, and still lets them use the file.  Seals are in struct file, so
 * they bind every descriptor that refers to it, and they are never removed.
 *
 * Documentation/userspace-api/ofd-seals.rst describes the interface.
 */

#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/dcache.h>
#include <linux/fs.h>
#include <linux/ofd_seals.h>
#include <linux/spinlock.h>
#include <linux/user_namespace.h>

static unsigned int ofd_seals_known(const struct dentry *dentry)
{
	if (d_is_dir(dentry))
		return OFD_SEALS_DIR;
	if (S_ISSOCK(d_inode(dentry)->i_mode))
		return OFD_SEALS_SOCK;
	return OFD_SEALS_FILE;
}

/**
 * ofd_seals_valid - check if a file takes some seals, before it's opened
 * @dentry: the file
 * @seals: F_OFD_SEAL_* values
 *
 * Return: true if file_add_seals() is going to accept @seals.
 */
bool ofd_seals_valid(const struct dentry *dentry, unsigned int seals)
{
	return !(seals & ~ofd_seals_known(dentry));
}

/**
 * file_add_seals - add seals to an open file
 * @file: the open file
 * @seals: F_OFD_SEAL_* values
 *
 * This does not check if the current task may seal @file.
 *
 * Return: 0 on success, or -EINVAL if @file does not take one of @seals.
 */
int file_add_seals(struct file *file, unsigned int seals)
{
	unsigned int known = ofd_seals_known(file->f_path.dentry);

	if (seals & ~known)
		return -EINVAL;

	/*
	 * Opening the file again gives an open file without seals, so the other
	 * seals need F_OFD_SEAL_REOPEN, or F_OFD_SEAL_BENEATH for a directory.
	 */
	if (seals)
		seals |= (F_OFD_SEAL_REOPEN | F_OFD_SEAL_BENEATH) & known;

	guard(spinlock)(&file->f_lock);
	WRITE_ONCE(file->f_seals, file->f_seals | seals);
	return 0;
}

/*
 * A file that can be opened again gets its seals from openat2(), which gives the
 * caller an open file that nobody else uses yet.  Only the others are sealed in
 * place: sockets, devices, which may be another one the next time, and anonymous
 * inodes, such as an eventfd.
 */
static bool ofd_seals_in_place(const struct inode *inode)
{
	return IS_ANON_FILE(inode) || S_ISSOCK(inode->i_mode) ||
	       S_ISCHR(inode->i_mode);
}

/*
 * A seal binds everybody who holds the file.  So a task that was only handed the
 * file must not be able to add one, and neither must the program that opened it
 * once it has dropped privileges, because others may use the file with them.
 */
static bool ofd_seals_may_add(const struct file *file)
{
	const struct cred *opener = file->f_cred, *cred = current_cred();

	if (cred->process_cookie == opener->process_cookie &&
	    cred->user_ns == opener->user_ns &&
	    uid_eq(cred->euid, opener->euid) &&
	    gid_eq(cred->egid, opener->egid) &&
	    cap_issubset(opener->cap_permitted, cred->cap_permitted))
		return true;
	return ns_capable(opener->user_ns, CAP_SYS_ADMIN);
}

/**
 * ofd_seals_fcntl - F_OFD_ADD_SEALS and F_OFD_GET_SEALS
 * @file: the open file
 * @cmd: the command
 * @seals: the seals that F_OFD_ADD_SEALS adds
 *
 * Return: the seals of @file for F_OFD_GET_SEALS, or 0 for F_OFD_ADD_SEALS, or
 * a negative errno.
 */
long ofd_seals_fcntl(struct file *file, unsigned int cmd, unsigned int seals)
{
	if (cmd == F_OFD_GET_SEALS)
		return READ_ONCE(file->f_seals);

	if (!ofd_seals_in_place(file_inode(file)))
		return -EOPNOTSUPP;
	if (!ofd_seals_may_add(file))
		return -EPERM;
	return file_add_seals(file, seals);
}
