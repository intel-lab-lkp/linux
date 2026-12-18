// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2025 Broadcom.

#include <linux/init.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/ethtool.h>
#include <linux/netdevice.h>
#include <net/netdev_lock.h>

#include "bnge.h"
#include "bnge_hwrm.h"
#include "bnge_hwrm_lib.h"
#include "bnge_resc.h"
#include "bnge_vnic.h"
#include "bnge_filter.h"
#include "bnge_txrx.h"

static u16 bnge_get_max_func_irqs(struct bnge_dev *bd)
{
	struct bnge_hw_resc *hw_resc = &bd->hw_resc;

	return min_t(u16, hw_resc->max_irqs, hw_resc->max_nqs);
}

bool bnge_aux_has_enough_resources(struct bnge_dev *bd)
{
	return bnge_is_roce_en(bd) &&
	       bd->aux_num_msix >= BNGE_MIN_ROCE_MSIX &&
	       bd->aux_num_stat_ctxs >= BNGE_MIN_ROCE_STAT_CTXS;
}

static int bnge_aux_get_dflt_msix(void)
{
	return clamp_t(int, num_online_cpus() + 1, BNGE_MIN_ROCE_MSIX,
		       BNGE_MAX_ROCE_MSIX);
}

/* Each usable vector needs both a PCI allocation and a firmware NQ. */
static u16 bnge_avail_vectors(struct bnge_dev *bd)
{
	return min(bd->irqs_acquired, bd->l2_res_pool.nq);
}

/* An unloaded auxiliary driver lends its extra NQs to L2. */
static u16 bnge_l2_nq_limit(struct bnge_dev *bd)
{
	u16 hold = bnge_is_roce_en(bd) ? bd->aux_num_msix : 0;
	u16 vectors = bnge_avail_vectors(bd);

	return vectors > hold ? vectors - hold : 0;
}

/* Number of NQ structures to keep: the most NQs L2 can ever use. RoCE holds
 * some vectors now, but gives them back when it unloads or is disabled, so
 * the structures are sized for all of them. An NQ that is not in use has no
 * IRQ, no memory and no ring map.
 */
u16 bnge_max_nqs(struct bnge_dev *bd)
{
	return bnge_avail_vectors(bd);
}

/* NQ0 owns slot 0. The data NQs are anchored at the top of the usable
 * vectors, so RoCE grows up from slot 1 and L2 grows down without either
 * having to move an IRQ the other already holds.
 */
int bnge_nq_irq_idx(struct bnge_dev *bd, int nq_idx)
{
	if (nq_idx < BNGE_FIRST_OPEN_NQ)
		return nq_idx;

	return bnge_avail_vectors(bd) - nq_idx;
}

/* Give RoCE the vectors from slot 1 up to the lowest slot L2's data NQs
 * hold, at most what it asks for.
 */
int bnge_aux_alloc_msix(struct bnge_dev *bd)
{
	int lowest = bnge_avail_vectors(bd);
	int msix;

	if (bd->nq_nr_rings > BNGE_FIRST_OPEN_NQ)
		lowest = bnge_nq_irq_idx(bd, bd->nq_nr_rings - 1);

	msix = min(bnge_aux_get_dflt_msix(), lowest - BNGE_FIRST_OPEN_NQ);
	if (msix < BNGE_MIN_ROCE_MSIX)
		return -ENOMEM;

	bd->aux_num_msix = msix;
	return 0;
}

static int bnge_get_dflt_aux_stat_ctxs(struct bnge_dev *bd)
{
	int stat_ctx = 0;

	if (bnge_is_roce_en(bd)) {
		stat_ctx = BNGE_MIN_ROCE_STAT_CTXS;

		if (!bd->pf.port_id && bd->port_count > 1)
			stat_ctx++;
	}

	return stat_ctx;
}

