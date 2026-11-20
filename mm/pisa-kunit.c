// SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause
/*
 * KUnit tests for the opaque struct pisa_meta table API.
 */
#include <kunit/test.h>
#include <linux/delay.h>
#include <linux/gfp.h>
#include <linux/pisa.h>
#include <linux/kernfs.h>
#include <linux/sysfs.h>
#include <linux/iommu.h>
#include <linux/iova.h>
#include <linux/mm.h>
#include <linux/shrinker.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/swiotlb.h>
#include <net/sock.h>

#include "pisa-priv.h"

static void test_meta_init_and_roundtrip(struct kunit *test)
{
	unsigned long pfn, base_pfn;
	struct pisa_meta *m_pfn;
	struct page *page;

	KUNIT_ASSERT_EQ(test, pisa_meta_init(), 0);
	/* Second call must be idempotent. */
	KUNIT_ASSERT_EQ(test, pisa_meta_init(), 0);

	/* Hold the whole PISA frame so that its slot cannot belong to anyone else. */
	page = alloc_pages(GFP_KERNEL, PISA_ORDER);
	KUNIT_ASSERT_NOT_NULL(test, page);

	base_pfn = page_to_pfn(page);
	pfn = base_pfn + 1;

	if (pisa_meta_ensure_pfn(pfn, true)) {
		__free_pages(page, PISA_ORDER);
		KUNIT_FAIL(test, "pisa_meta_ensure_pfn(%lu) failed", pfn);
		return;
	}
	m_pfn = pisa_meta_of_pfn(pfn);
	KUNIT_EXPECT_PTR_EQ(test, pisa_meta_of_pfn(base_pfn), m_pfn);
	KUNIT_EXPECT_EQ(test, pisa_meta_to_pfn(m_pfn), base_pfn);
	pisa_slot_free(m_pfn);
	__free_pages(page, PISA_ORDER);
}

static void test_meta_invalid_phys(struct kunit *test)
{
	struct pisa_meta *meta;

	KUNIT_ASSERT_EQ(test, pisa_meta_init(), 0);

	meta = pisa_meta_of_pfn(ULONG_MAX >> PAGE_SHIFT);
	KUNIT_ASSERT_NOT_NULL(test, meta);
	KUNIT_EXPECT_EQ(test, pisa_meta_to_pfn(meta), ULONG_MAX);
	KUNIT_EXPECT_FALSE(test, is_pisa_pfn(ULONG_MAX >> PAGE_SHIFT));
	KUNIT_EXPECT_NE(test, pisa_meta_ensure_pfn(ULONG_MAX >> PAGE_SHIFT, false), 0);
}

static void pisa_meta_set_active(struct pisa_meta *meta, bool active)
{
	if (active)
		pisa_meta_set_flags(meta, PISA_ACTIVE);
	else
		pisa_meta_clear_flags(meta, PISA_ACTIVE | PISA_DECRYPTED);
}

static void test_meta_active_toggle(struct kunit *test)
{
	unsigned long pfn, base_pfn;
	struct pisa_meta *meta;
	struct page *page;
	phys_addr_t pa;

	KUNIT_ASSERT_EQ(test, pisa_meta_init(), 0);

	page = alloc_pages(GFP_KERNEL, PISA_ORDER);
	KUNIT_ASSERT_NOT_NULL(test, page);

	pfn = page_to_pfn(page);
	base_pfn = ALIGN_DOWN(pfn, 1UL << PISA_ORDER);
	/* The buddy allocator returns naturally aligned blocks. */
	KUNIT_EXPECT_EQ(test, pfn, base_pfn);
	if (pisa_meta_ensure_pfn(pfn, true)) {
		__free_pages(page, PISA_ORDER);
		KUNIT_FAIL(test, "pisa_meta_ensure_pfn(%lu) failed", pfn);
		return;
	}
	KUNIT_EXPECT_EQ(test, pisa_meta_ensure_pfn(pfn, false), 0);
	meta = pisa_meta_of_pfn(pfn);
	pa = page_to_phys(page);

	KUNIT_EXPECT_FALSE(test, is_pisa_pfn(pfn));
	KUNIT_EXPECT_FALSE(test, is_pisa_direct(pa, PAGE_SIZE));

	pisa_meta_set_active(meta, true);
	KUNIT_EXPECT_TRUE(test, is_pisa_pfn(base_pfn));
	KUNIT_EXPECT_TRUE(test, is_pisa_pfn(pfn));
	KUNIT_EXPECT_TRUE(test, is_pisa_pfn(base_pfn + (1UL << PISA_ORDER) - 1));
	KUNIT_EXPECT_FALSE(test, is_pisa_direct(pa, PAGE_SIZE));
	KUNIT_EXPECT_EQ(test, pisa_pte_phys(meta, pa), pa);

	pisa_meta_set_flags(meta, PISA_ACTIVE | PISA_DECRYPTED);
	KUNIT_EXPECT_TRUE(test, is_pisa_direct(pa, PAGE_SIZE));
	KUNIT_EXPECT_FALSE(test, is_pisa_direct(pa, PISA_SIZE + PAGE_SIZE));
	KUNIT_EXPECT_EQ(test, pisa_pte_phys(meta, pa), dma_addr_unencrypted(pa));

	pisa_meta_set_active(meta, false);
	KUNIT_EXPECT_FALSE(test, is_pisa_pfn(pfn));
	KUNIT_EXPECT_FALSE(test, is_pisa_direct(pa, PAGE_SIZE));

	pisa_slot_free(meta);
	__free_pages(page, PISA_ORDER);
}

