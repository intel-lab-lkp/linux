// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2025 Broadcom.

#include <linux/pci.h>
#include <linux/vmalloc.h>
#include <rdma/ib_umem.h>
#include <rdma/iter.h>

#include <linux/bnge/hsi.h>
#include "bng_res.h"
#include "bng_roce_hsi.h"
#include "bng_sp.h"

bool bng_re_init_fw_state_rtr_enabled(struct bng_re_chip_ctx *chip_ctx)
{
	return chip_ctx->modes.init_fw_state_rtr;
}

/* Stats */
void bng_re_free_stats_ctx_mem(struct pci_dev *pdev,
			       struct bng_re_stats *stats)
{
	if (stats->dma) {
		dma_free_coherent(&pdev->dev, stats->size,
				  stats->dma, stats->dma_map);
	}
	memset(stats, 0, sizeof(*stats));
	stats->fw_id = -1;
}

int bng_re_alloc_stats_ctx_mem(struct pci_dev *pdev,
			       struct bng_re_chip_ctx *cctx,
			       struct bng_re_stats *stats)
{
	memset(stats, 0, sizeof(*stats));
	stats->fw_id = -1;
	stats->size = cctx->hw_stats_size;
	stats->dma = dma_alloc_coherent(&pdev->dev, stats->size,
					&stats->dma_map, GFP_KERNEL);
	if (!stats->dma)
		return -ENOMEM;

	return 0;
}

static void bng_free_pbl(struct bng_re_res  *res, struct bng_re_pbl *pbl,
			 bool is_umem)
{
	struct pci_dev *pdev = res->pdev;
	int i;

	/* User-memory leaf pages belong to the umem, only coherent pages
	 * allocated here are freed.
	 */
	if (!is_umem) {
		for (i = 0; i < pbl->pg_count; i++) {
			if (pbl->pg_arr[i])
				dma_free_coherent(&pdev->dev, pbl->pg_size,
						  (void *)((unsigned long)
							pbl->pg_arr[i] &
							PAGE_MASK),
						  pbl->pg_map_arr[i]);
			else
				dev_warn(&pdev->dev,
					 "PBL free pg_arr[%d] empty?!\n", i);
			pbl->pg_arr[i] = NULL;
		}
	}

	vfree(pbl->pg_arr);
	pbl->pg_arr = NULL;
	vfree(pbl->pg_map_arr);
	pbl->pg_map_arr = NULL;
	pbl->pg_count = 0;
	pbl->pg_size = 0;
}

/* Use the DMA address of each pinned user block as a leaf page */
static void bng_fill_user_dma_pages(struct bng_re_pbl *pbl,
				    struct bng_re_sg_info *sginfo)
{
	struct ib_block_iter biter;
	int i = 0;

	rdma_umem_for_each_dma_block(sginfo->umem, &biter, sginfo->pgsize) {
		pbl->pg_map_arr[i] = rdma_block_iter_dma_address(&biter);
		pbl->pg_count++;
		i++;
	}
}

static int bng_alloc_pbl(struct bng_re_res  *res,
			 struct bng_re_pbl *pbl,
			 struct bng_re_sg_info *sginfo)
{
	struct pci_dev *pdev = res->pdev;
	bool is_umem = false;
	u32 pages;
	int i;

	if (sginfo->nopte)
		return 0;
	if (sginfo->umem)
		pages = ib_umem_num_dma_blocks(sginfo->umem, sginfo->pgsize);
	else
		pages = sginfo->npages;

	/* Page ptr arrays. A user-memory leaf has no CPU page pointers, the
	 * pages belong to the umem, so only the DMA address array is needed.
	 */
	if (!sginfo->umem) {
		pbl->pg_arr = vzalloc(array_size(pages, sizeof(void *)));
		if (!pbl->pg_arr)
			return -ENOMEM;
	} else {
		pbl->pg_arr = NULL;
	}

	pbl->pg_map_arr = vmalloc_array(pages, sizeof(dma_addr_t));
	if (!pbl->pg_map_arr) {
		vfree(pbl->pg_arr);
		pbl->pg_arr = NULL;
		return -ENOMEM;
	}
	pbl->pg_count = 0;
	pbl->pg_size = sginfo->pgsize;