int bnge_cal_nr_rss_ctxs(u16 rx_rings)
{
	if (!rx_rings)
		return 0;

	return min_t(int, bnge_adjust_pow_two(rx_rings - 1,
					      BNGE_RSS_TABLE_ENTRIES),
		     BNGE_RSS_TABLE_MAX_TBL);
}

u32 bnge_get_rxfh_indir_size(struct bnge_dev *bd)
{
	return bnge_cal_nr_rss_ctxs(bd->rx_nr_rings) *
	       BNGE_RSS_TABLE_ENTRIES;
}

static void bnge_copy_reserved_rings(struct bnge_dev *bd,
				     struct bnge_hw_rings *hwr)
{
	struct bnge_hw_resc *hw_resc = &bd->hw_resc;

	hwr->tx = hw_resc->resv_tx_rings;
	hwr->rx = hw_resc->resv_rx_rings;
	hwr->nq = hw_resc->resv_irqs;
	hwr->cmpl = hw_resc->resv_cp_rings;
	hwr->vnic = hw_resc->resv_vnics;
	hwr->stat = hw_resc->resv_stat_ctxs;
	hwr->rss_ctx = hw_resc->resv_rsscos_ctxs;
}

/* Reserve just the firmware NQ ceiling for the PCI vector allocation. */
int bnge_reserve_nq(struct bnge_dev *bd)
{
	struct bnge_hw_rings res = { .nq = bnge_get_max_func_irqs(bd) };
	int rc;

	rc = bnge_hwrm_reserve_rings(bd, &res);
	if (rc)
		return rc;
	if (!bd->hw_resc.resv_irqs)
		return -ENOMEM;

	bd->l2_res_pool.nq = bd->hw_resc.resv_irqs;
	return 0;
}

static u16 bnge_mpc_roce_rings(void)
{
	return BNGE_ROCE_MPC_RINGS;
}

/* The TX rings, and the same number of CQs, that the MPC channels of every
 * user hold back from L2. Add the rings of a new MPC user here.
 */
static u16 bnge_mpc_total_rings(struct bnge_dev *bd)
{
	return bnge_is_roce_en(bd) ? bnge_mpc_roce_rings() : 0;
}

static bool bnge_l2_min_ok(const struct bnge_hw_rings *res)
{
	return res->nq >= BNGE_MIN_L2_NQS && res->tx >= BNGE_MIN_L2_TX_RINGS &&
	       res->cmpl >= BNGE_MIN_L2_CMPL_RINGS &&
	       res->rx >= BNGE_POOL_RX_PER_CHAN &&
	       res->stat >= BNGE_MIN_L2_STAT_CTXS &&
	       res->vnic >= BNGE_MIN_L2_VNICS &&
	       res->rss_ctx >= bnge_cal_nr_rss_ctxs(1) * BNGE_MIN_L2_VNICS;
}

static bool bnge_roce_min_ok(const struct bnge_dev *bd,
			     const struct bnge_hw_rings *res)
{
	return res->tx >= BNGE_MIN_L2_TX_RINGS + bnge_mpc_roce_rings() &&
	       res->cmpl >= BNGE_MIN_L2_CMPL_RINGS + bnge_mpc_roce_rings() &&
	       res->stat >= BNGE_MIN_L2_STAT_CTXS + bd->aux_num_stat_ctxs &&
	       res->nq >= BNGE_MIN_L2_NQS + BNGE_MIN_ROCE_MSIX;
}

static void bnge_roce_drop(struct bnge_dev *bd)
{
	dev_warn(bd->dev, "Insufficient reserved resources for RoCE\n");
	bd->flags &= ~BNGE_EN_ROCE;
	bd->aux_num_msix = 0;
	bd->aux_num_stat_ctxs = 0;
}

/* NQs are shared by TX traffic classes, but each TX ring needs a CQ. Reserve
 * for the worst case of the two layouts: every NQ a channel with its TCs, or
 * half as many channels that each also own their XDP TX rings (XDP takes a
 * second NQ per channel), and the MPC rings of every user.
 */
