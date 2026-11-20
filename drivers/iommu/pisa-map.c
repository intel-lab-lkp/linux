// SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause
/*
 * PISA per-domain IOVA window management and IOMMU mapping.
 * See Documentation/core-api/pisa.rst for the architecture overview.
 */

#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/cache.h>
#include <linux/dma-direct.h>
#include <linux/dma-map-ops.h>
#include <linux/dma-mapping.h>
#include <linux/iommu.h>
#include <linux/iommu-dma.h>
#include <linux/iova.h>
#include <linux/log2.h>
#include <linux/mm.h>
#include <linux/pci.h>
#include <linux/pisa-iommu.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/srcu.h>

#include "iommu-priv.h"

static struct {
	atomic64_t page_map;
	atomic64_t unmap_fail;
	atomic64_t fallback_nowindow;
	atomic64_t fallback_noidx;
	atomic64_t fallback_nohuge;
	atomic64_t fallback_maperr;
	atomic64_t fallback_prot;
} pisa_map_stats;

/*
 * Registry of PISA IOMMU domains. Each slot is FREE (!domain && !base),
 * ACTIVE (domain), or DRAINING (!domain && base).
 * Protected by pisa_domains_lock.
 */
static struct {
	struct iommu_domain *domain;
	dma_addr_t base;
	spinlock_t map_lock;	/* serialises iommu_map() in __pisa_map_phys() */
	atomic_t slots;
	char name[32];
} pisa_domains[PISA_MAX_DOMAINS] __read_mostly;
static DEFINE_SPINLOCK(pisa_domains_lock);

/* Protects pisa_unmap_all_domains() readers against concurrent pisa_domain_release(). */
DEFINE_STATIC_SRCU(pisa_srcu);

/* Bumped under pisa_domains_lock whenever a domain index is released. */
unsigned int pisa_domains_generation __read_mostly;

void pisa_domains_show(struct seq_file *s)
{
	unsigned int active = 0, draining = 0;
	char bmap[PISA_MAX_DOMAINS];

	for (int idx = 0; idx < PISA_MAX_DOMAINS; idx++) {
		if (READ_ONCE(pisa_domains[idx].domain)) {
			active++;
			bmap[idx] = 'A';
		} else if (READ_ONCE(pisa_domains[idx].base)) {
			draining++;
			bmap[idx] = 'd';
		} else {
			bmap[idx] = '.';
		}
	}

	pisa_seq_kv(s, "domains", { "active", active }, { "draining", draining },
		    { "max", PISA_MAX_DOMAINS },
		    { "mapped", atomic64_read(&pisa_map_stats.page_map) },
		    { "unmap_fail", atomic64_read(&pisa_map_stats.unmap_fail) });
	pisa_seq_kv(s, "map_fail",
		    { "no_window", atomic64_read(&pisa_map_stats.fallback_nowindow) },
		    { "no_idx", atomic64_read(&pisa_map_stats.fallback_noidx) },
		    { "no_huge", atomic64_read(&pisa_map_stats.fallback_nohuge) },
		    { "map_err", atomic64_read(&pisa_map_stats.fallback_maperr) },
		    { "prot", atomic64_read(&pisa_map_stats.fallback_prot) });
	for (int idx = 0; idx < PISA_MAX_DOMAINS; idx++) {
		if ((idx & 63) == 0)
			seq_printf(s, "  %-12s", idx ? "" : "domains_map");
		if ((idx & 7) == 0)
			seq_putc(s, ' ');
		seq_putc(s, bmap[idx]);
		if ((idx & 63) == 63 || idx == PISA_MAX_DOMAINS - 1)
			seq_putc(s, '\n');
	}

	for (int idx = 0; idx < PISA_MAX_DOMAINS; idx++) {
		dma_addr_t base = READ_ONCE(pisa_domains[idx].base);

		if (!READ_ONCE(pisa_domains[idx].domain))
			continue;
		seq_printf(s, "  domain_%-5d base %pad size %lluM slots %d name %s\n",
			   idx, &base, pisa_iova_size() >> 20,
			   atomic_read(&pisa_domains[idx].slots), pisa_domains[idx].name);
	}
}