	if (!sginfo->umem) {
		for (i = 0; i < pages; i++) {
			pbl->pg_arr[i] = dma_alloc_coherent(&pdev->dev,
							    pbl->pg_size,
							    &pbl->pg_map_arr[i],
							    GFP_KERNEL);
			if (!pbl->pg_arr[i])
				goto fail;
			pbl->pg_count++;
		}
	} else {
		is_umem = true;
		bng_fill_user_dma_pages(pbl, sginfo);
	}

	return 0;
fail:
	bng_free_pbl(res, pbl, is_umem);
	return -ENOMEM;
}

void bng_re_free_hwq(struct bng_re_res *res,
		     struct bng_re_hwq *hwq)
{
	int i;

	if (!hwq->max_elements)
		return;
	if (hwq->level >= BNG_PBL_LVL_MAX)
		return;

	for (i = 0; i < hwq->level + 1; i++) {
		/* Only the leaf level can hold user memory */
		bng_free_pbl(res, &hwq->pbl[i],
			     i == hwq->level && hwq->is_user);
	}

	hwq->level = BNG_PBL_LVL_MAX;
	hwq->max_elements = 0;
	hwq->element_size = 0;
	hwq->prod = 0;
	hwq->cons = 0;
}

/* All HWQs are power of 2 in size */
int bng_re_alloc_init_hwq(struct bng_re_hwq *hwq,
			  struct bng_re_hwq_attr *hwq_attr)
{
	u32 npages, pg_size;
	struct bng_re_sg_info sginfo = {};
	u32 depth, stride, npbl, npde;
	dma_addr_t *src_phys_ptr, **dst_virt_ptr;
	struct bng_re_res *res;
	struct pci_dev *pdev;
	int i, rc, lvl;

	res = hwq_attr->res;
	pdev = res->pdev;
	pg_size = hwq_attr->sginfo->pgsize;
	hwq->level = BNG_PBL_LVL_MAX;

	depth = roundup_pow_of_two(hwq_attr->depth);
	stride = roundup_pow_of_two(hwq_attr->stride);

	if (!hwq_attr->sginfo->umem) {
		hwq->is_user = false;
		npages = (depth * stride) / pg_size;
		if ((depth * stride) % pg_size)
			npages++;
		if (!npages)
			return -EINVAL;
		hwq_attr->sginfo->npages = npages;
	} else {
		/* The page count is dictated by the pinned user memory */
		npages = ib_umem_num_dma_blocks(hwq_attr->sginfo->umem,
						hwq_attr->sginfo->pgsize);
		hwq->is_user = true;
	}

	if (npages == MAX_PBL_LVL_0_PGS && !hwq_attr->sginfo->nopte) {
		/* This request is Level 0, map PTE */
		rc = bng_alloc_pbl(res, &hwq->pbl[BNG_PBL_LVL_0], hwq_attr->sginfo);
		if (rc)
			goto fail;
		hwq->level = BNG_PBL_LVL_0;
		goto done;
	}

