/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2020 ARM Ltd.
 */
#ifndef __ASM_MTE_H
#define __ASM_MTE_H

#include <asm/compiler.h>
#include <asm/mte-def.h>

#ifndef __ASSEMBLER__

#include <linux/bitfield.h>
#include <linux/page-flags.h>
#include <linux/sched.h>
#include <linux/static_key.h>
#include <linux/types.h>

#include <asm/barrier.h>
#include <asm/cpufeature.h>
#include <asm/cputype.h>
#include <asm/pgtable-types.h>
#include <asm/sysreg.h>

void mte_clear_page_tags(void *addr);
unsigned long mte_copy_tags_from_user(void *to, const void __user *from,
				      unsigned long n);
unsigned long mte_copy_tags_to_user(void __user *to, void *from,
				    unsigned long n);
void mte_save_page_tags(const void *page_addr, void *tag_storage);
void mte_restore_page_tags(void *page_addr, const void *tag_storage);
void mte_invalidate_tags(int type, pgoff_t offset);
void mte_invalidate_tags_area(int type);
void *mte_allocate_tag_storage(void);
void mte_free_tag_storage(char *storage);

#ifdef CONFIG_ARM64_MTE_KERNEL
DECLARE_STATIC_KEY_FALSE(mte_sync_or_asymm_mode);
DECLARE_STATIC_KEY_FALSE(mte_async_or_asymm_mode);

static inline bool system_uses_sync_mte_faults(void)
{
	return static_branch_unlikely(&mte_sync_or_asymm_mode);
}

static inline bool system_uses_async_mte_faults(void)
{
	return static_branch_unlikely(&mte_async_or_asymm_mode);
}

void mte_enable_kernel_sync(void);
void mte_enable_kernel_async(void);
void mte_enable_kernel_asymm(void);
int mte_enable_kernel_store_only(void);
#else
static inline bool system_uses_sync_mte_faults(void)
{
	return false;
}

static inline bool system_uses_async_mte_faults(void)
{
	return false;
}
#endif

static inline bool system_uses_mte(void)
{
	return system_uses_sync_mte_faults() || system_uses_async_mte_faults();
}

static __always_inline bool __mte_get_reset_tfsr(void)
{
	u64 tfsr_el1 = read_sysreg_s(SYS_TFSR_EL1);

	if (likely(!(tfsr_el1 & SYS_TFSR_EL1_TF1)))
		return false;

	/*
	 * Note: isb() is not required after this direct write
	 * because there is no indirect read subsequent to it
	 * (per ARM DDI 0487F.c table D13-1).
	 */
	write_sysreg_s(0, SYS_TFSR_EL1);

	return true;
}

static __always_inline bool mte_get_reset_tfsr(void)
{
	/*
	 * The barriers are required to guarantee that the indirect writes
	 * to TFSR_EL1 are synchronized before we report the state.
	 */
	dsb(nsh);
	isb();

	return __mte_get_reset_tfsr();
}

static inline bool task_uses_sync_mte_faults(struct task_struct *task)
{
	if (!system_supports_mte())
		return false;

	/* TCF0[0] is set for both synchronous (0b01) and asymmetric (0b11). */
	return task->thread.sctlr_user & (1UL << SCTLR_EL1_TCF0_SHIFT);
}

/*
 * Assign allocation tags for a region of memory (and optionally zero it).
 * Note: The address must be non-NULL and MTE_GRANULE_SIZE aligned and
 * size must be MTE_GRANULE_SIZE aligned.
 */
#define __mte_tag_range(addr, size, tag, stg_post, dc_gva)		\
do {									\
	u64 curr, mask, dczid, dczid_bs, dczid_dzp, end1, end2, end3;	\
	/* Read DC G(Z)VA block size from the system register. */	\
	dczid = read_cpuid(DCZID_EL0);					\
	dczid_bs = 4ul << (dczid & 0xf);				\
	dczid_dzp = (dczid >> 4) & 1;					\
	curr = (u64)mte_tagged(addr, tag);				\
	mask = dczid_bs - 1;						\
	/* STG/STZG up to the end of the first block. */		\
	end1 = curr | mask;						\
	end3 = curr + size;						\
	/* DC GVA / GZVA in [end1, end2) */				\
	end2 = end3 & ~mask;						\
	/* STG on first block is faster than alignment check + branch.*/\
	if (!dczid_dzp && size >= 2 * dczid_bs) {			\
		/* Post-condition saves one branch in each loop. */	\
		do {							\
			curr = stg_post(curr);				\
		} while (curr < end1);					\
									\
		do {							\
			dc_gva(curr);					\
			curr += dczid_bs;				\
		} while (curr < end2);					\
	}								\
	while (curr < end3)						\
		curr = stg_post(curr);					\
} while (0)

static inline void mte_tag_range(void *addr, size_t size, u8 tag)
{
	__mte_tag_range(addr, size, tag, __stg_post, __dc_gva);
}

static inline void mte_tag_and_zero_range(void *addr, size_t size, u8 tag)
{
	__mte_tag_range(addr, size, tag, __stzg_post, __dc_gzva);
}
#undef __mte_tag_range

#ifdef CONFIG_ARM64_MTE

/* track which pages have valid allocation tags */
#define PG_mte_tagged	PG_arch_2
/* simple lock to avoid multiple threads tagging the same page */
#define PG_mte_lock	PG_arch_3