static void test_alloc_and_recycle(struct kunit *test)
{
	const struct {
		unsigned int order;
		bool ro;
	} cases[] = {
		{ 0, false },
		{ SKB_FRAG_PAGE_ORDER, true },
	};
	struct shrink_control sc = { .nr_to_scan = ULONG_MAX };
	struct page *p1, *p2, *bulk[3];
	struct pisa_alloc *pa;
	unsigned long old_max;

	KUNIT_EXPECT_NULL(test, pisa_alloc_create(first_memory_node, 0, DMA_NONE));
	KUNIT_EXPECT_NULL(test, pisa_alloc_create(first_memory_node, PISA_ORDER + 1,
						  DMA_BIDIRECTIONAL));
	KUNIT_EXPECT_NULL(test, pisa_node_pa(first_memory_node, 1, false));
	KUNIT_EXPECT_NULL(test, pisa_node_pa(first_memory_node, 4, true));
	KUNIT_EXPECT_NULL(test, pisa_node_pa(first_memory_node, PISA_ORDER + 1, false));
	pisa_alloc_set_name(NULL, "ignored");

	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		unsigned int order = cases[i].order;

		pa = pisa_node_pa(first_memory_node, order, cases[i].ro);
		KUNIT_ASSERT_NOT_NULL(test, pa);
		pisa_shrink_scan(NULL, &sc);
		KUNIT_EXPECT_NULL(test, pisa_alloc(pa, GFP_KERNEL | __GFP_ACCOUNT));
		KUNIT_EXPECT_NULL(test, pisa_alloc(pa, GFP_KERNEL | __GFP_DMA32));
		KUNIT_EXPECT_NULL(test, pisa_alloc(pa, GFP_KERNEL | __GFP_THISNODE));

		p1 = pisa_alloc(pa, GFP_KERNEL | __GFP_ZERO);
		KUNIT_ASSERT_NOT_NULL(test, p1);
		KUNIT_EXPECT_TRUE(test, is_pisa_page(p1));

		/* Freeing p1 returns it to the allocator; next allocation reuses index 0. */
		__free_pages(p1, order);
		p2 = pisa_alloc(pa, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, p2);
		if (!want_init_on_alloc(GFP_KERNEL) || want_init_on_free() || order == PISA_ORDER)
			KUNIT_EXPECT_PTR_EQ(test, p1, p2);

		if (order == 0) {
			/* Bulk alloc skips already populated entries. */
			bulk[0] = NULL;
			bulk[1] = p2;
			bulk[2] = NULL;
			KUNIT_EXPECT_EQ(test,
					pisa_alloc_bulk(pa, GFP_KERNEL, 3, bulk, false),
					3UL);
			KUNIT_EXPECT_PTR_EQ(test, bulk[1], p2);
			KUNIT_EXPECT_NOT_NULL(test, bulk[0]);
			KUNIT_EXPECT_NOT_NULL(test, bulk[2]);
			/* Declined GFP reports populated prefix length. */
			KUNIT_EXPECT_EQ(test,
					pisa_alloc_bulk(pa,
							GFP_KERNEL | __GFP_ACCOUNT,
							3, bulk, false),
					3UL);
			if (bulk[0])
				__free_pages(bulk[0], 0);
			if (bulk[2])
				__free_pages(bulk[2], 0);
		}

		if (p2)
			__free_pages(p2, order);
		pisa_shrink_scan(NULL, &sc);
	}

	/* Plain alloc_page() without __GFP_PISA_* comes from the buddy allocator. */
	p1 = alloc_page(GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, p1);
	KUNIT_EXPECT_FALSE(test, is_pisa_page(p1));
	__free_pages(p1, 0);

	/* Global budget cap (pisa_max_pages = 0) refuses new PISA pages. */
	pa = pisa_node_pa(first_memory_node, SKB_FRAG_PAGE_ORDER, true);
	KUNIT_ASSERT_NOT_NULL(test, pa);
	old_max = READ_ONCE(pisa_max_pages);
	WRITE_ONCE(pisa_max_pages, 0);
	WRITE_ONCE(pisa_reservoir_max, 0);
	KUNIT_EXPECT_NULL(test, pisa_alloc(pa, GFP_KERNEL));
	WRITE_ONCE(pisa_reservoir_max, 16);
	WRITE_ONCE(pisa_max_pages, old_max);
}