static void bnge_build_max_res(struct bnge_dev *bd, struct bnge_hw_rings *res)
{
	u8 max_tc = clamp_t(u8, bd->max_tc, 1, BNGE_MAX_QUEUE);
	struct bnge_hw_resc *hw = &bd->hw_resc;
	u16 rx_per = BNGE_POOL_RX_PER_CHAN;
	unsigned int tx, l2_tx, cmpl, tx_plain, tx_xdp, xdp_rx;
	u16 rx;

	res->nq = bd->irqs_acquired;
	rx = min_t(u16, hw->max_rx_rings / rx_per, res->nq);
	rx = min_t(u16, rx, BNGE_MAX_RSS_TABLE_ENTRIES);
	res->rx = rx * rx_per;
	/* With XDP each channel takes a second NQ, so only half of the NQs
	 * are channels. Ask for the larger of the two worst cases: every NQ a
	 * channel with its TCs, or half as many channels with XDP TX rings too.
	 */
	xdp_rx = min_t(unsigned int, rx, res->nq / 2);
	tx_plain = res->nq * max_tc;
	tx_xdp = xdp_rx * (max_tc + BNGE_XDP_TX_PER_NAPI);
	l2_tx = max(tx_plain, tx_xdp);
	/* Leave TX rings and CQs for the MPC channels. */
	tx = l2_tx + bnge_mpc_total_rings(bd);
	res->tx = min_t(unsigned int, hw->max_tx_rings, tx);
	cmpl = max(rx + tx_plain, xdp_rx + tx_xdp) + bnge_mpc_total_rings(bd);
	res->cmpl = min_t(unsigned int, hw->max_cp_rings, cmpl);
	res->stat = min_t(unsigned int, res->nq, hw->max_stat_ctxs);
	res->vnic = hw->max_vnics;
	res->rss_ctx = hw->max_rsscos_ctxs;
}

int bnge_reserve_resources(struct bnge_dev *bd)
{
	struct bnge_hw_rings res = {};
	int rc;

	bnge_build_max_res(bd, &res);
	rc = bnge_hwrm_reserve_rings(bd, &res);
	if (rc)
		return rc;

	/* The QCFG reply after FUNC_CFG is the grant for every resource,
	 * VNICs and RSS contexts included, as in bnxt_en. The pool must not
	 * claim more than was reserved.
	 */
	bnge_copy_reserved_rings(bd, &res);
	if (!bnge_l2_min_ok(&res))
		return -ENOMEM;

	/* Preserve L2's minimum and admit RoCE. RoCE's NQs stay in the full
	 * pool and bnge_l2_nq_limit() holds them from L2.
	 */
	if (bnge_is_roce_en(bd)) {
		if (bnge_roce_min_ok(bd, &res)) {
			res.tx -= bnge_mpc_roce_rings();
			res.cmpl -= bnge_mpc_roce_rings();
			res.stat -= bd->aux_num_stat_ctxs;
			bd->aux_num_msix = BNGE_MIN_ROCE_MSIX;
			bd->roce_share_held = true;
		} else {
			bnge_roce_drop(bd);
		}
	}

	bd->l2_res_pool = res;

	return 0;
}

/* Give rings that were held back from L2 to the pool again. */
static void bnge_pool_return(struct bnge_dev *bd, u16 tx, u16 cmpl, u16 stat)
{
	struct bnge_hw_rings *pool = &bd->l2_res_pool;

	pool->tx += tx;
	pool->cmpl += cmpl;
	pool->stat += stat;
}

/* Give RoCE's TX/CQ/statistics share back to L2 once RoCE is disabled.
 *
 * RoCE is enabled only while the device is probed, so nothing can ask for
 * the share again before a new probe rebuilds the pool from the firmware
 * grant. A runtime re-enable path would have to carve the share out again.
 */
