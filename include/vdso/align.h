/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __VDSO_ALIGN_H
#define __VDSO_ALIGN_H

#include <vdso/const.h>

/* @a is a power of 2 value */
#define ALIGN(x, a)		__ALIGN_KERNEL((x), (a))
#define ALIGN_DOWN(x, a)	__ALIGN_KERNEL((x) - ((a) - 1), (a))
#define __ALIGN_MASK(x, mask)	__ALIGN_KERNEL_MASK((x), (mask))

/*
 * Only the distance to the boundary is computed as an integer. Applying it
 * to the original pointer, instead of casting the aligned integer back to a
 * pointer, lets the compiler keep track of the object being pointed into, so
 * __builtin_object_size() and __builtin_dynamic_object_size() still work on
 * the result. @p must be a pointer: use ALIGN() for integers such as
 * dma_addr_t.
 *
 * PTR_ALIGN_DOWN() keeps the integer round trip on purpose: its result often
 * points before the start of the object that @p points into (the start of
 * the page holding it, for example), which must not be bounds checked
 * against that object.
 */
#define PTR_ALIGN(p, a)							\
({									\
	typeof(p) __ptr_align_p = (p);					\
	unsigned long __ptr_align_v = (unsigned long)__ptr_align_p;	\
									\
	(__force typeof(p))((void __force *)__ptr_align_p +		\
			    (ALIGN(__ptr_align_v, (a)) - __ptr_align_v)); \
})
#define PTR_ALIGN_DOWN(p, a)	((typeof(p))ALIGN_DOWN((unsigned long)(p), (a)))
#define IS_ALIGNED(x, a)		(((x) & ((typeof(x))(a) - 1)) == 0)

#endif	/* __VDSO_ALIGN_H */