/* Wait for the reclaim worker and its RCU callback to retire @meta. */
static bool pisa_test_wait_retired(struct pisa_meta *meta)
{
	for (int i = 0; i < 250 && READ_ONCE(meta->pa); i++)
		msleep(20);
	rcu_barrier();
	return !READ_ONCE(meta->pa);
}

/*
 * A quarantined page serves no allocation, and once its blocks are back it is
 * retired without giving its slot or its memory back. The state of the page is
 * built by hand, in a private allocator that nothing else allocates from.
 */
static void test_quarantine(struct kunit *test)
{
	const unsigned int bpp = PISA_BLOCKS(0);
	unsigned long pfn, flags;
	struct pisa_alloc *pa;
	struct pisa_meta *meta;
	struct page *page;
	bool released;

	KUNIT_ASSERT_EQ(test, pisa_meta_init(), 0);
	pa = pisa_alloc_create(first_memory_node, 0, DMA_BIDIRECTIONAL);
	KUNIT_ASSERT_NOT_NULL(test, pa);
	pisa_alloc_set_name(pa, "kunit_quarantine");

	page = alloc_pages(GFP_KERNEL, PISA_ORDER);
	KUNIT_ASSERT_NOT_NULL(test, page);
	pfn = page_to_pfn(page);
	if (pisa_meta_ensure_pfn(pfn, true)) {
		__free_pages(page, PISA_ORDER);
		KUNIT_FAIL(test, "pisa_meta_ensure_pfn(%lu) failed", pfn);
		return;
	}
	meta = pisa_meta_of_pfn(pfn);

	/* A page that no allocator owns is only flagged, and keeps its slot. */
	KUNIT_EXPECT_FALSE(test, pisa_quarantine_page(meta));
	KUNIT_EXPECT_TRUE(test, meta->flags & PISA_QUARANTINED);
	pisa_slot_free(meta);
	KUNIT_EXPECT_PTR_EQ(test, pisa_meta_of_pfn(pfn), meta);
	pisa_meta_clear_flags(meta, PISA_QUARANTINED);

	/* Give the page to @pa with half of its blocks in use. */
	spin_lock_irqsave(&pa->lock, flags);
	meta->pa = pa;
	pa->stats.page_alloc++;	/* balanced by page_free when the page is retired */
	meta->nr_clean = bpp / 2;
	pisa_meta_set_flags(meta, PISA_ACTIVE);
	pisa_place_meta(meta);
	spin_unlock_irqrestore(&pa->lock, flags);
	KUNIT_EXPECT_EQ(test, (unsigned int)meta->on_list, (unsigned int)PISA_LIST_CLEAN);
	KUNIT_EXPECT_TRUE(test, is_pisa_pfn(pfn));

	/* Quarantined with blocks in use: parked on @full, where nothing allocates from it. */
	KUNIT_EXPECT_FALSE(test, pisa_quarantine_page(meta));
	KUNIT_EXPECT_EQ(test, (unsigned int)meta->on_list, (unsigned int)PISA_LIST_FULL);
	KUNIT_EXPECT_TRUE(test, list_empty(&pa->partial));
	KUNIT_EXPECT_TRUE(test, list_is_singular(&pa->full));

	/* Last block returned: queued for release, not kept on @idle for reuse. */
	spin_lock_irqsave(&pa->lock, flags);
	meta->nr_clean = bpp;
	released = pisa_place_meta(meta);
	spin_unlock_irqrestore(&pa->lock, flags);
	KUNIT_ASSERT_TRUE(test, released);
	KUNIT_EXPECT_EQ(test, (unsigned int)meta->on_list, (unsigned int)PISA_LIST_NONE);
	KUNIT_EXPECT_TRUE(test, list_empty(&pa->full));
	KUNIT_EXPECT_TRUE(test, list_empty(&pa->idle));
	KUNIT_EXPECT_EQ(test, pa->num_idle_pages, 0U);

	pisa_schedule_reclaim();
	KUNIT_ASSERT_TRUE(test, pisa_test_wait_retired(meta));

	/* Retired and leaked: not a PISA page any more, slot and memory still held. */
	KUNIT_EXPECT_FALSE(test, is_pisa_pfn(pfn));
	KUNIT_EXPECT_TRUE(test, meta->flags & PISA_QUARANTINED);
	KUNIT_EXPECT_PTR_EQ(test, pisa_meta_of_pfn(pfn), meta);
	KUNIT_EXPECT_EQ(test, page_count(page), 1);

	/* Undo the quarantine by hand, so that the test itself leaks nothing. */
	pisa_meta_clear_flags(meta, PISA_QUARANTINED);
	pisa_slot_free(meta);
	KUNIT_EXPECT_PTR_NE(test, pisa_meta_of_pfn(pfn), meta);
	__free_pages(page, PISA_ORDER);
}