static void bnge_release_roce_share(struct bnge_dev *bd)
{
	if (!bd->roce_share_held)
		return;

	/* The flag may already be clear, so count the rings as they were held. */
	bnge_pool_return(bd, bnge_mpc_roce_rings(), bnge_mpc_roce_rings(),
			 bd->aux_num_stat_ctxs);
	bd->aux_num_msix = 0;
	bd->aux_num_stat_ctxs = 0;
	bd->roce_share_held = false;
}

/* Turn RoCE off and give its share back to L2. */
void bnge_disable_roce(struct bnge_dev *bd)
{
	if (bd->netdev)
		netdev_assert_locked(bd->netdev);

	bd->flags &= ~BNGE_EN_ROCE;
	bnge_release_roce_share(bd);
}

/* VNICs in use: the default and the NTUPLE VNIC, plus one per RSS context. */
static u16 bnge_total_vnics(struct bnge_dev *bd)
{
	u16 vnics = BNGE_BASE_VNICS;

	if (bd->netdev) {
		struct bnge_net *bn = netdev_priv(bd->netdev);

		vnics += bn->num_rss_ctx;
	}

	return vnics;
}

static u16 bnge_pool_channels(struct bnge_dev *bd, bool shared, bool agg)
{
	const struct bnge_hw_rings *pool = &bd->l2_res_pool;
	u16 rx_per = agg ? BNGE_POOL_RX_PER_CHAN : 1;
	u16 tcs = max_t(u8, bd->num_tc, 1);
	u16 xdp, nq_per, ch;

	/* A shared channel with XDP also owns its XDP TX rings and their CQs. */
	xdp = shared && rcu_access_pointer(bd->xdp_prog) ?
	      BNGE_XDP_TX_PER_NAPI : 0;
	/* The NAPI of a channel with XDP cannot also serve its regular TX
	 * rings, so XDP takes a second NQ per channel.
	 */
	nq_per = shared ? 1 + !!xdp : 2;
	ch = bnge_l2_nq_limit(bd) / nq_per;

	ch = min_t(u16, ch, pool->rx / rx_per);
	ch = min_t(u16, ch, pool->tx / (tcs + xdp));
	ch = min_t(u16, ch, pool->cmpl / (tcs + 1 + xdp));
	ch = min_t(u16, ch, pool->stat / nq_per);
	ch = min_t(u16, ch, BNGE_MAX_RSS_TABLE_ENTRIES);
	/* Each RSS context addresses one block of the indirection table, and
	 * every VNIC needs a full set of them: the default, the NTUPLE and
	 * those of the user's RSS contexts.
	 */
	while (ch && bnge_cal_nr_rss_ctxs(ch) * bnge_total_vnics(bd) >
	       pool->rss_ctx)
		ch--;

	return ch;
}

/* Largest combined or separate channel count the pool and RoCE's current
 * hold allow. A channel needs an aggregation ring behind its RX ring only
 * while the device runs with jumbo frames or TPA, so the RX ring count per
 * channel follows that state, like in bnge_check_channels().
 */
u16 bnge_max_channels(struct bnge_dev *bd, bool shared)
{
	return bnge_pool_channels(bd, shared, bnge_is_agg_reqd(bd));
}

/* Check @rx RX rings and @tx_per_tc TX rings per TC against the pool and the
 * vectors RoCE leaves to L2. Shared channels run one RX and one TX ring on
 * each NQ.
 */
int bnge_check_channels(struct bnge_dev *bd, u16 rx, u16 tx_per_tc,
			bool shared)
{
	u16 rx_per = bnge_is_agg_reqd(bd) ? BNGE_POOL_RX_PER_CHAN : 1;
	const struct bnge_hw_rings *pool = &bd->l2_res_pool;
	u16 tcs = max_t(u8, bd->num_tc, 1);
	unsigned int xdp_tx, tx, cmpl, nq;

	if (!rx || !tx_per_tc || rx > BNGE_MAX_RSS_TABLE_ENTRIES ||
	    (shared && rx != tx_per_tc))
		return -EINVAL;

	xdp_tx = shared && rcu_access_pointer(bd->xdp_prog) ?
		 rx * BNGE_XDP_TX_PER_NAPI : 0;
	tx = tx_per_tc * tcs + xdp_tx;
	cmpl = rx + tx;
	nq = shared ? rx * (1 + !!xdp_tx) : rx + tx_per_tc;

	if (rx * rx_per > pool->rx || tx > pool->tx ||
	    cmpl > pool->cmpl || nq > pool->stat ||
	    nq > bnge_l2_nq_limit(bd) ||
	    bnge_cal_nr_rss_ctxs(rx) * bnge_total_vnics(bd) > pool->rss_ctx)
		return -ENOSPC;

	return 0;
}

