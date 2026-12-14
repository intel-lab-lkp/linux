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
#include <linux/uidgid.h>
#include <linux/user_namespace.h>

/*
 * The seals that each kind of file takes.  A directory can always be opened
 * again and changed through itself, with openat(fd, ".") and the like, so it
 * takes F_OFD_SEAL_BENEATH instead of F_OFD_SEAL_REOPEN and F_OFD_SEAL_META.
 */
#define OFD_SEALS_FILE		(F_OFD_SEAL_REOPEN | F_OFD_SEAL_FLAGS | \
				 F_OFD_SEAL_IOCTL | F_OFD_SEAL_META | \
				 F_OFD_SEAL_SEAL)
#define OFD_SEALS_DIR		(F_OFD_SEAL_FLAGS | F_OFD_SEAL_IOCTL | \
				 F_OFD_SEAL_SEAL | F_OFD_SEAL_BENEATH)
#define OFD_SEALS_SOCK		(OFD_SEALS_FILE | F_OFD_SEAL_ADDR | \
				 F_OFD_SEAL_SOCKOPT)

static unsigned int ofd_seals_known(const struct file *file)
{
	if (d_is_dir(file->f_path.dentry))
		return OFD_SEALS_DIR;
	if (S_ISSOCK(file_inode(file)->i_mode))
		return OFD_SEALS_SOCK;
	return OFD_SEALS_FILE;
}

/**
 * file_add_seals - add seals to an open file
 * @file: the open file
 * @seals: F_OFD_SEAL_* values
 *
 * This does not check if the current task may seal @file.
 *
 * Return: 0 on success, -EINVAL if @file does not take one of @seals, or -EPERM
 * if F_OFD_SEAL_SEAL keeps a seal from being added.
 */
int file_add_seals(struct file *file, unsigned int seals)
{
	unsigned int known = ofd_seals_known(file);
	unsigned int old;

	if (seals & F_OFD_SEAL_ALL) {
		if (!known)
			return -EINVAL;
		seals = (seals & ~F_OFD_SEAL_ALL) | known;
	}
	if (seals & ~known)
		return -EINVAL;

	/*
	 * Opening the file again gives an open file without seals, so the other
	 * seals need F_OFD_SEAL_REOPEN, or F_OFD_SEAL_BENEATH for a directory.
	 * F_OFD_SEAL_SEAL alone only protects this open file from being sealed.
	 */
	if (seals & ~F_OFD_SEAL_SEAL)
		seals |= (F_OFD_SEAL_REOPEN | F_OFD_SEAL_BENEATH) & known;

	guard(spinlock)(&file->f_lock);
	old = file->f_seals;
	if ((old & F_OFD_SEAL_SEAL) && (seals & ~old))
		return -EPERM;
	WRITE_ONCE(file->f_seals, old | seals);
	return 0;
}

/*
 * A seal binds everybody who holds the file, so a task that was only handed
 * the file must not be able to add one.
 */
static bool ofd_seals_may_add(const struct file *file)
{
	const struct cred *opener = file->f_cred;

	return uid_eq(current_fsuid(), opener->fsuid) ||
	       ns_capable(opener->user_ns, CAP_SYS_ADMIN);
}

static unsigned int file_get_seals(const struct file *file)
{
	unsigned int seals = READ_ONCE(file->f_seals);
	unsigned int known = ofd_seals_known(file);

	if (known && (seals & known) == known)
		seals |= F_OFD_SEAL_ALL;
	return seals;
}

/**
 * ofd_seals_fcntl - F_ADD_SEALS with F_SEAL_OFD
 * @file: the open file
 * @arg: the argument of fcntl()
 *
 * Return: all seals of @file on success, or a negative errno.
 */
long ofd_seals_fcntl(struct file *file, unsigned int arg)
{
	unsigned int seals = arg & ~F_SEAL_OFD;
	int err;

	if (seals) {
		if (!ofd_seals_may_add(file))
			return -EPERM;
		err = file_add_seals(file, seals);
		if (err)
			return err;
	}
	return file_get_seals(file);
}