#ifdef CONFIG_IOMMU_DMA
static void test_iova_helpers(struct kunit *test)
{
	struct device dev = { .numa_node = NUMA_NO_NODE };
	struct iommu_domain dummy_domain = {};
	struct pisa_iova pi = {};
	dma_addr_t d;

	KUNIT_ASSERT_EQ(test, pisa_meta_init(), 0);

	/* Empty window (base == 0) never owns any IOVA. */
	KUNIT_EXPECT_FALSE(test, is_pisa_iova(&pi, 0));
	KUNIT_EXPECT_FALSE(test, is_pisa_iova(&pi, SZ_4G));

	pi.base = SZ_4G;
	KUNIT_EXPECT_FALSE(test, is_pisa_iova(&pi, SZ_4G - 1));
	KUNIT_EXPECT_TRUE(test, is_pisa_iova(&pi, SZ_4G));
	KUNIT_EXPECT_TRUE(test, is_pisa_iova(&pi, SZ_4G + pisa_iova_size() - 1));
	KUNIT_EXPECT_FALSE(test, is_pisa_iova(&pi, SZ_4G + pisa_iova_size()));

	/* Sentinel values in pisa_iova_declined(). */
	pi.domain_idx = PISA_IDX_NONE;
	KUNIT_EXPECT_EQ(test, pisa_iova_declined(&pi), 0);
	pi.domain_idx = PISA_IDX_NOHUGE;
	KUNIT_EXPECT_EQ(test, pisa_iova_declined(&pi), -EOPNOTSUPP);
	pi.domain_idx = PISA_IDX_NOIOVA;
	KUNIT_EXPECT_EQ(test, pisa_iova_declined(&pi), -ENOSPC);
	pi.domain_idx = PISA_IDX_NOIDX;
	pi.idx_gen = READ_ONCE(pisa_domains_generation);
	KUNIT_EXPECT_EQ(test, pisa_iova_declined(&pi), -EBUSY);
	pi.idx_gen--;
	KUNIT_EXPECT_EQ(test, pisa_iova_declined(&pi), 0);

	/* A device without an IOMMU group has no PISA window. */
	KUNIT_EXPECT_FALSE(test, pisa_map_phys(&d, NULL, NULL, 0, PAGE_SIZE, 0));
	KUNIT_EXPECT_FALSE(test, pisa_map_phys(&d, &dev, NULL, 0, PAGE_SIZE, 0));
	/* Releasing an unregistered domain with an active allocator is a safe no-op. */
	pisa_domain_release(&dummy_domain);
}

/*
 * Fake DMA domain for the mapping and coherent allocation tests, backed by a
 * real iommu_dma_cookie and no-op page table ops.
 */
static int fake_map_pages(struct iommu_domain *domain, unsigned long iova,
			  phys_addr_t paddr, size_t pgsize, size_t pgcount,
			  int prot, gfp_t gfp, size_t *mapped)
{
	*mapped = pgsize * pgcount;
	return 0;
}

static size_t fake_unmap_pages(struct iommu_domain *domain, unsigned long iova,
			       size_t pgsize, size_t pgcount,
			       struct iommu_iotlb_gather *iotlb_gather)
{
	return pgsize * pgcount;
}

static const struct iommu_domain_ops fake_domain_ops = {
	.map_pages = fake_map_pages,
	.unmap_pages = fake_unmap_pages,
};

static struct iommu_domain fake_domain = {
	.type = IOMMU_DOMAIN_DMA,
	.pgsize_bitmap = SZ_4K | PISA_SIZE,
	.ops = &fake_domain_ops,
};

static void fake_domain_teardown(void *unused)
{
	iommu_put_dma_cookie(&fake_domain);
	fake_domain.cookie_type = IOMMU_COOKIE_NONE;
	fake_domain.iova_cookie = NULL;
	iova_cache_put();
}

static int fake_domain_setup(struct kunit *test)
{
	int ret = iova_cache_get();

	if (ret)
		return ret;
	ret = iommu_get_dma_cookie(&fake_domain);
	if (ret) {
		iova_cache_put();
		return ret;
	}
	init_iova_domain(pisa_dma_iova(&fake_domain)->iovad, SZ_4K, 1);
	return kunit_add_action_or_reset(test, fake_domain_teardown, NULL);
}