	if (npages >= MAX_PBL_LVL_0_PGS) {
		if (npages > MAX_PBL_LVL_1_PGS) {
			u32 flag = PTU_PTE_VALID;
			/* 2 levels of indirection */
			npbl = npages >> MAX_PBL_LVL_1_PGS_SHIFT;
			if (npages % BIT(MAX_PBL_LVL_1_PGS_SHIFT))
				npbl++;
			npde = npbl >> MAX_PDL_LVL_SHIFT;
			if (npbl % BIT(MAX_PDL_LVL_SHIFT))
				npde++;
			/* Alloc PDE pages. The PDE and PBL levels always use the
			 * system page size, only the leaf pages of a user MR use
			 * the (possibly much larger) buffer page size.
			 */
			sginfo.pgsize = npde * PAGE_SIZE;
			sginfo.npages = 1;
			rc = bng_alloc_pbl(res, &hwq->pbl[BNG_PBL_LVL_0], &sginfo);
			if (rc)
				goto fail;

			/* Alloc PBL pages */
			sginfo.npages = npbl;
			sginfo.pgsize = PAGE_SIZE;
			rc = bng_alloc_pbl(res, &hwq->pbl[BNG_PBL_LVL_1], &sginfo);
			if (rc)
				goto fail;
			/* Fill PDL with PBL page pointers */
			dst_virt_ptr =
				(dma_addr_t **)hwq->pbl[BNG_PBL_LVL_0].pg_arr;
			src_phys_ptr = hwq->pbl[BNG_PBL_LVL_1].pg_map_arr;
			for (i = 0; i < hwq->pbl[BNG_PBL_LVL_1].pg_count; i++)
				dst_virt_ptr[0][i] = src_phys_ptr[i] | flag;

			/* Alloc or init PTEs */
			rc = bng_alloc_pbl(res, &hwq->pbl[BNG_PBL_LVL_2],
					   hwq_attr->sginfo);
			if (rc)
				goto fail;
			hwq->level = BNG_PBL_LVL_2;
			if (hwq_attr->sginfo->nopte)
				goto done;
			/* Fill PBLs with PTE pointers */
			dst_virt_ptr =
				(dma_addr_t **)hwq->pbl[BNG_PBL_LVL_1].pg_arr;
			src_phys_ptr = hwq->pbl[BNG_PBL_LVL_2].pg_map_arr;
			for (i = 0; i < hwq->pbl[BNG_PBL_LVL_2].pg_count; i++) {
				dst_virt_ptr[PTR_PG(i)][PTR_IDX(i)] =
					src_phys_ptr[i] | PTU_PTE_VALID;
			}
			if (hwq_attr->type == BNG_HWQ_TYPE_QUEUE) {
				/* Find the last pg of the size */
				i = hwq->pbl[BNG_PBL_LVL_2].pg_count;
				dst_virt_ptr[PTR_PG(i - 1)][PTR_IDX(i - 1)] |=
								  PTU_PTE_LAST;
				if (i > 1)
					dst_virt_ptr[PTR_PG(i - 2)]
						    [PTR_IDX(i - 2)] |=
						    PTU_PTE_NEXT_TO_LAST;
			}
		} else { /* pages < 512 npbl = 1, npde = 0 */
			u32 flag = PTU_PTE_VALID;

			/* 1 level of indirection */
			npbl = npages >> MAX_PBL_LVL_1_PGS_SHIFT;
			if (npages % BIT(MAX_PBL_LVL_1_PGS_SHIFT))
				npbl++;
			sginfo.npages = npbl;
			sginfo.pgsize = PAGE_SIZE;
			/* Alloc PBL page */
			rc = bng_alloc_pbl(res, &hwq->pbl[BNG_PBL_LVL_0], &sginfo);
			if (rc)
				goto fail;
			/* Alloc or init  PTEs */
			rc = bng_alloc_pbl(res, &hwq->pbl[BNG_PBL_LVL_1],
					   hwq_attr->sginfo);
			if (rc)
				goto fail;
			hwq->level = BNG_PBL_LVL_1;
			if (hwq_attr->sginfo->nopte)
				goto done;
			/* Fill PBL with PTE pointers */
			dst_virt_ptr =
				(dma_addr_t **)hwq->pbl[BNG_PBL_LVL_0].pg_arr;
			src_phys_ptr = hwq->pbl[BNG_PBL_LVL_1].pg_map_arr;
			for (i = 0; i < hwq->pbl[BNG_PBL_LVL_1].pg_count; i++)
				dst_virt_ptr[PTR_PG(i)][PTR_IDX(i)] =
					src_phys_ptr[i] | flag;
			if (hwq_attr->type == BNG_HWQ_TYPE_QUEUE) {
				/* Find the last pg of the size */
				i = hwq->pbl[BNG_PBL_LVL_1].pg_count;
				dst_virt_ptr[PTR_PG(i - 1)][PTR_IDX(i - 1)] |=
								  PTU_PTE_LAST;
				if (i > 1)
					dst_virt_ptr[PTR_PG(i - 2)]
						    [PTR_IDX(i - 2)] |=
						    PTU_PTE_NEXT_TO_LAST;
			}
		}
	}
done:
	hwq->prod = 0;
	hwq->cons = 0;
	hwq->pdev = pdev;
	hwq->depth = hwq_attr->depth;
	hwq->max_elements = hwq->depth;
	hwq->element_size = stride;
	hwq->qe_ppg = pg_size / stride;
	/* For direct access to the elements */
	lvl = hwq->level;
	if (hwq_attr->sginfo->nopte && hwq->level)
		lvl = hwq->level - 1;
	hwq->pbl_ptr = hwq->pbl[lvl].pg_arr;
	hwq->pbl_dma_ptr = hwq->pbl[lvl].pg_map_arr;
	spin_lock_init(&hwq->lock);