/* Find a pair of separate RX and TX limits that fit the shared pool
 * together. Start with one of each and grow RX, then TX, while the
 * pool has room. RoCE can take spare vectors and lower these limits
 * below one of the current counts without changing the active layout.
 */
void bnge_max_separate_channels(struct bnge_dev *bd, u16 *max_rx, u16 *max_tx)
{
	u16 rx = 1, tx = 1;
	bool grew;

	*max_rx = 0;
	*max_tx = 0;
	if (bnge_check_channels(bd, rx, tx, false))
		return;

	do {
		grew = false;
		if (!bnge_check_channels(bd, rx + 1, tx, false)) {
			rx++;
			grew = true;
		}
		if (!bnge_check_channels(bd, rx, tx + 1, false)) {
			tx++;
			grew = true;
		}
	} while (grew);

	*max_rx = rx;
	*max_tx = tx;
}

/* Ring counts of a layout with @rx RX rings and @tx_per_tc TX rings per TC,
 * without committing them. XDP needs shared channels. Each of them takes a
 * second NQ for its XDP TX rings.
 */
void bnge_calc_ring_layout(struct bnge_dev *bd, u16 rx, u16 tx_per_tc,
			   bool shared, struct bnge_ring_layout *lay)
{
	u16 tcs = max_t(u8, bd->num_tc, 1);

	lay->rx_nr_rings = rx;
	lay->tx_nr_rings_per_tc = tx_per_tc;
	lay->tx_nr_rings_xdp = shared && rcu_access_pointer(bd->xdp_prog) ?
			       rx * BNGE_XDP_TX_PER_NAPI : 0;
	lay->tx_nr_rings = tx_per_tc * tcs + lay->tx_nr_rings_xdp;
	lay->nq_nr_rings = shared ? rx * (1 + !!lay->tx_nr_rings_xdp) :
				    rx + tx_per_tc;
	lay->shared = shared;
}

/* The counts of the layout in use. */
void bnge_get_ring_layout(struct bnge_dev *bd, struct bnge_ring_layout *lay)
{
	lay->rx_nr_rings = bd->rx_nr_rings;
	lay->tx_nr_rings_per_tc = bd->tx_nr_rings_per_tc;
	lay->tx_nr_rings_xdp = bd->tx_nr_rings_xdp;
	lay->tx_nr_rings = bd->tx_nr_rings;
	lay->nq_nr_rings = bd->nq_nr_rings;
	lay->shared = !!(bd->flags & BNGE_EN_SHARED_CHNL);
}

/* Check that the RSS tables can follow a change to @rx RX rings. Their size
 * changes in blocks of BNGE_RSS_TABLE_ENTRIES entries. A table that the user
 * set, the default one or that of an RSS context, is not changed behind the
 * user's back: the user resets it first. Nothing is changed here, so a
 * refused request leaves the device as it was.
 */
