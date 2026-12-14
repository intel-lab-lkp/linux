/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_OFD_SEALS_H
#define _LINUX_OFD_SEALS_H

#include <linux/compiler.h>
#include <linux/fs.h>
#include <uapi/linux/ofd_seals.h>

/**
 * file_sealed - check if an open file has a seal
 * @file: the open file
 * @seals: F_OFD_SEAL_* values
 *
 * Return: true if @file has any of @seals.
 */
static inline bool file_sealed(const struct file *file, unsigned int seals)
{
	return READ_ONCE(file->f_seals) & seals;
}

int file_add_seals(struct file *file, unsigned int seals);
long ofd_seals_fcntl(struct file *file, unsigned int arg);

#endif /* _LINUX_OFD_SEALS_H */
