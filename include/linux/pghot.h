/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_PGHOT_H
#define _LINUX_PGHOT_H

#ifdef CONFIG_PGHOT
#include <linux/mmzone.h>

#define KMIGRATED_SLEEP_MS_MIN		50
#define KMIGRATED_SLEEP_MS_DEFAULT	100
#define KMIGRATED_SLEEP_MS_MAX		1000

#define KMIGRATED_BATCH_NR_MIN		1
#define KMIGRATED_BATCH_NR_DEFAULT	64
#define KMIGRATED_BATCH_NR_MAX		512

/*
 * Per-PFN migration record (phi_t) layout and unit conventions
 * ------------------------------------------------------------
 * The per-PFN record is of 4 bytes wide (u32)
 *
 *   u32: [ ready:1 | reserved:21 | nid:10 ]  bits 31..0
 *
 * Fields:
 *   nid   - promotion target node
 *   ready - MSB (PGHOT_MIGRATE_READY); marks the page ready for promotion.
 */

#define PGHOT_MIGRATE_READY		31

#define PGHOT_NID_WIDTH			10
#define PGHOT_NID_SHIFT			0
#define PGHOT_NID_MASK			GENMASK(PGHOT_NID_WIDTH - 1, 0)
#define PGHOT_NID_MAX			((1 << PGHOT_NID_WIDTH) - 1)

typedef u32 phi_t;

/*
 * The target nid is packed into PGHOT_NID_WIDTH bits of the u32 record, so
 * MAX_NUMNODES must fit or nids would be silently truncated at runtime.
 */
static_assert(MAX_NUMNODES <= (1 << PGHOT_NID_WIDTH),
	      "pghot nid field too narrow for MAX_NUMNODES");

#define PGHOT_SECTION_HOT_BIT		0

/*
 * Migrate-ready PFNs are tracked per sub-section: one bit per 512-page chunk
 * (2MB with 4K pages), so kmigrated walks only the chunks that hold them.
 */
#define PGHOT_SUBSECTION_PAGES_SHIFT	9
#define PGHOT_SUBSECTION_SHIFT		MIN(PGHOT_SUBSECTION_PAGES_SHIFT, \
					    PFN_SECTION_SHIFT)
#define PGHOT_SUBSECTION_PAGES		BIT(PGHOT_SUBSECTION_SHIFT)
#define PGHOT_SUBSECTIONS		(PAGES_PER_SECTION >> PGHOT_SUBSECTION_SHIFT)

static inline unsigned long pghot_subsection_idx(unsigned long pfn)
{
	return (pfn % PAGES_PER_SECTION) >> PGHOT_SUBSECTION_SHIFT;
}

/**
 * struct pghot_hot_map - per-section migration record
 * @rcu:   used to free the map after an RCU grace period via call_rcu().
 * @flags: section-level flags; currently only PGHOT_SECTION_HOT_BIT, set
 *         when the section contains at least one migrate-ready PFN
 *         and consumed by the kmigrated thread.
 * @hot_subsections: one bit per sub-section, set when it holds a migrate-ready
 *         page. kmigrated walks only the set bits.
 * @phi:   per-PFN migration records, PAGES_PER_SECTION entries. Allocated
 *         separately so the array size stays a power of two.
 *
 * Referenced from struct mem_section through an RCU-protected pointer
 * (mem_section->hot_map). Readers must dereference ->hot_map under
 * rcu_read_lock() and updaters must use the RCU pointer accessors.
 */
struct pghot_hot_map {
	struct rcu_head rcu;
	unsigned long flags;
	unsigned long hot_subsections[BITS_TO_LONGS(PGHOT_SUBSECTIONS)];
	phi_t *phi;
};

int pghot_request_promotion(unsigned long pfn, int nid);
#else
/* pghot not built in; request not accepted */
static inline int pghot_request_promotion(unsigned long pfn, int nid)
{
	return -EINVAL;
}
#endif /* CONFIG_PGHOT */
#endif /* _LINUX_PGHOT_H */
