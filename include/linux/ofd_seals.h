/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_OFD_SEALS_H
#define _LINUX_OFD_SEALS_H

#include <linux/compiler.h>
#include <linux/fcntl.h>
#include <linux/fs.h>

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

/**
 * file_sealed - check if an open file has a seal
 * @file: the open file
 * @seals: F_OFD_SEAL_* values
 *
 * Return: true if @file has any of @seals.
 */
static inline bool file_sealed(const struct file *file, unsigned int seals)
{
	return unlikely(READ_ONCE(file->f_seals) & seals);
}

bool ofd_seals_valid(const struct dentry *dentry, unsigned int seals);
int file_add_seals(struct file *file, unsigned int seals);
long ofd_seals_fcntl(struct file *file, unsigned int cmd, unsigned int seals);

#endif /* _LINUX_OFD_SEALS_H */
