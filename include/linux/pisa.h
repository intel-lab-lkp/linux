/* SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause */
/* PISA core definitions and inline hooks. See Documentation/core-api/pisa.rst. */
#ifndef _LINUX_PISA_H
#define _LINUX_PISA_H

#include <linux/types.h>
#include <linux/bitops.h>
#include <linux/dma-mapping.h>
#include <linux/jump_label.h>
#include <linux/device.h>
#include <linux/mm.h>
#include <linux/uaccess.h>
#include <linux/rcupdate.h>

struct iommu_domain;
struct iova_domain;
struct iov_iter;

/**
 * struct pisa_iova - A domain's IOVA window reserved for PISA pages
 * @iovad: Domain's IOVA allocator (&domain->iova_cookie->iovad)
 * @base: Window base IOVA (PISA_SIZE aligned), or 0 if unassigned
 * @domain_idx: Dense index + PISA_IDX_FIRST, or PISA_IDX_* sentinel while @base == 0
 * @idx_gen: Value of pisa_domains_generation when @domain_idx was set to NOIDX
 *
 * Lives in iommu_dma_cookie. Active PISA pages map at @base + slot * PISA_SIZE.
 */
struct pisa_iova {
	struct iova_domain *iovad;
	dma_addr_t base;
	u16 domain_idx;
	u32 idx_gen;
};

#ifdef CONFIG_IOMMU_DMA
struct pisa_iova *pisa_dma_iova(struct iommu_domain *domain);
#else
static inline struct pisa_iova *pisa_dma_iova(struct iommu_domain *domain) { return NULL; }
#endif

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
	_PISA_DECRYPTED,
};

#define PISA_ACTIVE		BIT(_PISA_ACTIVE)	/* set up as a PISA page, not retired yet */
#define PISA_QUARANTINED	BIT(_PISA_QUARANTINED)	/* IOMMU unmap failed: never reuse */
#define PISA_DECRYPTED		BIT(_PISA_DECRYPTED)	/* page was set_memory_decrypted() */

/*
 * Static keys guarding all kernel hooks:
 * - @pisa_key: enabled on first device opt-in (pisa_meta_init()).
 * - @pisa_recycle_check_key: enabled when pisa.compact or pisa.target_usage_percent > 0.
 * - @pisa_user_key: enabled when pisa.user_max_pages > 0.
 * - @pisa_decrypt_key: enabled at boot in CoCo guests, where PISA pages are decrypted.
 */
DECLARE_STATIC_KEY_FALSE(pisa_key);
DECLARE_STATIC_KEY_FALSE(pisa_recycle_check_key);
DECLARE_STATIC_KEY_FALSE(pisa_user_key);
DECLARE_STATIC_KEY_FALSE(pisa_decrypt_key);

extern u32 *pisa_pfn2slot;
extern unsigned int pisa_nr_slots;

/* Size of the IOVA window each domain reserves for PISA pages: one per metadata slot. */
static inline u64 pisa_iova_size(void)
{
	return (u64)pisa_nr_slots << PISA_SHIFT;
}

int pisa_meta_init(void);
void *__pisa_alloc_map_coherent_dev(struct device *dev, size_t size,
				    dma_addr_t *dma_handle, gfp_t gfp,
				    unsigned long attrs);
bool __pisa_has_free_blocks_rx(unsigned int order, int nid);
bool __pisa_page_can_recycle(const struct page *page);
bool __is_pisa_direct(phys_addr_t phys, size_t size);
bool pisa_upgrade_user_pages(struct iov_iter *iter, struct page **pages,
			     size_t size, size_t offset,
			     enum dma_data_direction dir, bool pinned);
bool pisa_page_tx_ok(const struct page *page);
void pisa_stats_inc_user_copy(void);

static inline bool pisa_enabled(void)
{
	return static_branch_unlikely(&pisa_key);
}

static inline bool pisa_user_enabled(void)
{
	return static_branch_unlikely(&pisa_user_key);
}