static void test_map_and_domain_lifecycle(struct kunit *test)
{
	struct shrink_control sc = { .nr_to_scan = ULONG_MAX };
	struct device dev = { .init_name = "pisa_map_kunit", .numa_node = NUMA_NO_NODE,
			      .coherent_dma_mask = DMA_BIT_MASK(64) };
	struct pisa_iova *pi;
	struct pisa_meta *meta;
	struct pisa_alloc *pa;
	unsigned int domain_idx;
	dma_addr_t d1, d2;
	struct page *p;
	phys_addr_t phys;

	dev.dma_mask = &dev.coherent_dma_mask;
	set_dev_node(&dev, first_memory_node);
	dev_set_dma_coherent(&dev);
	KUNIT_ASSERT_EQ(test, fake_domain_setup(test), 0);
	pi = pisa_dma_iova(&fake_domain);

	pa = pisa_node_pa(first_memory_node, SKB_FRAG_PAGE_ORDER, true);
	KUNIT_ASSERT_NOT_NULL(test, pa);
	p = pisa_alloc(pa, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, p);

	phys = page_to_phys(p);
	meta = pisa_meta_of_pfn(page_to_pfn(p));
	KUNIT_EXPECT_TRUE(test, is_pisa_phys(phys));

	/* TX-only allocator declines IOMMU_WRITE mappings. */
	KUNIT_EXPECT_FALSE(test,
			   pisa_map_phys(&d1, &dev, &fake_domain, phys, PAGE_SIZE,
					 IOMMU_READ | IOMMU_WRITE | IOMMU_CACHE));

	/* First map assigns the window and maps the page. */
	KUNIT_ASSERT_TRUE(test,
			  pisa_map_phys(&d1, &dev, &fake_domain, phys, PAGE_SIZE,
					IOMMU_READ | IOMMU_CACHE));
	KUNIT_EXPECT_TRUE(test, is_pisa_iova(pi, d1));
	domain_idx = pi->domain_idx - PISA_IDX_FIRST;
	KUNIT_EXPECT_TRUE(test, test_bit(domain_idx, meta->domains_mapped));

	/* Second map at an offset hits the lockless fast path. */
	KUNIT_ASSERT_TRUE(test,
			  pisa_map_phys(&d2, &dev, &fake_domain, phys + 128, 256,
					IOMMU_READ | IOMMU_CACHE));
	KUNIT_EXPECT_EQ(test, d2, d1 + 128);

	/* Quiescing the domain unmaps the PISA page but keeps the window. */
	pisa_domain_quiesce(&fake_domain);
	KUNIT_EXPECT_FALSE(test, test_bit(domain_idx, meta->domains_mapped));
	KUNIT_ASSERT_TRUE(test,
			  pisa_map_phys(&d2, &dev, &fake_domain, phys, PAGE_SIZE,
					IOMMU_READ | IOMMU_CACHE));
	KUNIT_EXPECT_EQ(test, d2, d1);
	KUNIT_EXPECT_TRUE(test, test_bit(domain_idx, meta->domains_mapped));

	/* Releasing the domain forgets the mapping bit across allocators. */
	pisa_domain_release(&fake_domain);
	KUNIT_EXPECT_FALSE(test, test_bit(domain_idx, meta->domains_mapped));

	/* Re-map into a fresh window so shrinking exercises pisa_unmap_all_domains(). */
	*pi = (struct pisa_iova){ .iovad = pi->iovad };
	KUNIT_EXPECT_TRUE(test,
			  pisa_map_phys(&d1, &dev, &fake_domain, phys, PAGE_SIZE,
					IOMMU_READ | IOMMU_CACHE));

	__free_pages(p, SKB_FRAG_PAGE_ORDER);
	pisa_shrink_scan(NULL, &sc);
}
#endif /* CONFIG_IOMMU_DMA */

