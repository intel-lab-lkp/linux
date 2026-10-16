/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GENERIC_BITOPS_FFS_H_
#define _ASM_GENERIC_BITOPS_FFS_H_

#include <asm-generic/bitops/ffs-fls-search.h>

/**
 * generic_ffs - find first bit set
 * @x: the word to search
 *
 * This is defined the same way as
 * the libc and compiler builtin ffs routines, therefore
 * differs in spirit from ffz (man ffs).
 */
static inline __attribute_const__ int generic_ffs(int x)
{
	int r = 1;

	if (!x)
		return 0;
	__ffs_fls_unroll(__ffs_step, x, r);
	return r;
}

#ifndef __HAVE_ARCH_FFS
#define ffs(x) generic_ffs(x)
#endif

#endif /* _ASM_GENERIC_BITOPS_FFS_H_ */
