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

/*
 * The seals that each kind of file takes.  A directory can always be opened
 * again and changed through itself, with openat(fd, ".") and the like, so it
 * takes F_OFD_SEAL_BENEATH instead of F_OFD_SEAL_REOPEN and F_OFD_SEAL_META.
 */
#define OFD_SEALS_FILE		(F_OFD_SEAL_REOPEN | F_OFD_SEAL_FLAGS | \
				 F_OFD_SEAL_IOCTL | F_OFD_SEAL_META)
#define OFD_SEALS_DIR		(F_OFD_SEAL_FLAGS | F_OFD_SEAL_IOCTL | \
				 F_OFD_SEAL_BENEATH)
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

/* pipe_clear_nowait() changes f_mode without f_lock. */
static void file_set_sealed(struct file *file)
{
	fmode_t fmode = READ_ONCE(file->f_mode);

	do {
	} while (!try_cmpxchg(&file->f_mode, &fmode, fmode | FMODE_SEALED));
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
	unsigned int known = ofd_seals_known(file);

	if (seals & F_OFD_SEAL_ALL)
		seals = (seals & ~F_OFD_SEAL_ALL) | known;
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
	if (seals)
		file_set_sealed(file);
	return 0;
}

/*
 * A seal binds everybody who holds the file, so a task that was only handed
 * the file must not be able to add one.
 */
static bool ofd_seals_may_add(const struct file *file)
{
	const struct cred *opener = file->f_cred;

	return current_cred()->process_cookie == opener->process_cookie ||
	       ns_capable(opener->user_ns, CAP_SYS_ADMIN);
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

	if (!ofd_seals_may_add(file))
		return -EPERM;
	return file_add_seals(file, seals);
}
