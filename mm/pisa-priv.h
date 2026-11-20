/* SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause */
/* PISA internals shared by mm/pisa-*.c. */
#ifndef _MM_PISA_PRIV_H
#define _MM_PISA_PRIV_H

#include <linux/moduleparam.h>
#include <linux/pisa-iommu.h>

#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "pisa."
#include <linux/spinlock.h>

#ifdef CONFIG_PISA

/* Number of order-@order blocks in one PISA page. */
#define PISA_BLOCKS(order)	(1U << (PISA_ORDER - (order)))

/* Publish meta->flags into the pfn2slot array. */
static inline void pisa_pfn2slot_update(const struct pisa_meta *meta)
{
	u32 entry = ((meta->slot + 1) << _PISA_SLOT_SHIFT) |
		    (READ_ONCE(meta->flags) & _PISA_FLAGS_MASK);

	/* Pairs with smp_load_acquire() in pisa_pfn_flags(). */
	smp_store_release(&pisa_pfn2slot[meta->base_pfn >> PISA_ORDER], entry);
}

/*
 * Atomic, because pisa_quarantine_page() sets PISA_QUARANTINED concurrently.
 * PISA_ACTIVE and PISA_DECRYPTED, the only flags read from @pisa_pfn2slot,
 * have one writer at a time, so the copy published below cannot go backwards.
 */
static inline void pisa_meta_set_flags(struct pisa_meta *meta, unsigned long mask)
{
	set_mask_bits(&meta->flags, 0, mask);
	pisa_pfn2slot_update(meta);
}

static inline void pisa_meta_clear_flags(struct pisa_meta *meta, unsigned long mask)
{
	set_mask_bits(&meta->flags, mask, 0);
	pisa_pfn2slot_update(meta);
}

int pisa_meta_ensure_pfn(unsigned long pfn, bool can_block);
void pisa_slots_configure(void);

static inline unsigned long pisa_meta_to_pfn(const struct pisa_meta *meta)
{
	return meta->base_pfn;
}

static inline struct page *pisa_meta_to_page(const struct pisa_meta *meta)
{
	return pfn_to_page(pisa_meta_to_pfn(meta));
}

void pisa_slot_free(struct pisa_meta *meta);

#endif /* CONFIG_PISA */
#endif /* _MM_PISA_PRIV_H */
