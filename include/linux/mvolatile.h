/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_MVOLATILE_H
#define _LINUX_MVOLATILE_H

#include <linux/mm_types.h>

#ifdef CONFIG_64BIT
int madvise_volatile(struct mm_struct *mm, unsigned long start,
		     unsigned long end, int behavior);
#else
static inline int madvise_volatile(struct mm_struct *mm, unsigned long start,
				   unsigned long end, int behavior)
{
	return -EINVAL;
}
#endif

#endif /* _LINUX_MVOLATILE_H */