	return 0;
fail:
	bng_re_free_hwq(res, hwq);
	return -ENOMEM;
}

void bng_res_unmap_db_bar(struct bng_re_res *res)
{
	struct bng_re_reg_desc *reg;

	reg = &res->dpi_tbl.ucreg;
	if (reg->bar_reg)
		iounmap(reg->bar_reg);
	reg->bar_reg = NULL;
	reg->bar_base = 0;
	reg->len = 0;
	reg->bar_id = 0;
}

int bng_res_map_db_bar(struct bng_re_res *res)
{
	struct bng_re_reg_desc *ucreg;
	struct bng_re_reg_desc *wcreg;
	unsigned long bar_len;

	wcreg = &res->dpi_tbl.wcreg;
	wcreg->bar_id = RCFW_DBR_PCI_BAR_REGION;
	wcreg->bar_base = pci_resource_start(res->pdev, wcreg->bar_id);

	ucreg = &res->dpi_tbl.ucreg;
	ucreg->bar_id = RCFW_DBR_PCI_BAR_REGION;
	ucreg->bar_base = pci_resource_start(res->pdev, ucreg->bar_id);
	bar_len = pci_resource_len(res->pdev, ucreg->bar_id);
	if (ucreg->offset >= bar_len ||
	    bar_len - ucreg->offset < PAGE_SIZE) {
		dev_err(&res->pdev->dev,
			"invalid dbr offset 0x%lx for BAR length 0x%lx",
			(unsigned long)ucreg->offset, bar_len);
		return -EINVAL;
	}
	ucreg->len = ucreg->offset + PAGE_SIZE;
	ucreg->bar_reg = ioremap(ucreg->bar_base, ucreg->len);
	if (!ucreg->bar_reg) {
		dev_err(&res->pdev->dev, "privileged dpi map failed!");
		return -ENOMEM;
	}

	return 0;
}

static void bng_res_free_dpi_tbl(struct bng_re_dpi_tbl *dpit)
{
	bitmap_free(dpit->tbl);
	kfree(dpit->app_tbl);
	dpit->tbl = NULL;
	dpit->app_tbl = NULL;
	dpit->max = 0;
}

static int bng_res_alloc_dpi_tbl(struct bng_re_res *res,
				 struct bng_re_dev_attr *dev_attr)
{
	struct bng_re_dpi_tbl *dpit;
	struct bng_re_reg_desc *reg;
	unsigned long bar_len, first_dpi, fw_max;

	dpit = &res->dpi_tbl;
	reg = &dpit->wcreg;

	/*
	 * User doorbell pages are mapped one CPU page at a time starting at
	 * the WC offset, while DPI numbers count HW doorbell pages from the
	 * UC offset. bnge page-aligns the WC offset but the UC offset only
	 * has 1KB granularity, so require only HW doorbell page alignment
	 * of the delta.
	 */
	if (reg->offset < dpit->ucreg.offset ||
	    !IS_ALIGNED(reg->offset, PAGE_SIZE) ||
	    !IS_ALIGNED(reg->offset - dpit->ucreg.offset,
			BNG_RE_DB_PAGE_SIZE)) {
		dev_err(&res->pdev->dev,
			"Invalid WC DB offset 0x%lx (UC DB offset 0x%lx)\n",
			reg->offset, dpit->ucreg.offset);
		return -EINVAL;
	}

	bar_len = pci_resource_len(res->pdev, reg->bar_id);

	if (reg->offset >= bar_len) {
		dev_err(&res->pdev->dev,
			"Invalid DB offset 0x%lx for BAR length 0x%lx\n",
			reg->offset, bar_len);
		return -EINVAL;
	}

	dpit->max = min_t(unsigned long, (bar_len - reg->offset) / PAGE_SIZE,
			  U32_MAX);
	if (dev_attr->max_dpi) {
		/*
		 * User DPI values start at first_dpi and step by
		 * PAGE_SIZE / BNG_RE_DB_PAGE_SIZE per table entry. Keep the
		 * highest DPI value handed out below the FW max_dpi limit.
		 */
		first_dpi = (reg->offset - dpit->ucreg.offset) /
			    BNG_RE_DB_PAGE_SIZE;
		fw_max = 0;
		if (first_dpi < dev_attr->max_dpi)
			fw_max = (dev_attr->max_dpi - 1 - first_dpi) /
				 (PAGE_SIZE / BNG_RE_DB_PAGE_SIZE) + 1;
		dpit->max = min_t(unsigned long, dpit->max, fw_max);
	}
	if (!dpit->max) {
		dev_err(&res->pdev->dev, "No DPIs available in doorbell BAR\n");
		return -EINVAL;
	}