static void test_coherent_alloc_and_free(struct kunit *test)
{
	struct device dev = { .init_name = "pisa_kunit", .numa_node = NUMA_NO_NODE,
			      .coherent_dma_mask = DMA_BIT_MASK(64),
			      .pisa_coherent = true };
	dma_addr_t d1, d2, d3;
	void *v1, *v2, *v3 = NULL;
#ifdef CONFIG_IOMMU_DMA
	struct pisa_iova *pi;
#endif

	dev.dma_mask = &dev.coherent_dma_mask;
	/* NUMA_NO_NODE would follow the node of the CPU the test runs on. */
	set_dev_node(&dev, first_memory_node);
	/* is_swiotlb_for_alloc() dereferences dev->dma_io_tlb_mem. */
	swiotlb_dev_init(&dev);
	dev_set_dma_coherent(&dev);
	KUNIT_ASSERT_EQ(test, pisa_meta_init(), 0);
	KUNIT_EXPECT_NULL(test, pisa_alloc_map_coherent(&dev, SZ_4K, &d1,
							GFP_KERNEL | __GFP_ACCOUNT, 0));
	KUNIT_EXPECT_NULL(test, pisa_alloc_map_coherent(&dev, PISA_SIZE + SZ_4K, &d1,
							GFP_KERNEL, 0));

#ifdef CONFIG_IOMMU_DMA
	/* Uninitialized domain has no DMA cookie/window yet. */
	KUNIT_EXPECT_NULL(test, __pisa_alloc_map_coherent(&dev, &fake_domain, SZ_4K,
							  &d1, GFP_KERNEL | __GFP_NOWARN, 0));

	KUNIT_ASSERT_EQ(test, fake_domain_setup(test), 0);
	pi = pisa_dma_iova(&fake_domain);

	v1 = __pisa_alloc_map_coherent(&dev, &fake_domain, SZ_64K, &d1, GFP_KERNEL, 0);
	KUNIT_ASSERT_NOT_NULL(test, v1);
	KUNIT_EXPECT_TRUE(test, is_pisa_iova(pi, d1));

	v2 = __pisa_alloc_map_coherent(&dev, &fake_domain, SZ_64K, &d2, GFP_KERNEL, 0);
	KUNIT_EXPECT_NOT_NULL(test, v2);
	if (v2) {
		KUNIT_EXPECT_PTR_EQ(test, v2, v1 + SZ_64K);
		KUNIT_EXPECT_EQ(test, d2, d1 + SZ_64K);
	}

	KUNIT_EXPECT_TRUE(test, pisa_free_coherent(v1, SZ_64K));
	v3 = __pisa_alloc_map_coherent(&dev, &fake_domain, SZ_64K, &d3, GFP_KERNEL, 0);
	KUNIT_EXPECT_NOT_NULL(test, v3);
	if (v3)
		KUNIT_EXPECT_PTR_EQ(test, v3, v1);
#else
	v1 = pisa_alloc_map_coherent(&dev, SZ_64K, &d1, GFP_KERNEL, 0);
	KUNIT_ASSERT_NOT_NULL(test, v1);
	v2 = pisa_alloc_map_coherent(&dev, SZ_64K, &d2, GFP_KERNEL, 0);
	KUNIT_EXPECT_NOT_NULL(test, v2);
	if (v2)
		KUNIT_EXPECT_PTR_EQ(test, v2, v1 + SZ_64K);

	/* Freeing v1 returns its 16 order-0 pages; next 64K alloc reuses them. */
	KUNIT_EXPECT_TRUE(test, pisa_free_coherent(v1, SZ_64K));
	v3 = pisa_alloc_map_coherent(&dev, SZ_64K, &d3, GFP_KERNEL, 0);
	KUNIT_EXPECT_NOT_NULL(test, v3);
	if (v3)
		KUNIT_EXPECT_PTR_EQ(test, v3, v1);
#endif

	if (v2)
		KUNIT_EXPECT_TRUE(test, pisa_free_coherent(v2, SZ_64K));
	if (v3)
		KUNIT_EXPECT_TRUE(test, pisa_free_coherent(v3, SZ_64K));
}

static void kunit_check_pisa_attr(struct kunit *test, struct device *dev,
				  const char *name, bool *field)
{
	const struct sysfs_ops *ops = dev->kobj.ktype->sysfs_ops;
	struct kernfs_node *kn;
	char *buf;

	buf = (char *)__get_free_page(GFP_KERNEL);
	KUNIT_EXPECT_NOT_NULL(test, buf);
	if (!buf)
		return;
	kn = kernfs_find_and_get(dev->kobj.sd, name);
	KUNIT_EXPECT_NOT_NULL(test, kn);
	if (!kn)
		goto out_free;

	KUNIT_EXPECT_EQ(test, ops->show(&dev->kobj, kn->priv, buf), 2);
	KUNIT_EXPECT_STREQ(test, buf, "0\n");
	KUNIT_EXPECT_FALSE(test, READ_ONCE(*field));

	KUNIT_EXPECT_EQ(test, ops->store(&dev->kobj, kn->priv, "1\n", 2), 2);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(*field));
	KUNIT_EXPECT_EQ(test, ops->show(&dev->kobj, kn->priv, buf), 2);
	KUNIT_EXPECT_STREQ(test, buf, "1\n");

	KUNIT_EXPECT_LT(test, ops->store(&dev->kobj, kn->priv, "bad", 3), 0);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(*field));

	KUNIT_EXPECT_EQ(test, ops->store(&dev->kobj, kn->priv, "0\n", 2), 2);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(*field));

	kernfs_put(kn);
out_free:
	free_page((unsigned long)buf);
}

static void kunit_attr_dev_release(struct device *dev)
{
	kfree(dev);
}