static inline bool pisa_decrypt_enabled(void)
{
	return static_branch_unlikely(&pisa_decrypt_key);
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

/* Hook for iommu_dma_alloc() and dma_direct_alloc() (guarded by @pisa_key). */
static inline void *pisa_alloc_map_coherent(struct device *dev, size_t size,
					    dma_addr_t *dma_handle, gfp_t gfp,
					    unsigned long attrs)
{
	if (!pisa_enabled() || !READ_ONCE(dev->pisa_coherent))
		return NULL;
	return __pisa_alloc_map_coherent_dev(dev, size, dma_handle, gfp, attrs);
}

/* Hook for __iommu_dma_free() and dma_direct_free() (guarded by @pisa_key). */
static inline bool pisa_free_coherent(const void *cpu_addr, size_t size)
{
	unsigned long count = PAGE_ALIGN(size) >> PAGE_SHIFT;
	struct page *page = pisa_virt_to_page(cpu_addr);

	if (!page)
		return false;
	while (count--)
		__free_page(page++);
	return true;
}

/* Hook for dma_direct_map_phys() CoCo swiotlb bypass (guarded by @pisa_key). */
static inline bool is_pisa_direct(phys_addr_t phys, size_t size)
{
	return pisa_enabled() && __is_pisa_direct(phys, size);
}

/* Hook for __page_pool_alloc_netmems_slow() (guarded by @pisa_key). */
static inline gfp_t pisa_rx_gfp(const struct device *dev)
{
	return pisa_enabled() && dev && READ_ONCE(dev->pisa_rx_bufs) ?
	       __GFP_PISA_RW : 0;
}

/* Hook for NIC driver RX buffer allocation (guarded by @pisa_key). */
static inline bool pisa_has_free_blocks_rx(const struct device *dev,
					   unsigned int order, int nid)
{
	return pisa_enabled() && dev && READ_ONCE(dev->pisa_rx_bufs) &&
	       __pisa_has_free_blocks_rx(order, nid);
}

/* Hook for skb_page_frag_refill() and __pisa_free_page() (@pisa_recycle_check_key). */
static inline bool pisa_page_can_recycle(const struct page *page)
{
	return !static_branch_unlikely(&pisa_recycle_check_key) ||
	       __pisa_page_can_recycle(page);
}

/* Hooks for dup_task_struct() and do_exit() (guarded by @pisa_key on release). */
static inline void pisa_task_frag_init(struct task_struct *tsk)
{
	tsk->task_frag_pisa.page = NULL;
}

static inline void pisa_task_frag_release(struct task_struct *tsk)
{
	if (pisa_enabled() && tsk->task_frag_pisa.page)
		put_page(tsk->task_frag_pisa.page);
}

#else /* !CONFIG_PISA */

static inline int pisa_meta_init(void) { return -EOPNOTSUPP; }
static inline bool pisa_enabled(void) { return false; }
static inline bool pisa_user_enabled(void) { return false; }
static inline bool is_pisa_pfn(unsigned long pfn) { return false; }
static inline bool is_pisa_page(const struct page *page) { return false; }
static inline bool is_pisa_phys(phys_addr_t phys) { return false; }
static inline struct page *pisa_virt_to_page(const void *addr) { return NULL; }

static inline void *pisa_alloc_map_coherent(struct device *dev, size_t size,
					    dma_addr_t *dma_handle, gfp_t gfp,
					    unsigned long attrs)
{
	return NULL;
}

static inline bool pisa_free_coherent(const void *cpu_addr, size_t size)
{
	return false;
}

static inline bool is_pisa_direct(phys_addr_t phys, size_t size)
{
	return false;
}

static inline gfp_t pisa_rx_gfp(const struct device *dev)
{
	return 0;
}

static inline bool pisa_has_free_blocks_rx(const struct device *dev,
					   unsigned int order, int nid)
{
	return false;
}

static inline bool pisa_page_can_recycle(const struct page *page)
{
	return true;
}

static inline void pisa_task_frag_init(struct task_struct *tsk) {}
static inline void pisa_task_frag_release(struct task_struct *tsk) {}

static inline bool pisa_upgrade_user_pages(struct iov_iter *iter,
					   struct page **pages, size_t size,
					   size_t offset,
					   enum dma_data_direction dir,
					   bool pinned)
{
	return false;
}

static inline bool pisa_page_tx_ok(const struct page *page) { return false; }
static inline void pisa_stats_inc_user_copy(void) {}

#endif /* CONFIG_PISA */

#if defined(CONFIG_PISA) && defined(CONFIG_IOMMU_DMA)

bool __pisa_map_phys(dma_addr_t *iova, struct device *dev,
		     struct iommu_domain *domain, phys_addr_t phys,
		     size_t size, int prot);
void __pisa_domain_release(struct iommu_domain *domain);
void __pisa_domain_quiesce(struct iommu_domain *domain);

/* Hook for __iommu_dma_map() and iommu_dma_map_sg() (guarded by @pisa_key). */
static inline bool pisa_map_phys(dma_addr_t *iova, struct device *dev,
				 struct iommu_domain *domain, phys_addr_t phys,
				 size_t size, int prot)
{
	return is_pisa_phys(phys) &&
	       __pisa_map_phys(iova, dev, domain, phys, size, prot);
}

/* Hook for __iommu_dma_unmap() and __iommu_dma_unmap_phys() (guarded by @pisa_key). */
static inline bool is_pisa_iova(const struct pisa_iova *pi, dma_addr_t dma)
{
	dma_addr_t base;

	if (!pisa_enabled())
		return false;
	/* Acquire pairs with the release of @base in pisa_domain_init(). */
	base = smp_load_acquire(&pi->base);
	return base && dma - base < pisa_iova_size();
}

/* Hook for iommu_put_dma_cookie() (guarded by @pisa_key). */
static inline void pisa_domain_release(struct iommu_domain *domain)
{
	if (pisa_enabled())
		__pisa_domain_release(domain);
}

/* Hook for iommu_device_unuse_default_domain() (guarded by @pisa_key). */
static inline void pisa_domain_quiesce(struct iommu_domain *domain)
{
	if (pisa_enabled())
		__pisa_domain_quiesce(domain);
}

#else /* !CONFIG_PISA || !CONFIG_IOMMU_DMA */

static inline bool pisa_map_phys(dma_addr_t *iova, struct device *dev,
				 struct iommu_domain *domain, phys_addr_t phys,
				 size_t size, int prot)
{
	return false;
}

static inline bool is_pisa_iova(const struct pisa_iova *pi, dma_addr_t dma)
{
	return false;
}

static inline void pisa_domain_release(struct iommu_domain *domain) {}
static inline void pisa_domain_quiesce(struct iommu_domain *domain) {}

#endif /* CONFIG_PISA && CONFIG_IOMMU_DMA */
#endif /* _LINUX_PISA_H */
