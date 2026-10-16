/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_GENERIC_BITOPS_FFS_FLS_SEARCH_H_
#define _ASM_GENERIC_BITOPS_FFS_FLS_SEARCH_H_

#include <linux/unroll.h>

/*
 * Steps of a binary search for the first or last set bit of a word
 * @i: the step number, from 0
 * @x: the word, a local variable that the steps shift in place
 * @n: the result, a local variable that the steps adjust in place
 *
 * Step @i looks at the low (__ffs_step) or high (__fls_step)
 * __ffs_fls_shift(@i, @x) bits of @x: half of its width, then a quarter,
 * and so on. If they are all zero, the step shifts them out of @x and adds
 * their number to @n (__ffs_step) or subtracts it (__fls_step). @x is
 * shifted before @n is adjusted: the next step tests @x, while @n is only
 * needed at the end. The masks are computed in the type of @x.
 *
 * UNROLL() expands the steps in the preprocessor, so every shift and mask
 * is an integer constant expression, as in a hand-written search. It puts
 * the steps next to each other with nothing in between, hence the braces.
 */
#define __ffs_fls_shift(i, x)	((int)sizeof(x) * 8 >> ((i) + 1))
#define __ffs_mask(i, x)	(((typeof(x))1 << __ffs_fls_shift(i, x)) - 1)
#define __fls_mask(i, x)	((typeof(x))~(~(typeof(x))0 >> __ffs_fls_shift(i, x)))

#define __ffs_step(i, x, n)						\
	{								\
		if (!((x) & __ffs_mask(i, x))) {			\
			(x) >>= __ffs_fls_shift(i, x);			\
			(n) += __ffs_fls_shift(i, x);			\
		}							\
	}

#define __fls_step(i, x, n)						\
	{								\
		if (!((x) & __fls_mask(i, x))) {			\
			(x) <<= __ffs_fls_shift(i, x);			\
			(n) -= __ffs_fls_shift(i, x);			\
		}							\
	}

/*
 * Six steps cover a 64-bit word. UNROLL() needs a literal count, which
 * cannot be derived from sizeof(@x), so expand the most it supports. Steps
 * past the width of @x shift by 0 and are optimized away.
 */
#define __ffs_fls_unroll(step, x, n)	UNROLL(20, step, x, n)

#endif /* _ASM_GENERIC_BITOPS_FFS_FLS_SEARCH_H_ */