static void test_dev_pisa_attrs(struct kunit *test)
{
	struct device *dev;

	if (!IS_ENABLED(CONFIG_SYSFS))
		kunit_skip(test, "requires CONFIG_SYSFS");

	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev);
	dev->init_name = "pisa_attr_kunit";
	dev->release = kunit_attr_dev_release;
	dev->coherent_dma_mask = DMA_BIT_MASK(64);
	dev->dma_mask = &dev->coherent_dma_mask;

	if (device_register(dev)) {
		put_device(dev);
		KUNIT_FAIL(test, "device_register failed");
		return;
	}
	kunit_check_pisa_attr(test, dev, "pisa_coherent", &dev->pisa_coherent);
	kunit_check_pisa_attr(test, dev, "pisa_rx_bufs", &dev->pisa_rx_bufs);
	kunit_check_pisa_attr(test, dev, "pisa_tx_zerocopy", &dev->pisa_tx_zerocopy);
	if (IS_ENABLED(CONFIG_NET)) {
		kunit_check_pisa_attr(test, dev, "pisa_tx_bufs", &dev->pisa_tx_bufs);
		kunit_check_pisa_attr(test, dev, "pisa_tx_skb_heads", &dev->pisa_tx_skb_heads);
	}
	device_unregister(dev);
}

static void test_pcp_cache(struct kunit *test)
{
	struct page *blocks[PISA_PCP_HIGH + 1];
	struct pisa_alloc *pa;
	struct page *p1, *p2;
	unsigned int i, n = 0;

	KUNIT_EXPECT_EQ(test, pisa_enable_pcp(NULL), 0);
	pa = pisa_node_pa(numa_mem_id(), 0, false);
	KUNIT_ASSERT_NOT_NULL(test, pa);
	KUNIT_ASSERT_EQ(test, pisa_enable_pcp(pa), 0);

	p1 = pisa_alloc(pa, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, p1);
	__free_page(p1);
	p2 = pisa_alloc(pa, GFP_KERNEL | __GFP_ZERO);
	KUNIT_EXPECT_PTR_EQ(test, p2, p1);
	if (p2)
		__free_page(p2);

	/* Overflowing PISA_PCP_HIGH flushes a batch back to the allocator. */
	for (i = 0; i < ARRAY_SIZE(blocks); i++) {
		blocks[i] = pisa_alloc(pa, GFP_KERNEL);
		if (!blocks[i])
			break;
		n++;
	}
	KUNIT_EXPECT_EQ(test, n, (unsigned int)ARRAY_SIZE(blocks));
	for (i = 0; i < n; i++)
		__free_page(blocks[i]);
}

static void test_gfp_pisa(struct kunit *test)
{
	struct shrink_control sc = { .nr_to_scan = ULONG_MAX };
	struct device dev = { .numa_node = first_memory_node };
	struct page *p, *p_ro, *bulk[4] = {};
	unsigned long n;

	KUNIT_ASSERT_EQ(test, pisa_meta_init(), 0);
	pisa_shrink_scan(NULL, &sc);
	KUNIT_EXPECT_EQ(test, pisa_rx_gfp(NULL), 0);
	KUNIT_EXPECT_EQ(test, pisa_rx_gfp(&dev), 0);
	KUNIT_EXPECT_FALSE(test, pisa_has_free_blocks_rx(&dev, 0, first_memory_node));

	dev.pisa_rx_bufs = true;
	KUNIT_EXPECT_EQ(test, pisa_rx_gfp(&dev), __GFP_PISA_RW);

	p = alloc_pages_node(first_memory_node, GFP_KERNEL | pisa_rx_gfp(&dev), 0);
	KUNIT_ASSERT_NOT_NULL(test, p);
	if (p) {
		KUNIT_EXPECT_TRUE(test, is_pisa_page(p));
		KUNIT_EXPECT_EQ(test, pisa_meta_of_pfn(page_to_pfn(p))->prot,
				IOMMU_READ | IOMMU_WRITE);
		__free_page(p);
		KUNIT_EXPECT_TRUE(test, pisa_has_free_blocks_rx(&dev, 0, first_memory_node));
	}

	p_ro = alloc_pages(GFP_KERNEL | __GFP_COMP | __GFP_PISA,
			   SKB_FRAG_PAGE_ORDER);
	KUNIT_ASSERT_NOT_NULL(test, p_ro);
	if (p_ro) {
		KUNIT_EXPECT_TRUE(test, is_pisa_page(p_ro));
		KUNIT_EXPECT_EQ(test, pisa_meta_of_pfn(page_to_pfn(p_ro))->prot,
				IOMMU_READ);
		__free_pages(p_ro, SKB_FRAG_PAGE_ORDER);
	}

	n = alloc_pages_bulk_node(GFP_KERNEL | __GFP_PISA_RW, first_memory_node,
				  ARRAY_SIZE(bulk), bulk);
	KUNIT_EXPECT_EQ(test, n, ARRAY_SIZE(bulk));
	for (int i = 0; i < n; i++) {
		KUNIT_EXPECT_TRUE(test, is_pisa_page(bulk[i]));
		__free_page(bulk[i]);
	}
}