int bnge_check_rss_resize(struct bnge_dev *bd, u16 rx)
{
	u32 new_size = bnge_cal_nr_rss_ctxs(rx) * BNGE_RSS_TABLE_ENTRIES;
	u32 old_size = bnge_get_rxfh_indir_size(bd);
	struct ethtool_rxfh_context *ctx;
	unsigned long context;
	bool user_ctx = false;

	if (!bd->netdev || old_size == new_size)
		return 0;

	if (netif_is_rxfh_configured(bd->netdev)) {
		netdev_warn(bd->netdev,
			    "RSS table size change required, RSS table entries must be default to proceed\n");
		return -EINVAL;
	}

	mutex_lock(&bd->netdev->ethtool->rss_lock);
	xa_for_each(&bd->netdev->ethtool->rss_ctx, context, ctx) {
		if (ctx->indir_user_size) {
			user_ctx = true;
			break;
		}
	}
	mutex_unlock(&bd->netdev->ethtool->rss_lock);

	if (user_ctx) {
		netdev_warn(bd->netdev,
			    "RSS table size change required, entries of RSS context %lu must be default to proceed\n",
			    context);
		return -EINVAL;
	}

	return 0;
}

/* Commit a checked channel layout with the datapath down. For ethtool
 * changes, the core first checks that existing RSS tables fit the new RX
 * count, including default tables of additional contexts. Rebuild the
 * default tables after committing the layout. User tables keep their
 * size as enforced by bnge_check_rss_resize().
 */
void bnge_set_channel_count(struct bnge_dev *bd, u16 rx, u16 tx_per_tc,
			    bool shared)
{
	u32 old_size = bnge_get_rxfh_indir_size(bd);
	bool rx_changed = rx != bd->rx_nr_rings;
	struct bnge_ring_layout lay;
	u32 new_size;

	if (shared)
		bd->flags |= BNGE_EN_SHARED_CHNL;
	else
		bd->flags &= ~BNGE_EN_SHARED_CHNL;

	bnge_calc_ring_layout(bd, rx, tx_per_tc, shared, &lay);
	bd->rx_nr_rings = lay.rx_nr_rings;
	bd->tx_nr_rings_per_tc = lay.tx_nr_rings_per_tc;
	bd->tx_nr_rings_xdp = lay.tx_nr_rings_xdp;
	bd->tx_nr_rings = lay.tx_nr_rings;
	bd->nq_nr_rings = lay.nq_nr_rings;
	new_size = bnge_get_rxfh_indir_size(bd);

	if (rx_changed || old_size != new_size) {
		if (!bd->netdev || !netif_is_rxfh_configured(bd->netdev))
			bnge_set_dflt_rss_indir_tbl(bd, NULL);
		bnge_refill_dflt_rss_ctxs(bd);
	}
}

/* Fewest usable vectors (K) that let L2 load, plus RoCE when it is enabled.
 * With fewer than that RoCE cannot load, and with none the probe fails.
 */
static u16 bnge_min_vectors(struct bnge_dev *bd, bool with_roce)
{
	u16 min = bd->flags & BNGE_EN_SHARED_CHNL ? 1 : 2;

	return with_roce ? min + BNGE_MIN_ROCE_MSIX : min;
}

int bnge_alloc_irqs(struct bnge_dev *bd)
{
	u16 min = bnge_min_vectors(bd, bnge_is_roce_en(bd));
	u16 num_entries;
	int i, vectors;

	/* Vectors are allocated once and kept until bnge_free_irqs(). */
	if (bd->irq_tbl)
		return 0;
	vectors = pci_alloc_irq_vectors(bd->pdev, min, bd->l2_res_pool.nq,
					PCI_IRQ_MSIX);
	if ((vectors == -ENOSPC || vectors == -ERANGE) &&
	    bnge_is_roce_en(bd)) {
		/* Too few vectors for L2 plus RoCE. L2 needs fewer, so retry
		 * without RoCE rather than failing the probe. Any other error
		 * is returned to the caller.
		 */
		dev_warn(bd->dev, "Not enough MSI-X vectors for RoCE\n");
		bd->flags &= ~BNGE_EN_ROCE;
		min = bnge_min_vectors(bd, false);
		vectors = pci_alloc_irq_vectors(bd->pdev, min,
						bd->l2_res_pool.nq,
						PCI_IRQ_MSIX);
	}
	if (vectors < 0)
		return vectors;

	num_entries = vectors;
	if (pci_msix_can_alloc_dyn(bd->pdev))
		num_entries = bd->l2_res_pool.nq;
	bd->irq_tbl = kvzalloc_objs(*bd->irq_tbl, num_entries);
	if (!bd->irq_tbl) {
		pci_free_irq_vectors(bd->pdev);
		return -ENOMEM;
	}
	for (i = 0; i < vectors; i++)
		bd->irq_tbl[i].vector = pci_irq_vector(bd->pdev, i);
	bd->irqs_acquired = vectors;

	return 0;
}

