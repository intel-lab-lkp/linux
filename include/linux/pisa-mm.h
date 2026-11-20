/* SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause */
/* PISA hooks for mm and the block layer. */
#ifndef _LINUX_PISA_MM_H
#define _LINUX_PISA_MM_H

#include <linux/pisa.h>

#ifdef CONFIG_PISA

bool __pisa_free_page(struct page *page, unsigned int order);

/*
 * ============================================================================
 * MM hooks (every hook starts inline with a static-key check)
 * ============================================================================
 */

/* Hook for __free_pages_prepare() (guarded by @pisa_key). */
static inline bool pisa_free_page(struct page *page, unsigned int order)
{
	if (!pisa_enabled())
		return false;
	guard(rcu)();
	return is_pisa_page(page) && __pisa_free_page(page, order);
}

#else /* !CONFIG_PISA */

static inline bool pisa_free_page(struct page *page, unsigned int order)
{
	return false;
}

#endif /* CONFIG_PISA */
#endif /* _LINUX_PISA_MM_H */
