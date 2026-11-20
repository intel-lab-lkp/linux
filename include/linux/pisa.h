/* SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause */
/* PISA core definitions and inline hooks. See Documentation/core-api/pisa.rst. */
#ifndef _LINUX_PISA_H
#define _LINUX_PISA_H

#include <linux/types.h>
#include <linux/bitops.h>
#include <linux/dma-mapping.h>
#include <linux/jump_label.h>
#include <linux/mm.h>
#include <linux/uaccess.h>
#include <linux/rcupdate.h>

#ifdef CONFIG_PISA

/* PISA page geometry (log2 byte size and base-page order). */
#define PISA_SHIFT		21U
#define PISA_ORDER		(PISA_SHIFT - PAGE_SHIFT)

/*
 * Physical address bits covered by @pisa_pfn2slot. KASAN_VMALLOC populates
 * shadow for the whole table KVA up front, so cover 49 bits (1GB of KVA) there.
 */
#define _PISA_PHYS_BITS		(IS_ENABLED(CONFIG_KASAN_VMALLOC) ? 49U : 57U)
#define _PISA_MAX_FRAMES	(1UL << (_PISA_PHYS_BITS - PISA_SHIFT))

/*
 * @pisa_pfn2slot is indexed by PISA frame (pfn >> PISA_ORDER). Each u32 entry
 * packs the page's status flags in the low _PISA_SLOT_SHIFT bits and the
 * 1-based compact metadata slot index (into @pisa_meta_array) in the upper
 * bits. Unbacked physical ranges point to the read-only zero page.
 */
#define _PISA_SLOT_SHIFT	3U	/* low bits reserved for PISA_* flags */
#define _PISA_FLAGS_MASK	((1U << _PISA_SLOT_SHIFT) - 1)
enum {
	_PISA_ACTIVE,
	_PISA_QUARANTINED,
};

#define PISA_ACTIVE		BIT(_PISA_ACTIVE)	/* set up as a PISA page, not retired yet */
#define PISA_QUARANTINED	BIT(_PISA_QUARANTINED)	/* IOMMU unmap failed: never reuse */

/*
 * Static keys guarding all kernel hooks:
 * - @pisa_key: enabled on first device opt-in (pisa_meta_init()).
 * - @pisa_recycle_check_key: enabled when pisa.compact or pisa.target_usage_percent > 0.
 */
DECLARE_STATIC_KEY_FALSE(pisa_key);
DECLARE_STATIC_KEY_FALSE(pisa_recycle_check_key);

extern u32 *pisa_pfn2slot;

int pisa_meta_init(void);
bool __pisa_page_can_recycle(const struct page *page);

static inline bool pisa_enabled(void)
{
	return static_branch_unlikely(&pisa_key);
}

static inline u32 pisa_pfn_flags(unsigned long pfn)
{
	unsigned long frame = pfn >> PISA_ORDER;
	u32 val;

	if (!pisa_enabled() || unlikely(frame >= _PISA_MAX_FRAMES))
		return 0;
	/*
	 * A fault means that memory hotplug is replacing the page tables of
	 * this part of @pisa_pfn2slot (break-before-make): no RAM, so no PISA
	 * page, was there. The entry is published by smp_store_release() in
	 * pisa_pfn2slot_update(); what a reader does with it depends on its value.
	 */
	__get_kernel_nofault(&val, &pisa_pfn2slot[frame], u32, fault);
	return val;
fault:
	return 0;
}

/*
 * ============================================================================
 * Kernel hooks (every hook starts inline with a static-key check)
 * ============================================================================
 */

/* PFN / page / physical / virtual membership checks (guarded by @pisa_key). */
static inline bool is_pisa_pfn(unsigned long pfn)
{
	return pisa_pfn_flags(pfn) & PISA_ACTIVE;
}

static inline bool is_pisa_page(const struct page *page)
{
	return is_pisa_pfn(page_to_pfn(page));
}

static inline bool is_pisa_phys(phys_addr_t phys)
{
	return is_pisa_pfn(phys >> PAGE_SHIFT);
}

static inline struct page *pisa_virt_to_page(const void *addr)
{
	struct page *page;

	if (!pisa_enabled() || !addr)
		return NULL;
	page = virt_to_page(addr);
	return is_pisa_page(page) ? page : NULL;
}

/* Hook for skb_page_frag_refill() and __pisa_free_page() (@pisa_recycle_check_key). */
static inline bool pisa_page_can_recycle(const struct page *page)
{
	return !static_branch_unlikely(&pisa_recycle_check_key) ||
	       __pisa_page_can_recycle(page);
}

#else /* !CONFIG_PISA */

static inline int pisa_meta_init(void) { return -EOPNOTSUPP; }
static inline bool pisa_enabled(void) { return false; }
static inline bool is_pisa_pfn(unsigned long pfn) { return false; }
static inline bool is_pisa_page(const struct page *page) { return false; }
static inline bool is_pisa_phys(phys_addr_t phys) { return false; }
static inline struct page *pisa_virt_to_page(const void *addr) { return NULL; }

static inline bool pisa_page_can_recycle(const struct page *page)
{
	return true;
}

#endif /* CONFIG_PISA */
#endif /* _LINUX_PISA_H */
