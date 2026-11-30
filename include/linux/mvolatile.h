/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_MVOLATILE_H
#define _LINUX_MVOLATILE_H

#include <linux/jump_label.h>
#include <linux/mm_types.h>

/**
 * enum purge_result - outcome of purge_volatile_folio()
 * @PURGE_NONE: not purgeable, reclaim the folio normally (still locked).
 * @PURGE_RETRY: purgeable, but a transient reference prevented the purge;
 *	keep the folio for a later attempt (still locked).
 * @PURGE_DONE: purged; the folio is unlocked, out of the swap cache and its
 *	refcount is frozen to zero.
 */
enum purge_result {
	PURGE_NONE,
	PURGE_RETRY,
	PURGE_DONE,
};

/* mm/mvolatile.o is built only for 64BIT && MMU, see mm/Makefile. */
#if defined(CONFIG_64BIT) && defined(CONFIG_MMU)
DECLARE_STATIC_KEY_FALSE(volatile_ranges_key);

int madvise_volatile(struct mm_struct *mm, unsigned long start,
		     unsigned long end, int behavior);
enum purge_result __purge_volatile_folio(struct folio *folio);

static inline enum purge_result purge_volatile_folio(struct folio *folio)
{
	if (!static_branch_unlikely(&volatile_ranges_key))
		return PURGE_NONE;
	return __purge_volatile_folio(folio);
}
#else
static inline int madvise_volatile(struct mm_struct *mm, unsigned long start,
				   unsigned long end, int behavior)
{
	return -EINVAL;
}
static inline enum purge_result purge_volatile_folio(struct folio *folio)
{
	return PURGE_NONE;
}
#endif

#endif /* _LINUX_MVOLATILE_H */