/* Report a short IOMMU unmap and mark @meta quarantined so it is never reused. */
static bool pisa_quarantine_meta(struct pisa_meta *meta, struct iommu_domain *domain,
				 int idx, dma_addr_t iova, size_t unmapped)
{
	pr_err_ratelimited("pisa: unmap of IOVA %pad in domain %p (index %d) returned %zu, quarantining PISA page\n",
			   &iova, domain, idx, unmapped);
	atomic64_inc(&pisa_map_stats.unmap_fail);
	return pisa_quarantine_page(meta);
}

/* Offset of @meta from the start of a domain's window. */
static inline dma_addr_t pisa_meta2iova_offset(const struct pisa_meta *meta)
{
	return (dma_addr_t)meta->slot << PISA_SHIFT;
}

/* Unmap @meta from every active domain that maps it. */
void pisa_unmap_all_domains(struct pisa_meta *meta)
{
	dma_addr_t offset = pisa_meta2iova_offset(meta);
	int idx;

	guard(srcu)(&pisa_srcu);
	for_each_set_bit(idx, meta->domains_mapped, PISA_MAX_DOMAINS) {
		struct iommu_domain *domain;
		unsigned long flags;
		size_t unmapped;
		dma_addr_t base;

		if (!test_and_clear_bit(idx, meta->domains_mapped))
			continue;
		atomic_dec(&pisa_domains[idx].slots);

		spin_lock_irqsave(&pisa_domains_lock, flags);
		domain = pisa_domains[idx].domain;
		base = pisa_domains[idx].base;
		spin_unlock_irqrestore(&pisa_domains_lock, flags);

		/* Free, or draining: pisa_domain_release() handles the bit. */
		if (!domain)
			continue;

		unmapped = iommu_unmap(domain, base + offset, PISA_SIZE);
		if (unlikely(unmapped != PISA_SIZE))
			pisa_quarantine_meta(meta, domain, idx, base + offset, unmapped);
	}
}

/* Clear domain @idx from all populated slots. */
static unsigned int pisa_forget_domain(int idx)
{
	unsigned int slot, dropped = 0;

	guard(rcu)();
	for_each_set_bit(slot, pisa_slot_bitmap, pisa_nr_slots) {
		struct pisa_meta *meta = &pisa_meta_array[slot];

		if (test_bit(idx, meta->domains_mapped) &&
		    test_and_clear_bit(idx, meta->domains_mapped))
			dropped++;
	}
	return dropped;
}

/*
 * Release @domain's registry index and clear its bit in all active
 * PISA pages, waiting out concurrent unmappers on @pisa_srcu before freeing
 * the slot.
 */
void __pisa_domain_release(struct iommu_domain *domain)
{
	struct pisa_iova *pi = pisa_dma_iova(domain);
	unsigned int dropped;
	unsigned long flags;
	int idx;

	/* Pairs with smp_store_release() in pisa_domain_init(). */
	if (!pi || !smp_load_acquire(&pi->base))
		return;

	idx = pi->domain_idx - PISA_IDX_FIRST;
	spin_lock_irqsave(&pisa_domains_lock, flags);
	/* A window (@pi->base) is only published once @domain is registered at @idx. */
	if (WARN_ON_ONCE(pisa_domains[idx].domain != domain)) {
		spin_unlock_irqrestore(&pisa_domains_lock, flags);
		return;
	}
	/* Leave @base set, mark the slot as DRAINING. */
	pisa_domains[idx].domain = NULL;
	spin_unlock_irqrestore(&pisa_domains_lock, flags);

	dropped = pisa_forget_domain(idx);

	/* Wait out in-flight pisa_unmap_all_domains() readers before reusing @idx. */
	synchronize_srcu(&pisa_srcu);

	spin_lock_irqsave(&pisa_domains_lock, flags);
	/* Mark slot FREE and bump @pisa_domains_generation so NOIDX domains retry. */
	pisa_domains[idx].base = 0;
	atomic_set(&pisa_domains[idx].slots, 0);
	pisa_domains[idx].name[0] = '\0';
	WRITE_ONCE(pisa_domains_generation, pisa_domains_generation + 1);
	spin_unlock_irqrestore(&pisa_domains_lock, flags);

	if (dropped)
		pr_debug("pisa: released %u PISA page mappings for domain %p (index %d)\n",
			 dropped, domain, idx);
}