	dpit->app_tbl = kcalloc(dpit->max, sizeof(void *), GFP_KERNEL);
	if (!dpit->app_tbl)
		return -ENOMEM;

	dpit->tbl = bitmap_zalloc(dpit->max, GFP_KERNEL);
	if (!dpit->tbl) {
		kfree(dpit->app_tbl);
		dpit->app_tbl = NULL;
		dev_err(&res->pdev->dev,
			"DPI tbl allocation failed for %u DPIs", dpit->max);
		return -ENOMEM;
	}

	bitmap_fill(dpit->tbl, dpit->max);
	dpit->priv_db = dpit->ucreg.bar_reg + dpit->ucreg.offset;
	return 0;
}

static int bng_res_alloc_reftbl(struct bng_re_reftbl *tbl, u32 max)
{
	tbl->max = max;
	tbl->rec = vzalloc(sizeof(*tbl->rec) * max);
	if (!tbl->rec)
		return -ENOMEM;
	spin_lock_init(&tbl->lock);
	return 0;
}

static void bng_res_free_reftbls(struct bng_re_res *res)
{
	struct bng_re_reftbl *tbl;

	tbl = &res->reftbl.qpref;
	vfree(tbl->rec);
}

static int bng_res_alloc_reftbls(struct bng_re_res *res, struct bng_re_dev_attr *dattr)
{
	struct bng_re_reftbl *tbl;
	u32 res_cnt;
	int rc;

	/*
	 * Allocate one extra entry to hold QP1 info, stored at the last
	 * entry of the table, and decrement tbl->max so that it is the
	 * index of that entry. GET_REFTBL_INDEX() subtracts one more from
	 * tbl->max before the modulo, so a QP id maps to an index between
	 * 0 and tbl->max - 2. The entry at tbl->max - 1 is never used.
	 *
	 * The XID pool is wider than max_qp by the fast-QP metadata entries
	 * (see bng_re_init_xid_tables()), so a QP XID can lie past max_qp. Size
	 * the table to cover that whole range, otherwise two live QPs whose XIDs
	 * differ by the modulus would share one entry.
	 */
	res_cnt = max_t(u32, BNG_RE_MAX_QPC_COUNT + 1 + BNG_RE_DEF_FAST_QPMD_ENTRIES,
			dattr->max_qp + BNG_RE_DEF_FAST_QPMD_ENTRIES);
	tbl = &res->reftbl.qpref;
	res_cnt++;
	rc = bng_res_alloc_reftbl(tbl, res_cnt);
	if (rc)
		return rc;

	tbl->max--;

	return 0;
}

void bng_res_free_tbls(struct bng_re_res *res)
{
	bng_res_free_reftbls(res);
	ida_destroy(&res->pd_ida);
	mutex_lock(&res->dpi_tbl_lock);
	bng_res_free_dpi_tbl(&res->dpi_tbl);
	mutex_unlock(&res->dpi_tbl_lock);
	bng_sp_free_sgid_tbl(&res->sgid_tbl);
}

int bng_res_alloc_init_tbls(struct bng_re_res *res)
{
	int rc;

	rc = bng_res_alloc_reftbls(res, res->dattr);
	if (rc)
		return rc;

	ida_init(&res->pd_ida);

	rc = bng_res_alloc_dpi_tbl(res, res->dattr);
	if (rc) {
		dev_err(&res->pdev->dev, "DPI tbl alloc failed\n");
		goto free_pd_ida;
	}

	rc = bng_sp_alloc_sgid_tbl(&res->sgid_tbl,
				   res->dattr->max_sgid);
	if (rc) {
		dev_err(&res->pdev->dev, "SGID tbl alloc failed\n");
		goto free_dpi_tbl;
	}

	return 0;

free_dpi_tbl:
	bng_res_free_dpi_tbl(&res->dpi_tbl);
free_pd_ida:
	ida_destroy(&res->pd_ida);
	bng_res_free_reftbls(res);

	return rc;
}

