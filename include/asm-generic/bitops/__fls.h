/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GENERIC_BITOPS___FLS_H_
#define _ASM_GENERIC_BITOPS___FLS_H_

#include <asm/types.h>
#include <asm-generic/bitops/ffs-fls-search.h>

/**
 * generic___fls - find last (most-significant) set bit in a long word
 * @word: the word to search
 *
 * Undefined if no set bit exists, so code should check against 0 first.
 */
static __always_inline __attribute_const__ unsigned int generic___fls(unsigned long word)
{
	unsigned int num = BITS_PER_LONG - 1;

	__ffs_fls_unroll(__fls_step, word, num);
	return num;
}

#ifndef __HAVE_ARCH___FLS
#define __fls(word) generic___fls(word)
#endif

#endif /* _ASM_GENERIC_BITOPS___FLS_H_ */