/*
 * Unmap all PISA pages from a domain whose last DMA API user detached,
 * keeping its window and domain index so mappings are re-installed on demand.
 */
void __pisa_domain_quiesce(struct iommu_domain *domain)
{
	struct pisa_iova *pi = pisa_dma_iova(domain);
	struct iommu_iotlb_gather gather;
	unsigned int slot, done = 0;
	bool released = false;
	dma_addr_t base;
	int idx;

	/* Pairs with smp_store_release() in pisa_domain_init(). */
	base = pi ? smp_load_acquire(&pi->base) : 0;
	if (!base)
		return;
	idx = pi->domain_idx - PISA_IDX_FIRST;

	iommu_iotlb_gather_init(&gather);
	/* Keep call_rcu()-freed pages from reaching the buddy allocator before IOTLB sync. */
	rcu_read_lock();
	for_each_set_bit(slot, pisa_slot_bitmap, pisa_nr_slots) {
		struct pisa_meta *meta = &pisa_meta_array[slot];
		dma_addr_t iova;
		size_t unmapped;

		if (!test_bit(idx, meta->domains_mapped) ||
		    !test_and_clear_bit(idx, meta->domains_mapped))
			continue;
		atomic_dec(&pisa_domains[idx].slots);

		/* Unmap the page, batching the IOTLB flush into @gather. */
		iova = base + pisa_meta2iova_offset(meta);
		unmapped = iommu_unmap_fast(domain, iova, PISA_SIZE, &gather);
		if (unlikely(unmapped != PISA_SIZE))
			released |= pisa_quarantine_meta(meta, domain, idx, iova, unmapped);
		done++;
	}

	if (done)
		iommu_iotlb_sync(domain, &gather);
	rcu_read_unlock();
	if (released)
		pisa_schedule_reclaim();
	if (done)
		pr_debug("pisa: unmapped %u PISA pages from idle domain %p (index %d)\n",
			 done, domain, idx);
}

/*
 * Set *@domain to the DMA domain of @dev, or to NULL if @dev does not use
 * dma-iommu. Returns an error if a deferred attach of @dev fails.
 */
int pisa_dev_dma_domain(struct device *dev, struct iommu_domain **domain)
{
	*domain = NULL;
	if (!use_dma_iommu(dev))
		return 0;
	*domain = iommu_get_dma_domain(dev);
	return iommu_deferred_attach(dev, *domain);
}

/* Return negative errno if @pi's domain was permanently/currently declined, or 0. */
int pisa_iova_declined(const struct pisa_iova *pi)
{
	switch (READ_ONCE(pi->domain_idx)) {
	case PISA_IDX_NOHUGE:
		return -EOPNOTSUPP;
	case PISA_IDX_NOIOVA:
		return -ENOSPC;
	case PISA_IDX_NOIDX:
		return READ_ONCE(pi->idx_gen) == READ_ONCE(pisa_domains_generation) ?
		       -EBUSY : 0;
	default:
		return 0;
	}
}

/* Allocate the initial IOVA window of @size bytes for @domain. */
static dma_addr_t pisa_domain_alloc_iova(struct device *dev, struct iommu_domain *domain,
					 struct iova_domain *iovad, u64 size)
{
	u64 limit = min_not_zero(dma_get_mask(dev), dev->bus_dma_limit);
	u64 align = min_t(u64, roundup_pow_of_two(size), SZ_1G);
	unsigned long shift, iova_len;
	struct iova *new_iova;

	if (!iovad)
		return 0;

	limit = min_not_zero(limit, dev->coherent_dma_mask);
	if (domain->geometry.force_aperture)
		limit = min_t(u64, limit, domain->geometry.aperture_end);