int bng_re_alloc_dpi(struct bng_re_res *res,
		     struct bng_re_dpi *dpi,
		     void *app, enum bng_re_dpi_type type)
{
	struct bng_re_dpi_tbl *dpit = &res->dpi_tbl;
	struct bng_re_reg_desc *reg;
	u32 bit_num;
	u64 umaddr;
	int rc = 0;

	reg = &dpit->wcreg;
	mutex_lock(&res->dpi_tbl_lock);
	if (!dpit->tbl) {
		rc = -ENOMEM;
		goto unlock;
	}
	bit_num = find_first_bit(dpit->tbl, dpit->max);
	if (bit_num >= dpit->max) {
		rc = -ENOMEM;
		goto unlock;
	}
	clear_bit(bit_num, dpit->tbl);
	dpit->app_tbl[bit_num] = app;
	dpi->bit = bit_num;
	dpi->dpi = (reg->offset - dpit->ucreg.offset +
		    (unsigned long)bit_num * PAGE_SIZE) / BNG_RE_DB_PAGE_SIZE;
	umaddr = reg->bar_base + reg->offset + bit_num * PAGE_SIZE;
	dpi->umdbr = umaddr;
	switch (type) {
	case BNG_RE_DPI_TYPE_KERNEL:
		dpi->umdbr = dpit->ucreg.bar_base +
			     dpit->ucreg.offset + bit_num * PAGE_SIZE;
		dpi->dbr = dpit->priv_db;
		dpi->dpi = dpi->bit;
		break;
	case BNG_RE_DPI_TYPE_WC:
		dpi->dbr = ioremap_wc(umaddr, PAGE_SIZE);
		if (!dpi->dbr) {
			dev_err(&res->pdev->dev, "WC DB remap failed\n");
			rc = -ENOMEM;
		}
		break;
	case BNG_RE_DPI_TYPE_UC:
		/*
		 * User space rings this page through its own mmap of umdbr.
		 * The kernel mapping is kept so that the driver can also ring
		 * doorbells of user objects on this page; future patches use
		 * it for doorbell drop recovery and for driver-managed rings
		 * of user QPs.
		 */
		dpi->dbr = ioremap(umaddr, PAGE_SIZE);
		if (!dpi->dbr) {
			dev_err(&res->pdev->dev, "UC DB remap failed\n");
			rc = -ENOMEM;
		}
		break;
	default:
		rc = -EINVAL;
		break;
	}

	if (rc) {
		set_bit(bit_num, dpit->tbl);
		dpit->app_tbl[bit_num] = NULL;
		goto unlock;
	}
	dpi->type = type;
unlock:
	mutex_unlock(&res->dpi_tbl_lock);
	return rc;
}

int bng_re_dealloc_dpi(struct bng_re_res *res,
		       struct bng_re_dpi *dpi)
{
	struct bng_re_dpi_tbl *dpit = &res->dpi_tbl;
	int rc = 0;

	mutex_lock(&res->dpi_tbl_lock);
	if (dpi->bit >= dpit->max) {
		dev_warn(&res->pdev->dev,
			 "Invalid DPI? dpi = %d, bit = %d\n",
			 dpi->dpi, dpi->bit);
		rc = -EINVAL;
		goto release;
	}

	/* Check ownership first so a repeated free cannot unmap anything */
	if (test_and_set_bit(dpi->bit, dpit->tbl)) {
		dev_warn(&res->pdev->dev,
			 "Freeing an unused DPI? dpi = %d, bit = %d\n",
			 dpi->dpi, dpi->bit);
		dev_warn(&res->pdev->dev,
			 "umdbr = %lld, dbr = %p, type = %d\n",
			 dpi->umdbr, dpi->dbr, dpi->type);
		dev_warn(&res->pdev->dev,
			 "dpit max = %d, priv_db = %p\n",
			 dpit->max, dpit->priv_db);
		rc = -EINVAL;
		goto unlock;
	}
	if (dpit->app_tbl)
		dpit->app_tbl[dpi->bit] = NULL;
release:
	if (dpi->dbr && dpi->type != BNG_RE_DPI_TYPE_KERNEL)
		iounmap(dpi->dbr);
	memset(dpi, 0, sizeof(*dpi));
	/* Bit 0 is a valid index: make a stale dpi fail the range check */
	dpi->bit = U32_MAX;
unlock:
	mutex_unlock(&res->dpi_tbl_lock);
	return rc;
}
