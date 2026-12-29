/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_CONTAINER_OF_H
#define _LINUX_CONTAINER_OF_H

#include <linux/build_bug.h>
#include <linux/stddef.h>

#define __member_of(T, m)	(((T *)0)->m)
#define typeof_member(T, m)	typeof(__member_of(T, m))

/**
 * container_of - cast a member of a structure out to the containing structure
 * @ptr:	the pointer to the member.
 * @type:	the type of the container struct this is embedded in.
 * @member:	the name of the member within the struct.
 *
 * WARNING: any const qualifier of @ptr is lost.
 * Do not use container_of() in new code.
 */
#define container_of(ptr, type, member) ({				\
	static_assert(__same_type(*(ptr), typeof_member(type, member)) || \
		      __same_type(*(ptr), void),			\
		      "pointer type mismatch in container_of()");	\
	(type *)((void *)(ptr) - offsetof(type, member)); })

/*
 * __copy_pointee_quals2 - copy qualifiers from a pointer type
 *			   onto two target pointee types
 * @src_ptr_t:	qualified pointer type to inspect.
 * @src_t:	qualified pointee type of @src_ptr_t.
 * @dst_t_1:	first target pointee type.
 * @dst_t_2:	second target pointee type.
 *
 * Evaluates to type of an anonymous struct:
 * `struct {
 *   @dst_t_1 [const] [volatile] *_1;
 *   @dst_t_2 [const] [volatile] *_2;
 * }`
 */
#define __copy_pointee_quals2(src_ptr_t, src_t, dst_t_1, dst_t_2)		\
	typeof(*_Generic(((src_ptr_t)0),					\
	src_t const *: _Generic(((src_ptr_t)0),					\
		src_t volatile *: ((struct { dst_t_1 const volatile *_1;	\
					     dst_t_2 const volatile *_2; } *)0),\
		default         : ((struct { dst_t_1 const          *_1;	\
					     dst_t_2 const          *_2; } *)0)	\
	),									\
	default      : _Generic(((src_ptr_t)0),					\
		src_t volatile *: ((struct { dst_t_1       volatile *_1;	\
					     dst_t_2       volatile *_2; } *)0),\
		default         : ((struct { dst_t_1                *_1;	\
					     dst_t_2                *_2; } *)0)	\
	)))

/*
 * __container_of_const - internal helper for container_of_const()
 *
 * Uses `1 ? _mptr : &__member_of(...)` to form the composite pointer type,
 * merging pointee qualifiers from both @mptr and @container (including void *).
 * __copy_pointee_quals2 then propagates those qualifiers onto both the returned
 * container pointer (_1) and the intermediate void * (_2) so pointer
 * arithmetic preserves qualifiers cleanly under -Wcast-qual.
 */
#define __container_of_const(_mptr, _cont_t, _comp_mptr_t, _comp_m_t,		\
			     _qcont_qvoid_t, mptr, container, member)		\
({										\
	__auto_type _mptr = (mptr);						\
	typedef typeof(container) _cont_t;					\
	static_assert(__same_type(*_mptr, typeof_member(_cont_t, member)) ||	\
		      __same_type(*_mptr, void),				\
		      "pointer type mismatch in container_of()");		\
	typedef typeof(1 ? _mptr : &__member_of(_cont_t, member))		\
		_comp_mptr_t;							\
	typedef typeof(*(_comp_mptr_t)0)					\
		_comp_m_t;							\
	typedef __copy_pointee_quals2(_comp_mptr_t, _comp_m_t, _cont_t, void)	\
		_qcont_qvoid_t;							\
	(typeof_member(_qcont_qvoid_t, _1))(					\
		(typeof_member(_qcont_qvoid_t, _2))_mptr			\
			- offsetof(_cont_t, member)				\
	);									\
})

/**
 * container_of_const - cast a member of a structure out to the containing
 *			structure and preserve qualifiers of the pointer
 * @ptr:		the pointer to the member.
 * @type:		the type of the container struct this is embedded in,
 *			or an expression of that type.
 * @member:		the name of the member within the struct.
 *
 * Evaluates and expands @ptr and @type once, preserves qualifiers from both
 * onto the returned pointer.
 *
 * Always prefer container_of_const() instead of container_of() in new code.
 */
#define container_of_const(ptr, type, member)					\
	__container_of_const(__UNIQUE_ID(mptr), __UNIQUE_ID(cont_t),		\
			     __UNIQUE_ID(comp_mptr_t), __UNIQUE_ID(comp_m_t),	\
			     __UNIQUE_ID(qcont_qvoid_t), ptr, type, member)

#endif	/* _LINUX_CONTAINER_OF_H */