	/* Ignore devices with too many constraints. */
	if (limit <= DMA_BIT_MASK(32) || size > limit - align)
		return 0;

	shift = iova_shift(iovad);
	/* Overallocate to guarantee a 1GB aligned range */
	iova_len = (size + align) >> shift;
	new_iova = alloc_iova(iovad, iova_len, limit >> shift, false);
	return new_iova ? ALIGN((dma_addr_t)new_iova->pfn_lo << shift, align) : 0;
}

/*
 * Assign @domain an IOVA window and dense domain index on first use, recording
 * permanent or retryable failures in @pi->domain_idx.
 */
static int pisa_domain_init(struct device *dev, struct iommu_domain *domain,
			    struct pisa_iova *pi)
{
	u64 limit = min_not_zero(dma_get_mask(dev), dev->bus_dma_limit);
	u64 size = pisa_iova_size();
	unsigned long flags;
	dma_addr_t base;
	int idx, ret;

	limit = min_not_zero(limit, dev->coherent_dma_mask);

	if (!dev_is_dma_coherent(dev) || (dev_is_pci(dev) && to_pci_dev(dev)->untrusted))
		return -EOPNOTSUPP;

	if (limit <= DMA_BIT_MASK(32) || size > limit - PISA_SIZE)
		return -ENOSPC;

	if (!pisa_domain_pgsize_ok(domain)) {
		if (cmpxchg(&pi->domain_idx, PISA_IDX_NONE, PISA_IDX_NOHUGE) == PISA_IDX_NONE)
			dev_warn_ratelimited(dev, "pisa: domain cannot map %luKB pages, not PISA\n",
					     (unsigned long)(PISA_SIZE >> 10));
		return -EOPNOTSUPP;
	}

	spin_lock_irqsave(&pisa_domains_lock, flags);

	/* Bail if another CPU got here first, or if declined earlier. */
	ret = pi->base ? 0 : pisa_iova_declined(pi);
	if (pi->base || ret) {
		spin_unlock_irqrestore(&pisa_domains_lock, flags);
		return ret;
	}

	for (idx = 0; idx < PISA_MAX_DOMAINS; idx++) {
		if (!pisa_domains[idx].domain && !pisa_domains[idx].base)
			break;
	}
	if (idx == PISA_MAX_DOMAINS) {
		pi->idx_gen = pisa_domains_generation;
		WRITE_ONCE(pi->domain_idx, PISA_IDX_NOIDX);
		spin_unlock_irqrestore(&pisa_domains_lock, flags);
		pr_warn_ratelimited("pisa: all %d domain indices in use, not PISA for domain %p until one is released\n",
				    PISA_MAX_DOMAINS, domain);
		return -EBUSY;
	}

	base = pisa_domain_alloc_iova(dev, domain, pi->iovad, size);
	if (!base) {
		WRITE_ONCE(pi->domain_idx, PISA_IDX_NOIOVA);
		spin_unlock_irqrestore(&pisa_domains_lock, flags);
		dev_warn_ratelimited(dev,
				     "pisa: no free %llu MB IOVA range for a PISA window\n",
				     size >> 20);
		return -ENOSPC;
	}

	pisa_domains[idx].domain = domain;
	pisa_domains[idx].base = base;
	spin_lock_init(&pisa_domains[idx].map_lock);
	atomic_set(&pisa_domains[idx].slots, 0);
	strscpy(pisa_domains[idx].name, dev_name(dev),
		sizeof(pisa_domains[idx].name));
	WRITE_ONCE(pi->domain_idx, idx + PISA_IDX_FIRST);
	/* Publish .domain_idx before .base (paired with is_pisa_iova()). */
	smp_store_release(&pi->base, base);
	spin_unlock_irqrestore(&pisa_domains_lock, flags);

	dev_info(dev, "pisa: domain %p index %d window %pad + %llu MB%s\n",
		 domain, idx, &base, size >> 20,
		 (domain->pgsize_bitmap & PISA_SIZE) ? "" : ", no leaf PTE of PISA page size");
	return 0;
}