static void test_reservoir_and_scrubber(struct kunit *test)
{
	struct shrink_control sc = { .nr_to_scan = ULONG_MAX };
	unsigned int old_res = READ_ONCE(pisa_reservoir_max);
	unsigned int old_scrub = READ_ONCE(pisa_scrub_max);
	struct pisa_meta *meta;
	struct pisa_alloc *pa;
	struct page *p;
	int nid;

	KUNIT_ASSERT_EQ(test, pisa_meta_init(), 0);
	pisa_shrink_scan(NULL, &sc);

	/* Refill reservoir to 1 PISA page per memory node, then consume one. */
	WRITE_ONCE(pisa_reservoir_max, 1);
	pisa_schedule_reservoir();
	for_each_node_state(nid, N_MEMORY)
		flush_work(&pisa_nodes[nid].work);
	KUNIT_EXPECT_GE(test, pisa_reservoir_count(), 1UL);

	pa = pisa_node_pa(first_memory_node, SKB_FRAG_PAGE_ORDER, true);
	KUNIT_ASSERT_NOT_NULL(test, pa);
	p = pisa_alloc(pa, GFP_KERNEL);
	if (p) {
		meta = pisa_meta_of_pfn(page_to_pfn(p));
		/* Reservoir pages come pre-zeroed (all remaining blocks clean). */
		KUNIT_EXPECT_EQ(test, meta->nr_dirty, 0U);
		__free_pages(p, SKB_FRAG_PAGE_ORDER);
		pisa_pcp_drain(pa);
		if (!want_init_on_free()) {
			KUNIT_EXPECT_GE(test, meta->nr_dirty, 1U);

			/* Scrub the freed block and its PCP batch back into clean_bitmap. */
			pa->scrub_demand = meta->nr_dirty;
			WRITE_ONCE(pisa_scrub_max, 512);
			pisa_scrub_node(pa->nid);
			KUNIT_EXPECT_EQ(test, meta->nr_dirty, 0U);
			KUNIT_EXPECT_GE(test, pa->stats.block_scrub, 1ULL);
		}
	}

	/* Trim reservoirs back to 0. */
	for_each_node_state(nid, N_MEMORY)
		flush_work(&pisa_nodes[nid].work);
	WRITE_ONCE(pisa_reservoir_max, 0);
	pisa_schedule_reservoir();
	for_each_node_state(nid, N_MEMORY)
		flush_work(&pisa_nodes[nid].work);
	KUNIT_EXPECT_EQ(test, pisa_reservoir_count(), 0UL);

	WRITE_ONCE(pisa_reservoir_max, old_res);
	pisa_schedule_reservoir();
	WRITE_ONCE(pisa_scrub_max, old_scrub);
}

static void test_slub_page_alloc(struct kunit *test)
{
	struct kmem_cache *s;
	void *obj;

	KUNIT_ASSERT_EQ(test, pisa_meta_init(), 0);
	s = kmem_cache_create("pisa_kunit_slab", 1024, NULL,
			      SLAB_NO_MERGE | SLAB_CACHE_PISA_RO);
	KUNIT_ASSERT_NOT_NULL(test, s);

	obj = kmem_cache_alloc(s, GFP_KERNEL);
	KUNIT_EXPECT_NOT_NULL(test, obj);
	if (obj) {
		KUNIT_EXPECT_NOT_NULL(test, pisa_virt_to_page(obj));
		kmem_cache_free(s, obj);
	}

	kmem_cache_destroy(s);
}

static struct kunit_case pisa_meta_test_cases[] = {
	KUNIT_CASE(test_meta_init_and_roundtrip),
	KUNIT_CASE(test_meta_invalid_phys),
	KUNIT_CASE(test_meta_active_toggle),
	KUNIT_CASE(test_alloc_and_recycle),
	KUNIT_CASE(test_quarantine),
#ifdef CONFIG_IOMMU_DMA
	KUNIT_CASE(test_iova_helpers),
	KUNIT_CASE(test_map_and_domain_lifecycle),
#endif
	KUNIT_CASE(test_coherent_alloc_and_free),
	KUNIT_CASE(test_dev_pisa_attrs),
	KUNIT_CASE(test_pcp_cache),
	KUNIT_CASE(test_gfp_pisa),
	KUNIT_CASE(test_reservoir_and_scrubber),
	KUNIT_CASE(test_slub_page_alloc),
	{}
};

static struct kunit_suite pisa_meta_test_suite = {
	.name = "pisa_meta",
	.test_cases = pisa_meta_test_cases,
};

kunit_test_suite(pisa_meta_test_suite);
MODULE_DESCRIPTION("KUnit tests for struct pisa_meta table and PISA allocator");
MODULE_LICENSE("Dual BSD/GPL");
