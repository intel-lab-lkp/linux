/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (c) 2025 Broadcom */

#ifndef _BNGE_RESC_H_
#define _BNGE_RESC_H_

#include <linux/interrupt.h>
#include "bnge_netdev.h"
#include "bnge_rmem.h"

struct bnge_hw_resc {
	u16	min_rsscos_ctxs;
	u16	max_rsscos_ctxs;
	u16	resv_rsscos_ctxs;
	u16	min_cp_rings;
	u16	max_cp_rings;
	u16	resv_cp_rings;
	u16	min_tx_rings;
	u16	max_tx_rings;
	u16	resv_tx_rings;
	u16	max_tx_sch_inputs;
	u16	min_rx_rings;
	u16	max_rx_rings;
	u16	resv_rx_rings;
	u16	min_hw_ring_grps;
	u16	min_l2_ctxs;
	u16	max_l2_ctxs;
	u16	min_vnics;
	u16	max_vnics;
	u16	resv_vnics;
	u16	min_stat_ctxs;
	u16	max_stat_ctxs;
	u16	resv_stat_ctxs;
	u16	max_nqs;
	u16	max_irqs;
	u16	resv_irqs;
	u32	max_encap_records;
	u32	max_decap_records;
	u32	max_tx_em_flows;
	u32	max_tx_wm_flows;
};

struct bnge_hw_rings {
	u16 tx;
	u16 rx;
	u16 nq;
	u16 cmpl;
	u16 stat;
	u16 vnic;
	u16 rss_ctx;
};

/* "bnge_<pci>_nq<n>", for example "bnge_0000:81:00.1_nq63". The longest name
 * is "bnge_", 16 characters of pci_name(), "_nq", 5 digits and the
 * terminating NUL: 30 bytes.
 */
#define BNGE_IRQ_NAME_LEN	32
struct bnge_irq {
	unsigned int	vector;
	u8		have_cpumask:1;
	char		name[BNGE_IRQ_NAME_LEN];
	cpumask_var_t	cpu_mask;
	/* aRFS IRQ affinity notifier state. @cpu_mask above only holds the
	 * affinity hint of the IRQ. @bn and @ring_nr are used by the notifier:
	 * @ring_nr is the RX ring (and rmap) index this vector serves.
	 */
	struct bnge_net	*bn;
	int		ring_nr;
	struct irq_affinity_notify affinity_notify;
};

int bnge_alloc_irqs(struct bnge_dev *bd);
void bnge_free_irqs(struct bnge_dev *bd);
int bnge_net_init_dflt_config(struct bnge_dev *bd);
void bnge_net_uninit_dflt_config(struct bnge_dev *bd);
void bnge_aux_init_dflt_config(struct bnge_dev *bd);
u32 bnge_get_rxfh_indir_size(struct bnge_dev *bd);
int bnge_cal_nr_rss_ctxs(u16 rx_rings);
bool bnge_aux_has_enough_resources(struct bnge_dev *bd);
bool bnge_rss_ctx_capable(struct bnge_dev *bd);

int bnge_reserve_nq(struct bnge_dev *bd);
int bnge_reserve_resources(struct bnge_dev *bd);
void bnge_disable_roce(struct bnge_dev *bd);
u16 bnge_max_nqs(struct bnge_dev *bd);
u16 bnge_max_channels(struct bnge_dev *bd, bool shared);
int bnge_check_channels(struct bnge_dev *bd, u16 rx, u16 tx_per_tc,
			bool shared);
void bnge_max_separate_channels(struct bnge_dev *bd, u16 *max_rx,
				u16 *max_tx);
void bnge_calc_ring_layout(struct bnge_dev *bd, u16 rx, u16 tx_per_tc,
			   bool shared, struct bnge_ring_layout *lay);
void bnge_get_ring_layout(struct bnge_dev *bd, struct bnge_ring_layout *lay);
int bnge_check_rss_resize(struct bnge_dev *bd, u16 rx);
void bnge_set_channel_count(struct bnge_dev *bd, u16 rx, u16 tx_per_tc,
			    bool shared);
void bnge_irq_set_nq_name(struct bnge_dev *bd, struct bnge_irq *irq, int nq_id);
int bnge_aux_alloc_msix(struct bnge_dev *bd);

static inline u32
bnge_adjust_pow_two(u32 total_ent, u16 ent_per_blk)
{
	u32 blks = total_ent / ent_per_blk;

	if (!blks)
		return 1;

	return roundup_pow_of_two(blks + 1);
}

#define BNGE_MIN_ROCE_STAT_CTXS		1

/* The pool always holds the AGG ring, so every RX ring counts twice. */
#define BNGE_POOL_RX_PER_CHAN		2
/* TX rings, each with its own CQ, that a channel gets while XDP is attached. */
#define BNGE_XDP_TX_PER_NAPI		2

/* What L2 needs from the grant to run at all: one channel (an RX ring with
 * its AGG ring, and a CQ each for RX and TX), one statistics context, two
 * VNICs and the RSS contexts that each of them needs for one channel. XDP is
 * not needed to run: its rings are reserved when the grant has them, but they
 * are not part of this minimum.
 */
#define BNGE_MIN_L2_NQS		1
#define BNGE_MIN_L2_TX_RINGS	1
#define BNGE_MIN_L2_CMPL_RINGS	2	/* RX, TX */
#define BNGE_MIN_L2_STAT_CTXS	1
#define BNGE_MIN_L2_VNICS	BNGE_BASE_VNICS

/* One TX ring and one CQ for the RoCE driver's mid-path channel (MPC). */
#define BNGE_ROCE_MPC_RINGS	1

#endif /* _BNGE_RESC_H_ */