/*
 * Set *@iova for address @phys for @dev. @phys is known to be PISA memory.
 * On first use in a domain, reserves @pi via alloc_iova(), and on first use
 * of a PISA page in that domain, maps it (with one leaf PTE if the domain has
 * that page size) via iommu_map(..., GFP_ATOMIC) under spinlocks.
 * Returns true on success, or false if @phys/@prot/@dev cannot use the window
 * (callers only need to know whether to fall back to regular DMA mapping, not
 * the specific error).
 */
bool __pisa_map_phys(dma_addr_t *iova, struct device *dev,
		     struct iommu_domain *domain, phys_addr_t phys,
		     size_t size, int prot)
{
	struct pisa_iova *pi = pisa_dma_iova(domain);
	unsigned long pfn = phys >> PAGE_SHIFT;
	unsigned int domain_idx;
	struct pisa_meta *meta;
	int block_prot, ret;
	dma_addr_t addr;
	u64 limit;

	if (unlikely(!iova || !dev || !pi || !dev_is_dma_coherent(dev) ||
		     (dev_is_pci(dev) && to_pci_dev(dev)->untrusted) ||
		     (phys & (PISA_SIZE - 1)) + size > PISA_SIZE))
		return false;

	meta = pisa_meta_of_pfn(pfn);

	/* Every mapping of the page carries IOMMU_CACHE | @meta->prot. */
	block_prot = IOMMU_CACHE | meta->prot;
	/* In a CoCo guest @dev can only reach decrypted pages; an SME host needs no check. */
	if (unlikely((prot & ~block_prot) ||
		     (pisa_decrypt_enabled() && force_dma_unencrypted(dev) &&
		      !(meta->flags & PISA_DECRYPTED)))) {
		atomic64_inc(&pisa_map_stats.fallback_prot);
		return false;
	}

	/* Acquire pairs with the .base release in pisa_domain_init(). */
	if (unlikely(!smp_load_acquire(&pi->base))) {
		/* Test cached decline in @domain_idx before taking @pisa_domains_lock. */
		ret = pisa_iova_declined(pi);
		if (likely(!ret))
			ret = pisa_domain_init(dev, domain, pi);

		if (ret) {
			if (ret == -EOPNOTSUPP)
				atomic64_inc(&pisa_map_stats.fallback_nohuge);
			else if (ret == -EBUSY)
				atomic64_inc(&pisa_map_stats.fallback_noidx);
			else
				atomic64_inc(&pisa_map_stats.fallback_nowindow);
			return false;
		}
	}

	addr = pisa_phys_to_iova(pi, meta, phys);

	/* Check @dev's own DMA mask and bus limit against the window IOVA. */
	limit = min_not_zero(dma_get_mask(dev), dev->bus_dma_limit);
	limit = min_not_zero(limit, dev->coherent_dma_mask);
	if (unlikely(addr + size - 1 > limit)) {
		atomic64_inc(&pisa_map_stats.fallback_nowindow);
		return false;
	}

	domain_idx = pi->domain_idx - PISA_IDX_FIRST;
	if (likely(test_bit(domain_idx, meta->domains_mapped))) {
		*iova = addr;
		return true;
	}

	/* First use of this PISA page in this domain: map it. */
	guard(spinlock_irqsave)(&pisa_domains[domain_idx].map_lock);
	if (!test_bit(domain_idx, meta->domains_mapped)) {
		phys_addr_t pisa_phys = phys & PISA_MASK;

		ret = iommu_map(domain, pisa_phys_to_iova(pi, meta, pisa_phys),
				pisa_pte_phys(meta, pisa_phys), PISA_SIZE, block_prot, GFP_ATOMIC);
		if (unlikely(ret)) {
			atomic64_inc(&pisa_map_stats.fallback_maperr);
			return false;
		}
		/* Ensure the mapping is visible before setting the domain bit. */
		smp_mb__before_atomic();
		set_bit(domain_idx, meta->domains_mapped);
		atomic_inc(&pisa_domains[domain_idx].slots);
		atomic64_inc(&pisa_map_stats.page_map);
	}

	*iova = addr;
	return true;
}