/* Name shown in /proc/interrupts for NQ @nq_id: bnge_<pci>_nq<nq_id>. It only
 * depends on the PCI function and the NQ number, so NQ0, requested at probe
 * before the netdev has a name, and the data NQs, requested at open, are named
 * alike, and the name stays when the interface is renamed.
 */
void bnge_irq_set_nq_name(struct bnge_dev *bd, struct bnge_irq *irq, int nq_id)
{
	snprintf(irq->name, sizeof(irq->name), "bnge_%s_nq%d",
		 pci_name(bd->pdev), nq_id);
}

void bnge_free_irqs(struct bnge_dev *bd)
{
	pci_free_irq_vectors(bd->pdev);
	kvfree(bd->irq_tbl);
	bd->irq_tbl = NULL;
	bd->irqs_acquired = 0;
}

static int bnge_net_init_dflt_rings(struct bnge_dev *bd)
{
	bool shared = bd->flags & BNGE_EN_SHARED_CHNL;
	u16 channels;

	/* The default layout is picked before the ring parameters are known, so
	 * assume the aggregation rings are needed.
	 */
	channels = min_t(u16, netif_get_num_default_rss_queues(),
			 bnge_pool_channels(bd, shared, true));
	if (!channels)
		return -ENOMEM;
	bnge_set_channel_count(bd, channels, channels, shared);

	return 0;
}

static int bnge_alloc_rss_indir_tbl(struct bnge_dev *bd)
{
	u16 entries;

	entries = BNGE_MAX_RSS_TABLE_ENTRIES;

	bd->rss_indir_tbl_entries = entries;
	bd->rss_indir_tbl =
		kmalloc_objs(*bd->rss_indir_tbl, entries);
	if (!bd->rss_indir_tbl)
		return -ENOMEM;

	return 0;
}

/* Check that the pool can hold one more RSS context. Every VNIC needs a full
 * set of RSS contexts for the ring groups. The pool was reserved at probe, so
 * nothing is reserved from the firmware here.
 */
bool bnge_rss_ctx_capable(struct bnge_dev *bd)
{
	const struct bnge_hw_rings *pool = &bd->l2_res_pool;
	u16 vnics = bnge_total_vnics(bd) + 1;

	if (vnics > pool->vnic ||
	    bnge_cal_nr_rss_ctxs(bd->rx_nr_rings) * vnics > pool->rss_ctx) {
		if (bd->rx_nr_rings > 1)
			dev_warn(bd->dev,
				 "Not enough resources to support RSS context\n");
		return false;
	}

	return true;
}

int bnge_net_init_dflt_config(struct bnge_dev *bd)
{
	int rc;

	rc = bnge_alloc_rss_indir_tbl(bd);
	if (rc)
		return rc;

	rc = bnge_net_init_dflt_rings(bd);
	if (rc)
		goto err_free_tbl;

	bd->max_fltr = BNGE_MAX_NTUPLE_FLTRS;

	return 0;

err_free_tbl:
	kfree(bd->rss_indir_tbl);
	bd->rss_indir_tbl = NULL;
	return rc;
}

void bnge_net_uninit_dflt_config(struct bnge_dev *bd)
{
	kfree(bd->rss_indir_tbl);
	bd->rss_indir_tbl = NULL;
}

void bnge_aux_init_dflt_config(struct bnge_dev *bd)
{
	bd->aux_num_stat_ctxs = bnge_get_dflt_aux_stat_ctxs(bd);
}