static inline void set_page_mte_tagged(struct page *page)
{
	VM_WARN_ON_ONCE(folio_test_hugetlb(page_folio(page)));

	/*
	 * Ensure that the tags written prior to this function are visible
	 * before the page flags update.
	 */
	smp_wmb();
	set_bit(PG_mte_tagged, &page->flags.f);
}

static inline bool page_mte_tagged(struct page *page)
{
	bool ret = test_bit(PG_mte_tagged, &page->flags.f);

	VM_WARN_ON_ONCE(folio_test_hugetlb(page_folio(page)));

	/*
	 * If the page is tagged, ensure ordering with a likely subsequent
	 * read of the tags.
	 */
	if (ret)
		smp_rmb();
	return ret;
}

/*
 * Lock the page for tagging and return 'true' if the page can be tagged,
 * 'false' if already tagged. PG_mte_tagged is never cleared and therefore the
 * locking only happens once for page initialisation.
 *
 * The page MTE lock state:
 *
 *   Locked:	PG_mte_lock && !PG_mte_tagged
 *   Unlocked:	!PG_mte_lock || PG_mte_tagged
 *
 * Acquire semantics only if the page is tagged (returning 'false').
 */
static inline bool try_page_mte_tagging(struct page *page)
{
	VM_WARN_ON_ONCE(folio_test_hugetlb(page_folio(page)));

	if (!test_and_set_bit(PG_mte_lock, &page->flags.f))
		return true;

	/*
	 * The tags are either being initialised or may have been initialised
	 * already. Check if the PG_mte_tagged flag has been set or wait
	 * otherwise.
	 */
	smp_cond_load_acquire(&page->flags.f, VAL & (1UL << PG_mte_tagged));

	return false;
}

void mte_zero_clear_page_tags(void *addr);
void mte_sync_tags(pte_t pte, unsigned int nr_pages);
void mte_copy_page_tags(void *kto, const void *kfrom);
void mte_thread_init_user(void);
void mte_thread_switch(struct task_struct *next);
void mte_cpu_setup(void);
void mte_suspend_enter(void);
void mte_suspend_exit(void);
long set_mte_ctrl(struct task_struct *task, unsigned long arg);
long get_mte_ctrl(struct task_struct *task);
int mte_ptrace_copy_tags(struct task_struct *child, long request,
			 unsigned long addr, unsigned long data);
size_t mte_probe_user_range(const char __user *uaddr, size_t size);

#else /* CONFIG_ARM64_MTE */

/* unused if !CONFIG_ARM64_MTE, silence the compiler */
#define PG_mte_tagged	0

static inline void set_page_mte_tagged(struct page *page)
{
}
static inline bool page_mte_tagged(struct page *page)
{
	return false;
}
static inline bool try_page_mte_tagging(struct page *page)
{
	return false;
}
static inline void mte_zero_clear_page_tags(void *addr)
{
}
static inline void mte_sync_tags(pte_t pte, unsigned int nr_pages)
{
}
static inline void mte_copy_page_tags(void *kto, const void *kfrom)
{
}
static inline void mte_thread_init_user(void)
{
}
static inline void mte_thread_switch(struct task_struct *next)
{
}
static inline void mte_suspend_enter(void)
{
}
static inline void mte_suspend_exit(void)
{
}
static inline long set_mte_ctrl(struct task_struct *task, unsigned long arg)
{
	return 0;
}
static inline long get_mte_ctrl(struct task_struct *task)
{
	return 0;
}
static inline int mte_ptrace_copy_tags(struct task_struct *child,
				       long request, unsigned long addr,
				       unsigned long data)
{
	return -EIO;
}

#endif /* CONFIG_ARM64_MTE */

#if defined(CONFIG_HUGETLB_PAGE) && defined(CONFIG_ARM64_MTE)
static inline void folio_set_hugetlb_mte_tagged(struct folio *folio)
{
	VM_WARN_ON_ONCE(!folio_test_hugetlb(folio));

	/*
	 * Ensure that the tags written prior to this function are visible
	 * before the folio flags update.
	 */
	smp_wmb();
	set_bit(PG_mte_tagged, &folio->flags.f);

}

static inline bool folio_test_hugetlb_mte_tagged(struct folio *folio)
{
	bool ret = test_bit(PG_mte_tagged, &folio->flags.f);

	VM_WARN_ON_ONCE(!folio_test_hugetlb(folio));

	/*
	 * If the folio is tagged, ensure ordering with a likely subsequent
	 * read of the tags.
	 */
	if (ret)
		smp_rmb();
	return ret;
}

static inline bool folio_try_hugetlb_mte_tagging(struct folio *folio)
{
	VM_WARN_ON_ONCE(!folio_test_hugetlb(folio));

	if (!test_and_set_bit(PG_mte_lock, &folio->flags.f))
		return true;

	/*
	 * The tags are either being initialised or may have been initialised
	 * already. Check if the PG_mte_tagged flag has been set or wait
	 * otherwise.
	 */
	smp_cond_load_acquire(&folio->flags.f, VAL & (1UL << PG_mte_tagged));

	return false;
}
#else
static inline void folio_set_hugetlb_mte_tagged(struct folio *folio)
{
}

static inline bool folio_test_hugetlb_mte_tagged(struct folio *folio)
{
	return false;
}

static inline bool folio_try_hugetlb_mte_tagging(struct folio *folio)
{
	return false;
}
#endif

#endif /* __ASSEMBLER__ */
#endif /* __ASM_MTE_H  */
