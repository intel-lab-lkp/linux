// SPDX-License-Identifier: GPL-2.0-only
/*
 * Broadcom BCMBCA SYSTEMPORT Ethernet driver (BCM47622)
 *
 * Copyright (C) 2026 Wadim Mueller <wafgo01@gmail.com>
 *
 * Only RX queue 0 and TX ring 0 are used, no Broadcom tag offload.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/if_vlan.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/of_net.h>
#include <linux/phylink.h>
#include <linux/platform_device.h>
#include <linux/rtnetlink.h>
#include <linux/u64_stats_sync.h>
#include <net/netdev_queues.h>

#include "unimac.h"

/* Top level control */
#define TOPCTRL_REV_CNTL		0x0000
#define  REV_MASK			0xffff
#define TOPCTRL_RX_FLUSH_CNTL		0x0004
#define TOPCTRL_TX_FLUSH_CNTL		0x0008
#define  TOPCTRL_FLUSH			BIT(0)
#define TOPCTRL_MISC_CNTL		0x000c
#define  MISC_CNTL_CLK_DIV		GENMASK(15, 8)
#define  MISC_CNTL_CLK_DIV_VENDOR	8
#define TOPCTRL_TIMER_TICK_CNTL		0x0018
#define  TIMER_TICK_VENDOR		0xfa
#define TOPCTRL_MISC_SWAP_CFG		0x0020
#define  SWAP_CFG_SPE_SWAP		GENMASK(13, 12)

/* RX checker */
#define RXCHK_CONTROL			0x0300
#define  RXCHK_EN			BIT(0)
#define  RXCHK_LLCSNAP_HDR_ERR_ACT	BIT(19)
#define  RXCHK_PPPOE_HDR_ERR_ACT	BIT(20)
#define  RXCHK_MLT_EN			BIT(27)
/* RSB32 content selection, vendor values, layout unknown */
#define RXCHK_RSB32BX_CFG1		0x0368
#define  RSB32BX_CFG1_VENDOR		0xf
#define RXCHK_RSB32BX_CFG2		0x036c
#define  RSB32BX_CFG2_VENDOR		0x3ffff

/* RX buffer */
#define RBUF_CONTROL			0x0400
#define  RBUF_RSB_MODE			GENMASK(1, 0)
#define  RBUF_RSB_MODE_RSB32		2
#define  RBUF_4B_ALGN			BIT(2)
#define  RBUF_BAD_PKT_DISCARD		BIT(4)

#define SYS_PORT_UMAC_OFFSET		0x0800

/* RX DMA */
#define RDMA_CONTROL			0x3080
#define  RDMA_EN			BIT(0)
#define  RDMA_RING_CFG			GENMASK(2, 1)
#define  RDMA_RING_CFG_DDR_DESC		FIELD_PREP(RDMA_RING_CFG, 1)
#define RDMA_STATUS			0x3084
#define  RDMA_DISABLED			BIT(0)
#define RDMA_LOCRAM_DESCRING_SIZE(q)	(0x30b0 + (q) * 4)
#define  LOCRAM_RING_EN			BIT(17)
#define  LOCRAM_RING_SIZE		GENMASK(15, 0)
#define  LOCRAM_RING_SIZE_VENDOR	128
#define RDMA_PINDEX(q)			(0x30f0 + (q) * 4)
#define RDMA_CINDEX(q)			(0x3110 + (q) * 4)
#define RDMA_BUFDONE_INTR_CFG(q)	(0x3130 + (q) * 4)
#define  RDMA_INTR_THRESH		GENMASK(7, 0)
#define  RDMA_INTR_TIMEOUT		GENMASK(31, 16)
#define RDMA_DDR_DESC_RING_START_LO(q)	(0x3170 + (q) * 8)
#define RDMA_DDR_DESC_RING_START_HI(q)	(0x3174 + (q) * 8)
#define RDMA_DDR_DESC_RING_SIZE(q)	(0x31b0 + (q) * 4)

/* TX DMA */
#define TDMA_DESC_RING_CONTROL(r)	(0x4200 + (r) * 4)
#define  TDMA_RING_EN			BIT(1)
#define TDMA_DESC_RING_MAX_THRESHOLD(r)	(0x4380 + (r) * 4)
#define TDMA_DESC_RING_INTR_CONTROL(r)	(0x4400 + (r) * 4)
#define  RING_INTR_THRESH		GENMASK(10, 0)
#define  RING_INTR_TIMEOUT		GENMASK(31, 16)
#define TDMA_DESC_RING_PROD_CONS(r)	(0x4480 + (r) * 4)
#define TDMA_DESC_RING_MAPPING(r)	(0x4500 + (r) * 4)
#define  TDMA_MAPPING_IGNORE_STATUS	BIT(6)
#define TDMA_DDR_DESC_RING_START_LO(r)	(0x4600 + (r) * 8)
#define TDMA_DDR_DESC_RING_START_HI(r)	(0x4604 + (r) * 8)
#define TDMA_DDR_DESC_RING_SIZE(r)	(0x4700 + (r) * 4)
/* DDR ring prefetch control, vendor value, layout unknown */
#define TDMA_DDR_DESC_RING_CTRL(r)	(0x4780 + (r) * 4)
#define  DDR_DESC_RING_CTRL_VENDOR	0x808
#define TDMA_DDR_DESC_RING_PUSH_TIMER(r) (0x4800 + (r) * 4)
#define  DDR_DESC_RING_PUSH_TIMER_VENDOR 0x10
#define TDMA_CONTROL			0x4884
#define  TDMA_EN			BIT(0)
#define  TDMA_SW_BRCM_TAG		BIT(16)
#define  TDMA_RING_CFG			BIT(19)
#define  TDMA_CSB_WR_EN			BIT(28)
#define  TDMA_TPD_16B_EN		BIT(29)
#define TDMA_STATUS			0x4888
#define  TDMA_DISABLED			BIT(0)
#define TDMA_TIER1_ARB_CTRL(n)		(0x4890 + (n) * 4)
#define TDMA_TIER1_ARB_QUEUE_EN(n)	(0x48b0 + (n) * 4)
#define TDMA_CSB_INTR_CFG		0x48e8
#define TDMA_CSB_ADDR_LO		0x48ec
#define TDMA_CSB_ADDR_HI		0x48f0

/* INTRL2[0]: RX, INTRL2[1]: TX completion */
#define INTRL2(n)			(0x8200 + (n) * 0x20)
#define  INTRL2_CPU_STATUS		0x00
#define  INTRL2_CPU_CLEAR		0x08
#define  INTRL2_CPU_MASK_STATUS		0x0c
#define  INTRL2_CPU_MASK_SET		0x10
#define  INTRL2_CPU_MASK_CLEAR		0x14
#define INTC(n)				(0x8300 + (n) * 0x20)
#define  INTC_MAPPING_1			0x00
#define  INTC_MAPPING_0			0x04
#define  INTC_CSB_EN			0x0c
#define  INTC_CSB_EN_ALL		GENMASK(7, 0)
#define  INTC_SEL_RDMA_BUF_DONE		1
#define  INTC_SEL_CSB_DONE		2
#define INTRL2_NUM			5

/* TX descriptor, word 1 */
#define TX_DESC_LEN			GENMASK(31, 18)
#define TX_DESC_EOP			BIT(17)
#define TX_DESC_SOP			BIT(16)
#define TX_DESC_APP_CRC			BIT(11)

/*
 * RX status block in front of each frame. Word 0 is a copy of the RX
 * descriptor status, same layout as TX descriptor word 1.
 */
#define RSB_LEN				32
/* RBUF_4B_ALGN: 2 bytes after the RSB, IP header 4 byte aligned */
#define RX_PAD				2
#define RSB_STATUS_LEN			GENMASK(31, 18)	/* RSB + frame, no FCS */
#define RSB_STATUS_EOP			BIT(17)
#define RSB_STATUS_SOP			BIT(16)
#define RSB_STATUS_OVFLOW		BIT(13)
#define RSB_STATUS_ERR			BIT(12)

#define RX_RING_ORDER			9
#define RX_RING_SIZE			BIT(RX_RING_ORDER)
#define TX_RING_ORDER			9
#define TX_RING_SIZE			BIT(TX_RING_ORDER)
#define RX_BUF_SIZE			2048
#define RX_BUF_ALLOC			(NET_SKB_PAD + RX_BUF_SIZE + \
					 SKB_DATA_ALIGN(sizeof(struct skb_shared_info)))
/* RSB, pad and frame must fit into one RX buffer */
#define SYSPORT_MAX_MTU			(RX_BUF_SIZE - RSB_LEN - RX_PAD - ETH_HLEN - \
					 VLAN_HLEN - ETH_FCS_LEN)
#define CSB_SIZE			128
#define NAPI_WEIGHT			64

/* interrupt coalescing, vendor defaults */
#define RX_COAL_FRAMES			32
#define RX_COAL_TIMEOUT			0xa0
#define TX_COAL_FRAMES			128
#define TX_COAL_TIMEOUT			0x33a
#define TX_RING_MAX_THRESHOLD		32

struct sysport_rx_desc {
	__le32 addr;
	__le32 status;
};

struct sysport_tx_desc {
	__le32 addr;
	__le32 len_status;
	__le32 tag;
	__le32 vid;
};

struct sysport_rx_slot {
	void *buf;
	dma_addr_t dma;
};

struct sysport_tx_slot {
	struct sk_buff *skb;
	dma_addr_t dma;
	unsigned int len;
};

struct bcmbca_sysport {
	struct net_device *ndev;
	struct device *dev;
	void __iomem *base;
	int irq_rx;
	int irq_tx;
	char irq_rx_name[IFNAMSIZ + 3];
	char irq_tx_name[IFNAMSIZ + 3];

	struct sysport_rx_desc *rx_ring;
	struct sysport_tx_desc *tx_ring;
	__le16 *csb;
	dma_addr_t rx_ring_dma;
	dma_addr_t tx_ring_dma;
	dma_addr_t csb_dma;

	/* protects UMAC_CMD read-modify-write */
	spinlock_t cmd_lock;

	struct phylink *phylink;
	struct phylink_config phylink_config;

	/* RX NAPI */
	struct napi_struct rx_napi ____cacheline_aligned_in_smp;
	u16 rx_cons;
	u16 rx_missed;
	struct u64_stats_sync rx_stats_sync;
	u64_stats_t rx_packets;
	u64_stats_t rx_bytes;
	u64_stats_t rx_errors;
	u64_stats_t rx_dropped;
	u64_stats_t rx_missed_errors;
	u64_stats_t rx_length_errors;
	struct sysport_rx_slot rx_slots[RX_RING_SIZE];

	/* xmit */
	u16 tx_prod ____cacheline_aligned_in_smp;
	struct u64_stats_sync tx_drop_stats_sync;
	u64_stats_t tx_dropped;

	/* TX NAPI */
	struct napi_struct tx_napi ____cacheline_aligned_in_smp;
	u16 tx_cons;
	struct u64_stats_sync tx_stats_sync;
	u64_stats_t tx_packets;
	u64_stats_t tx_bytes;
	struct sysport_tx_slot tx_slots[TX_RING_SIZE];
};

static u32 sysport_readl(struct bcmbca_sysport *priv, u32 off)
{
	return readl_relaxed(priv->base + off);
}

static void sysport_writel(struct bcmbca_sysport *priv, u32 val, u32 off)
{
	writel_relaxed(val, priv->base + off);
}

static void sysport_rmw(struct bcmbca_sysport *priv, u32 off, u32 clr, u32 set)
{
	sysport_writel(priv, (sysport_readl(priv, off) & ~clr) | set, off);
}

static u32 umac_readl(struct bcmbca_sysport *priv, u32 off)
{
	return sysport_readl(priv, SYS_PORT_UMAC_OFFSET + off);
}

static void umac_writel(struct bcmbca_sysport *priv, u32 val, u32 off)
{
	sysport_writel(priv, val, SYS_PORT_UMAC_OFFSET + off);
}

static void intrl2_mask(struct bcmbca_sysport *priv, int n)
{
	sysport_writel(priv, BIT(0), INTRL2(n) + INTRL2_CPU_MASK_SET);
}

static void intrl2_unmask(struct bcmbca_sysport *priv, int n)
{
	sysport_writel(priv, BIT(0), INTRL2(n) + INTRL2_CPU_MASK_CLEAR);
}

static void intrl2_ack(struct bcmbca_sysport *priv, int n)
{
	sysport_writel(priv, BIT(0), INTRL2(n) + INTRL2_CPU_CLEAR);
}

/* ack and make sure it reached HW before we look for new work */
static void intrl2_ack_sync(struct bcmbca_sysport *priv, int n)
{
	intrl2_ack(priv, n);
	readl(priv->base + INTRL2(n) + INTRL2_CPU_STATUS);
}

static bool intrl2_pending(struct bcmbca_sysport *priv, int n)
{
	u32 stat = sysport_readl(priv, INTRL2(n) + INTRL2_CPU_STATUS);

	return stat & ~sysport_readl(priv, INTRL2(n) + INTRL2_CPU_MASK_STATUS) &
	       BIT(0);
}

static void intrl2_disable_all(struct bcmbca_sysport *priv)
{
	int n;

	for (n = 0; n < INTRL2_NUM; n++) {
		sysport_writel(priv, ~0U, INTRL2(n) + INTRL2_CPU_MASK_SET);
		sysport_writel(priv, ~0U, INTRL2(n) + INTRL2_CPU_CLEAR);
	}
}

static void *sysport_rx_alloc(struct bcmbca_sysport *priv, dma_addr_t *dma,
			      bool in_napi)
{
	void *buf;

	buf = in_napi ? napi_alloc_frag(RX_BUF_ALLOC) :
			netdev_alloc_frag(RX_BUF_ALLOC);
	if (!buf)
		return NULL;

	*dma = dma_map_single(priv->dev, buf + NET_SKB_PAD, RX_BUF_SIZE,
			      DMA_FROM_DEVICE);
	if (dma_mapping_error(priv->dev, *dma)) {
		skb_free_frag(buf);
		return NULL;
	}

	return buf;
}

static void sysport_rx_post(struct bcmbca_sysport *priv, unsigned int idx,
			    void *buf, dma_addr_t dma)
{
	priv->rx_slots[idx].buf = buf;
	priv->rx_slots[idx].dma = dma;
	priv->rx_ring[idx].addr = cpu_to_le32(lower_32_bits(dma));
	priv->rx_ring[idx].status = 0;
}

static int sysport_rx_poll(struct napi_struct *napi, int budget)
{
	struct bcmbca_sysport *priv = container_of(napi, struct bcmbca_sysport, rx_napi);
	unsigned int errors = 0, len_errors = 0, dropped = 0;
	struct net_device *ndev = priv->ndev;
	unsigned int done = 0, pkts = 0;
	u64 bytes = 0;
	u32 val;
	u16 pindex, missed;

	/* non-relaxed read, orders the RX buffer reads after it */
	val = readl(priv->base + RDMA_PINDEX(0));
	pindex = lower_16_bits(val);
	missed = upper_16_bits(val);

	while (done < budget && priv->rx_cons != pindex) {
		unsigned int idx = priv->rx_cons & (RX_RING_SIZE - 1);
		struct sysport_rx_slot *slot = &priv->rx_slots[idx];
		void *buf = slot->buf, *new_buf;
		struct sk_buff *skb;
		dma_addr_t new_dma;
		unsigned int len;
		u32 status;

		new_buf = sysport_rx_alloc(priv, &new_dma, true);
		if (!new_buf) {
			/* keep old buffer in the ring */
			dropped++;
			dma_sync_single_for_device(priv->dev, slot->dma,
						   RX_BUF_SIZE, DMA_FROM_DEVICE);
			sysport_rx_post(priv, idx, buf, slot->dma);
			goto next;
		}
		dma_unmap_single(priv->dev, slot->dma, RX_BUF_SIZE, DMA_FROM_DEVICE);
		sysport_rx_post(priv, idx, new_buf, new_dma);

		status = get_unaligned_le32(buf + NET_SKB_PAD);
		len = FIELD_GET(RSB_STATUS_LEN, status);

		/*
		 * A frame larger than the buffer is split, drop all parts.
		 * A frame longer than UMAC_MAX_FRAME_LEN is truncated to it
		 * and delivered with a good status; without the FCS a valid
		 * frame is always shorter than that.
		 */
		if ((status & (RSB_STATUS_SOP | RSB_STATUS_EOP)) !=
		    (RSB_STATUS_SOP | RSB_STATUS_EOP) ||
		    len < RSB_LEN + RX_PAD + ETH_ZLEN ||
		    len > RSB_LEN + RX_PAD + READ_ONCE(ndev->mtu) + ETH_HLEN +
			  VLAN_HLEN) {
			errors++;
			len_errors++;
			skb_free_frag(buf);
			goto next;
		}
		if (status & (RSB_STATUS_ERR | RSB_STATUS_OVFLOW)) {
			errors++;
			skb_free_frag(buf);
			goto next;
		}
		len -= RSB_LEN + RX_PAD;	/* no FCS */

		skb = napi_build_skb(buf, RX_BUF_ALLOC);
		if (!skb) {
			dropped++;
			skb_free_frag(buf);
			goto next;
		}
		skb_reserve(skb, NET_SKB_PAD + RSB_LEN + RX_PAD);
		skb_put(skb, len);
		skb->protocol = eth_type_trans(skb, ndev);

		pkts++;
		bytes += len;
		napi_gro_receive(napi, skb);
next:
		priv->rx_cons++;
		done++;
	}

	writel(priv->rx_cons, priv->base + RDMA_CINDEX(0));

	u64_stats_update_begin(&priv->rx_stats_sync);
	u64_stats_add(&priv->rx_packets, pkts);
	u64_stats_add(&priv->rx_bytes, bytes);
	u64_stats_add(&priv->rx_errors, errors);
	u64_stats_add(&priv->rx_length_errors, len_errors);
	u64_stats_add(&priv->rx_dropped, dropped);
	u64_stats_add(&priv->rx_missed_errors, (u16)(missed - priv->rx_missed));
	u64_stats_update_end(&priv->rx_stats_sync);
	priv->rx_missed = missed;

	if (done < budget) {
		/* ack first, a frame after the check raises the IRQ again */
		intrl2_ack_sync(priv, 0);
		if (lower_16_bits(sysport_readl(priv, RDMA_PINDEX(0))) !=
		    priv->rx_cons)
			return budget;
		if (napi_complete_done(napi, done))
			intrl2_unmask(priv, 0);
	}

	return done;
}

static irqreturn_t sysport_rx_isr(int irq, void *data)
{
	struct bcmbca_sysport *priv = data;

	if (!intrl2_pending(priv, 0))
		return IRQ_NONE;

	intrl2_mask(priv, 0);
	intrl2_ack(priv, 0);
	napi_schedule(&priv->rx_napi);
	return IRQ_HANDLED;
}

static u16 sysport_tx_avail(struct bcmbca_sysport *priv)
{
	/* pairs with smp_store_release() in sysport_tx_poll() */
	u16 cons = smp_load_acquire(&priv->tx_cons);

	return TX_RING_SIZE - 1 - (u16)(READ_ONCE(priv->tx_prod) - cons);
}

static int sysport_tx_poll(struct napi_struct *napi, int budget)
{
	struct bcmbca_sysport *priv = container_of(napi, struct bcmbca_sysport, tx_napi);
	struct net_device *ndev = priv->ndev;
	unsigned int pkts = 0, bytes = 0;
	u16 hw_cons, cons = priv->tx_cons;

	hw_cons = le16_to_cpu(READ_ONCE(priv->csb[0]));
	dma_rmb();

	while (cons != hw_cons) {
		struct sysport_tx_slot *slot;

		slot = &priv->tx_slots[cons & (TX_RING_SIZE - 1)];
		dma_unmap_single(priv->dev, slot->dma, slot->len, DMA_TO_DEVICE);
		bytes += slot->len;
		pkts++;
		napi_consume_skb(slot->skb, budget);
		slot->skb = NULL;
		cons++;
	}
	/* slots are free only after this, pairs with sysport_tx_avail() */
	smp_store_release(&priv->tx_cons, cons);

	u64_stats_update_begin(&priv->tx_stats_sync);
	u64_stats_add(&priv->tx_packets, pkts);
	u64_stats_add(&priv->tx_bytes, bytes);
	u64_stats_update_end(&priv->tx_stats_sync);

	netif_txq_completed_wake(netdev_get_tx_queue(ndev, 0), pkts, bytes,
				 sysport_tx_avail(priv), TX_RING_SIZE / 2);

	/* netpoll calls with budget 0 and must not complete NAPI */
	if (!budget)
		return 0;

	/* ack first, a completion after the check raises the IRQ again */
	intrl2_ack_sync(priv, 1);
	if (le16_to_cpu(READ_ONCE(priv->csb[0])) != cons)
		return budget;
	if (napi_complete_done(napi, 0))
		intrl2_unmask(priv, 1);

	return 0;
}

static irqreturn_t sysport_tx_isr(int irq, void *data)
{
	struct bcmbca_sysport *priv = data;

	if (!intrl2_pending(priv, 1))
		return IRQ_NONE;

	intrl2_mask(priv, 1);
	intrl2_ack(priv, 1);
	napi_schedule(&priv->tx_napi);
	return IRQ_HANDLED;
}

static netdev_tx_t sysport_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct bcmbca_sysport *priv = netdev_priv(ndev);
	struct netdev_queue *txq = netdev_get_tx_queue(ndev, 0);
	struct sysport_tx_desc *desc;
	struct sysport_tx_slot *slot;
	unsigned int idx;
	dma_addr_t dma;
	u16 prod;

	/* the queue can be woken while the ring is still full */
	if (unlikely(!sysport_tx_avail(priv)) &&
	    !netif_txq_try_stop(txq, sysport_tx_avail(priv), 1))
		return NETDEV_TX_BUSY;

	if (unlikely(skb->len > FIELD_MAX(TX_DESC_LEN))) {
		u64_stats_update_begin(&priv->tx_drop_stats_sync);
		u64_stats_inc(&priv->tx_dropped);
		u64_stats_update_end(&priv->tx_drop_stats_sync);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	if (skb_put_padto(skb, ETH_ZLEN)) {
		u64_stats_update_begin(&priv->tx_drop_stats_sync);
		u64_stats_inc(&priv->tx_dropped);
		u64_stats_update_end(&priv->tx_drop_stats_sync);
		return NETDEV_TX_OK;
	}

	dma = dma_map_single(priv->dev, skb->data, skb->len, DMA_TO_DEVICE);
	if (dma_mapping_error(priv->dev, dma)) {
		u64_stats_update_begin(&priv->tx_drop_stats_sync);
		u64_stats_inc(&priv->tx_dropped);
		u64_stats_update_end(&priv->tx_drop_stats_sync);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	prod = priv->tx_prod;
	idx = prod & (TX_RING_SIZE - 1);
	slot = &priv->tx_slots[idx];
	slot->skb = skb;
	slot->dma = dma;
	slot->len = skb->len;

	desc = &priv->tx_ring[idx];
	desc->addr = cpu_to_le32(lower_32_bits(dma));
	desc->len_status = cpu_to_le32(FIELD_PREP(TX_DESC_LEN, skb->len) |
				       TX_DESC_SOP | TX_DESC_EOP |
				       TX_DESC_APP_CRC |
				       (upper_32_bits(dma) & 0xff));
	desc->tag = 0;
	desc->vid = 0;

	netdev_sent_queue(ndev, skb->len);
	WRITE_ONCE(priv->tx_prod, ++prod);

	dma_wmb();	/* descriptor before the doorbell */
	writel(prod, priv->base + TDMA_DESC_RING_PROD_CONS(0));

	netif_txq_maybe_stop(txq, sysport_tx_avail(priv), 1, TX_RING_SIZE / 2);

	return NETDEV_TX_OK;
}

static int sysport_dma_stop(struct bcmbca_sysport *priv)
{
	u32 val;
	int ret;

	sysport_rmw(priv, RDMA_CONTROL, RDMA_EN, 0);
	sysport_rmw(priv, TDMA_CONTROL, TDMA_EN, 0);

	ret = readl_poll_timeout(priv->base + RDMA_STATUS, val,
				 val & RDMA_DISABLED, 10, 10000);
	if (ret) {
		dev_err(priv->dev, "RDMA did not stop: %08x\n", val);
		return ret;
	}

	ret = readl_poll_timeout(priv->base + TDMA_STATUS, val,
				 val & TDMA_DISABLED, 10, 10000);
	if (ret)
		dev_err(priv->dev, "TDMA did not stop: %08x\n", val);

	return ret;
}

static void sysport_free_rings(struct bcmbca_sysport *priv)
{
	unsigned int i;

	for (i = 0; i < RX_RING_SIZE; i++) {
		struct sysport_rx_slot *slot = &priv->rx_slots[i];

		if (!slot->buf)
			continue;
		dma_unmap_single(priv->dev, slot->dma, RX_BUF_SIZE, DMA_FROM_DEVICE);
		skb_free_frag(slot->buf);
		slot->buf = NULL;
	}

	for (i = 0; i < TX_RING_SIZE; i++) {
		struct sysport_tx_slot *slot = &priv->tx_slots[i];

		if (!slot->skb)
			continue;
		dma_unmap_single(priv->dev, slot->dma, slot->len, DMA_TO_DEVICE);
		dev_kfree_skb_any(slot->skb);
		slot->skb = NULL;
	}
	netdev_reset_queue(priv->ndev);

	if (priv->rx_ring)
		dma_free_coherent(priv->dev, RX_RING_SIZE * sizeof(*priv->rx_ring),
				  priv->rx_ring, priv->rx_ring_dma);
	if (priv->tx_ring)
		dma_free_coherent(priv->dev, TX_RING_SIZE * sizeof(*priv->tx_ring),
				  priv->tx_ring, priv->tx_ring_dma);
	if (priv->csb)
		dma_free_coherent(priv->dev, CSB_SIZE, priv->csb, priv->csb_dma);
	priv->rx_ring = NULL;
	priv->tx_ring = NULL;
	priv->csb = NULL;
}

/* DMA did not stop and can still write to the rings, leak them */
static void sysport_leak_rings(struct bcmbca_sysport *priv)
{
	unsigned int i;

	/* keep the data, but do not pin the sockets */
	for (i = 0; i < TX_RING_SIZE; i++)
		if (priv->tx_slots[i].skb)
			skb_orphan(priv->tx_slots[i].skb);
	memset(priv->rx_slots, 0, sizeof(priv->rx_slots));
	memset(priv->tx_slots, 0, sizeof(priv->tx_slots));
	netdev_reset_queue(priv->ndev);
	priv->rx_ring = NULL;
	priv->tx_ring = NULL;
	priv->csb = NULL;
}

static int sysport_alloc_rings(struct bcmbca_sysport *priv)
{
	unsigned int i;

	priv->rx_ring = dma_alloc_coherent(priv->dev,
					   RX_RING_SIZE * sizeof(*priv->rx_ring),
					   &priv->rx_ring_dma, GFP_KERNEL);
	priv->tx_ring = dma_alloc_coherent(priv->dev,
					   TX_RING_SIZE * sizeof(*priv->tx_ring),
					   &priv->tx_ring_dma, GFP_KERNEL);
	priv->csb = dma_alloc_coherent(priv->dev, CSB_SIZE, &priv->csb_dma,
				       GFP_KERNEL);
	if (!priv->rx_ring || !priv->tx_ring || !priv->csb)
		goto err;

	for (i = 0; i < RX_RING_SIZE; i++) {
		dma_addr_t dma;
		void *buf;

		buf = sysport_rx_alloc(priv, &dma, false);
		if (!buf)
			goto err;
		sysport_rx_post(priv, i, buf, dma);
	}

	return 0;

err:
	sysport_free_rings(priv);
	return -ENOMEM;
}

static void sysport_set_mac(struct bcmbca_sysport *priv, const u8 *addr)
{
	umac_writel(priv, get_unaligned_be32(addr), UMAC_MAC0);
	umac_writel(priv, get_unaligned_be16(addr + 4), UMAC_MAC1);
}

static void sysport_umac_reset(struct bcmbca_sysport *priv)
{
	u32 cmd;

	spin_lock_bh(&priv->cmd_lock);
	cmd = umac_readl(priv, UMAC_CMD) &
	      ~(CMD_TX_EN | CMD_RX_EN | CMD_SW_RESET);
	umac_writel(priv, cmd | CMD_SW_RESET, UMAC_CMD);
	readl(priv->base + SYS_PORT_UMAC_OFFSET + UMAC_CMD);	/* flush posted write */
	udelay(10);
	umac_writel(priv, cmd, UMAC_CMD);
	spin_unlock_bh(&priv->cmd_lock);
}

static void sysport_set_max_frame_len(struct bcmbca_sysport *priv,
				      unsigned int mtu)
{
	umac_writel(priv, mtu + ETH_HLEN + VLAN_HLEN + ETH_FCS_LEN,
		    UMAC_MAX_FRAME_LEN);
}

static int sysport_hw_init(struct bcmbca_sysport *priv)
{
	u32 val;
	int ret;

	intrl2_disable_all(priv);
	/* ring stays off until doorbell is reset, see below */
	sysport_writel(priv, 0, TDMA_DESC_RING_CONTROL(0));

	/* ring indexes survive a soft reset, only the flush clears them */
	sysport_writel(priv, TOPCTRL_FLUSH, TOPCTRL_RX_FLUSH_CNTL);
	sysport_writel(priv, TOPCTRL_FLUSH, TOPCTRL_TX_FLUSH_CNTL);
	readl(priv->base + TOPCTRL_TX_FLUSH_CNTL);	/* flush posted write */
	usleep_range(1000, 2000);
	sysport_writel(priv, 0, TOPCTRL_RX_FLUSH_CNTL);
	sysport_writel(priv, 0, TOPCTRL_TX_FLUSH_CNTL);

	/* RX/TX are enabled in mac_link_up */
	spin_lock_bh(&priv->cmd_lock);
	umac_writel(priv, 0, UMAC_CMD);
	spin_unlock_bh(&priv->cmd_lock);
	sysport_set_mac(priv, priv->ndev->dev_addr);
	sysport_set_max_frame_len(priv, priv->ndev->mtu);

	sysport_rmw(priv, TOPCTRL_MISC_SWAP_CFG, SWAP_CFG_SPE_SWAP, 0);
	sysport_writel(priv, TIMER_TICK_VENDOR, TOPCTRL_TIMER_TICK_CNTL);

	/* do not drop frames with errors in the LLC/SNAP or PPPoE header */
	sysport_rmw(priv, RXCHK_CONTROL,
		    RXCHK_LLCSNAP_HDR_ERR_ACT | RXCHK_PPPOE_HDR_ERR_ACT,
		    RXCHK_EN);
	sysport_rmw(priv, RXCHK_RSB32BX_CFG1, 0, RSB32BX_CFG1_VENDOR);
	sysport_writel(priv, RSB32BX_CFG2_VENDOR, RXCHK_RSB32BX_CFG2);
	sysport_rmw(priv, RBUF_CONTROL, RBUF_RSB_MODE,
		    FIELD_PREP(RBUF_RSB_MODE, RBUF_RSB_MODE_RSB32) |
		    RBUF_4B_ALGN | RBUF_BAD_PKT_DISCARD);

	priv->rx_cons = 0;
	priv->tx_prod = 0;
	priv->tx_cons = 0;
	priv->csb[0] = 0;

	sysport_rmw(priv, RDMA_CONTROL, RDMA_EN | RDMA_RING_CFG,
		    RDMA_RING_CFG_DDR_DESC);
	sysport_writel(priv, 0, RDMA_CINDEX(0));
	sysport_writel(priv, lower_32_bits(priv->rx_ring_dma),
		       RDMA_DDR_DESC_RING_START_LO(0));
	sysport_writel(priv, upper_32_bits(priv->rx_ring_dma),
		       RDMA_DDR_DESC_RING_START_HI(0));
	sysport_writel(priv, RX_RING_ORDER, RDMA_DDR_DESC_RING_SIZE(0));
	sysport_writel(priv, LOCRAM_RING_EN |
		       FIELD_PREP(LOCRAM_RING_SIZE, LOCRAM_RING_SIZE_VENDOR),
		       RDMA_LOCRAM_DESCRING_SIZE(0));
	sysport_writel(priv, FIELD_PREP(RDMA_INTR_TIMEOUT, RX_COAL_TIMEOUT) |
		       FIELD_PREP(RDMA_INTR_THRESH, RX_COAL_FRAMES),
		       RDMA_BUFDONE_INTR_CFG(0));

	sysport_writel(priv, 1, TDMA_CSB_INTR_CFG);
	sysport_writel(priv, lower_32_bits(priv->csb_dma), TDMA_CSB_ADDR_LO);
	sysport_writel(priv, upper_32_bits(priv->csb_dma), TDMA_CSB_ADDR_HI);
	sysport_rmw(priv, TDMA_CONTROL, 0, TDMA_CSB_WR_EN);

	sysport_writel(priv, TX_RING_MAX_THRESHOLD,
		       TDMA_DESC_RING_MAX_THRESHOLD(0));
	sysport_writel(priv, lower_32_bits(priv->tx_ring_dma),
		       TDMA_DDR_DESC_RING_START_LO(0));
	sysport_writel(priv, upper_32_bits(priv->tx_ring_dma),
		       TDMA_DDR_DESC_RING_START_HI(0));
	sysport_writel(priv, TX_RING_ORDER, TDMA_DDR_DESC_RING_SIZE(0));
	sysport_writel(priv, DDR_DESC_RING_CTRL_VENDOR, TDMA_DDR_DESC_RING_CTRL(0));
	sysport_writel(priv, DDR_DESC_RING_PUSH_TIMER_VENDOR,
		       TDMA_DDR_DESC_RING_PUSH_TIMER(0));
	sysport_writel(priv, FIELD_PREP(RING_INTR_TIMEOUT, TX_COAL_TIMEOUT) |
		       FIELD_PREP(RING_INTR_THRESH, TX_COAL_FRAMES),
		       TDMA_DESC_RING_INTR_CONTROL(0));
	sysport_writel(priv, TDMA_MAPPING_IGNORE_STATUS, TDMA_DESC_RING_MAPPING(0));
	sysport_writel(priv, 0, TDMA_TIER1_ARB_CTRL(0));
	sysport_writel(priv, BIT(0), TDMA_TIER1_ARB_QUEUE_EN(0));

	sysport_writel(priv, INTC_SEL_RDMA_BUF_DONE, INTC(0) + INTC_MAPPING_0);
	sysport_writel(priv, 0, INTC(1) + INTC_MAPPING_1);
	sysport_writel(priv, INTC_SEL_CSB_DONE, INTC(1) + INTC_MAPPING_0);
	sysport_writel(priv, INTC_CSB_EN_ALL, INTC(1) + INTC_CSB_EN);

	sysport_rmw(priv, TDMA_CONTROL, TDMA_SW_BRCM_TAG,
		    TDMA_TPD_16B_EN | TDMA_RING_CFG);
	sysport_rmw(priv, RXCHK_CONTROL, 0, RXCHK_MLT_EN);

	wmb();	/* rings before DMA enable */

	sysport_rmw(priv, RDMA_CONTROL, 0, RDMA_EN);
	ret = readl_poll_timeout(priv->base + RDMA_STATUS, val,
				 !(val & RDMA_DISABLED), 10, 10000);
	if (ret) {
		dev_err(priv->dev, "RDMA did not start: %08x\n", val);
		return ret;
	}

	sysport_rmw(priv, TDMA_CONTROL, 0, TDMA_EN);
	ret = readl_poll_timeout(priv->base + TDMA_STATUS, val,
				 !(val & TDMA_DISABLED), 10, 10000);
	if (ret) {
		dev_err(priv->dev, "TDMA did not start: %08x\n", val);
		return ret;
	}

	/*
	 * The doorbell is not cleared by the flush. If the ring is enabled
	 * before, HW fetches old descriptors and TX hangs.
	 */
	sysport_writel(priv, 0, TDMA_DESC_RING_PROD_CONS(0));
	sysport_writel(priv, TDMA_RING_EN, TDMA_DESC_RING_CONTROL(0));

	/* vendor clock divider setting */
	sysport_rmw(priv, TOPCTRL_MISC_CNTL, MISC_CNTL_CLK_DIV,
		    FIELD_PREP(MISC_CNTL_CLK_DIV, MISC_CNTL_CLK_DIV_VENDOR));

	/*
	 * RDMA_PINDEX[31:16] counts frames dropped because no buffer was
	 * available. It is not reset by the DMA flush, so use the current
	 * value as the baseline.
	 */
	priv->rx_missed = upper_16_bits(sysport_readl(priv, RDMA_PINDEX(0)));

	return 0;
}

static void sysport_mac_config(struct phylink_config *config, unsigned int mode,
			       const struct phylink_link_state *state)
{
}

static void sysport_mac_link_down(struct phylink_config *config,
				  unsigned int mode, phy_interface_t interface)
{
	struct bcmbca_sysport *priv = netdev_priv(to_net_dev(config->dev));

	spin_lock_bh(&priv->cmd_lock);
	umac_writel(priv, umac_readl(priv, UMAC_CMD) & ~(CMD_TX_EN | CMD_RX_EN),
		    UMAC_CMD);
	spin_unlock_bh(&priv->cmd_lock);
}

static void sysport_mac_link_up(struct phylink_config *config,
				struct phy_device *phy, unsigned int mode,
				phy_interface_t interface, int speed, int duplex,
				bool tx_pause, bool rx_pause)
{
	struct bcmbca_sysport *priv = netdev_priv(to_net_dev(config->dev));
	u32 cmd = 0;

	switch (speed) {
	case SPEED_1000:
		cmd |= CMD_SPEED_1000 << CMD_SPEED_SHIFT;
		break;
	case SPEED_100:
		cmd |= CMD_SPEED_100 << CMD_SPEED_SHIFT;
		break;
	default:
		cmd |= CMD_SPEED_10 << CMD_SPEED_SHIFT;
		break;
	}
	if (duplex == DUPLEX_HALF)
		cmd |= CMD_HD_EN;
	if (!rx_pause)
		cmd |= CMD_RX_PAUSE_IGNORE;
	if (!tx_pause)
		cmd |= CMD_TX_PAUSE_IGNORE;

	spin_lock_bh(&priv->cmd_lock);
	cmd |= umac_readl(priv, UMAC_CMD) &
	       ~((CMD_SPEED_MASK << CMD_SPEED_SHIFT) | CMD_HD_EN |
		 CMD_RX_PAUSE_IGNORE | CMD_TX_PAUSE_IGNORE);
	umac_writel(priv, cmd | CMD_TX_EN | CMD_RX_EN, UMAC_CMD);
	spin_unlock_bh(&priv->cmd_lock);
}

static const struct phylink_mac_ops sysport_phylink_ops = {
	.mac_config	= sysport_mac_config,
	.mac_link_down	= sysport_mac_link_down,
	.mac_link_up	= sysport_mac_link_up,
};

static void sysport_set_rx_mode(struct net_device *ndev);

static int sysport_open(struct net_device *ndev)
{
	struct bcmbca_sysport *priv = netdev_priv(ndev);
	int ret;

	/* a pause frame can stall TDMA, reset UniMAC before draining */
	sysport_umac_reset(priv);
	ret = sysport_dma_stop(priv);
	if (ret)
		return ret;

	ret = sysport_alloc_rings(priv);
	if (ret)
		return ret;

	ret = sysport_hw_init(priv);
	if (ret)
		goto err_dma;

	ret = phylink_of_phy_connect(priv->phylink, priv->dev->of_node, 0);
	if (ret)
		goto err_dma;

	snprintf(priv->irq_rx_name, sizeof(priv->irq_rx_name), "%s-rx",
		 ndev->name);
	snprintf(priv->irq_tx_name, sizeof(priv->irq_tx_name), "%s-tx",
		 ndev->name);
	ret = request_irq(priv->irq_rx, sysport_rx_isr, 0, priv->irq_rx_name,
			  priv);
	if (ret)
		goto err_phy;
	ret = request_irq(priv->irq_tx, sysport_tx_isr, 0, priv->irq_tx_name,
			  priv);
	if (ret)
		goto err_irq_rx;

	napi_enable(&priv->rx_napi);
	napi_enable(&priv->tx_napi);
	intrl2_ack(priv, 0);
	intrl2_ack(priv, 1);
	intrl2_unmask(priv, 0);
	intrl2_unmask(priv, 1);

	phylink_start(priv->phylink);
	sysport_set_rx_mode(ndev);
	netif_start_queue(ndev);
	return 0;

err_irq_rx:
	free_irq(priv->irq_rx, priv);
err_phy:
	phylink_disconnect_phy(priv->phylink);
err_dma:
	if (sysport_dma_stop(priv))
		sysport_leak_rings(priv);
	else
		sysport_free_rings(priv);
	return ret;
}

static int sysport_stop(struct net_device *ndev)
{
	struct bcmbca_sysport *priv = netdev_priv(ndev);

	netif_stop_queue(ndev);
	phylink_stop(priv->phylink);
	phylink_disconnect_phy(priv->phylink);

	napi_disable(&priv->rx_napi);
	napi_disable(&priv->tx_napi);
	/* tx_napi can wake the queue after the stop above */
	netif_tx_disable(ndev);
	/* a poll can still unmask right after napi_complete_done() */
	synchronize_net();
	intrl2_mask(priv, 0);
	intrl2_mask(priv, 1);
	free_irq(priv->irq_rx, priv);
	free_irq(priv->irq_tx, priv);

	/* a pause frame can stall TDMA, reset UniMAC before draining */
	sysport_umac_reset(priv);
	if (sysport_dma_stop(priv))
		sysport_leak_rings(priv);
	else
		sysport_free_rings(priv);
	return 0;
}

static int sysport_change_mtu(struct net_device *ndev, int new_mtu)
{
	struct bcmbca_sysport *priv = netdev_priv(ndev);

	WRITE_ONCE(ndev->mtu, new_mtu);
	sysport_set_max_frame_len(priv, new_mtu);
	return 0;
}

static int sysport_set_mac_address(struct net_device *ndev, void *p)
{
	struct bcmbca_sysport *priv = netdev_priv(ndev);
	int ret;

	ret = eth_mac_addr(ndev, p);
	if (ret)
		return ret;
	sysport_set_mac(priv, ndev->dev_addr);
	return 0;
}

static int sysport_ioctl(struct net_device *ndev, struct ifreq *ifr, int cmd)
{
	struct bcmbca_sysport *priv = netdev_priv(ndev);

	return phylink_mii_ioctl(priv->phylink, ifr, cmd);
}

static void sysport_set_rx_mode(struct net_device *ndev)
{
	struct bcmbca_sysport *priv = netdev_priv(ndev);
	u32 cmd;

	spin_lock_bh(&priv->cmd_lock);
	cmd = umac_readl(priv, UMAC_CMD);
	if (ndev->flags & IFF_PROMISC)
		cmd |= CMD_PROMISC;
	else
		cmd &= ~CMD_PROMISC;
	umac_writel(priv, cmd, UMAC_CMD);
	spin_unlock_bh(&priv->cmd_lock);
}

static void sysport_get_stats64(struct net_device *ndev,
				struct rtnl_link_stats64 *stats)
{
	struct bcmbca_sysport *priv = netdev_priv(ndev);
	unsigned int start;

	do {
		start = u64_stats_fetch_begin(&priv->rx_stats_sync);
		stats->rx_packets = u64_stats_read(&priv->rx_packets);
		stats->rx_bytes = u64_stats_read(&priv->rx_bytes);
		stats->rx_errors = u64_stats_read(&priv->rx_errors);
		stats->rx_dropped = u64_stats_read(&priv->rx_dropped);
		stats->rx_missed_errors = u64_stats_read(&priv->rx_missed_errors);
		stats->rx_length_errors = u64_stats_read(&priv->rx_length_errors);
	} while (u64_stats_fetch_retry(&priv->rx_stats_sync, start));

	do {
		start = u64_stats_fetch_begin(&priv->tx_stats_sync);
		stats->tx_packets = u64_stats_read(&priv->tx_packets);
		stats->tx_bytes = u64_stats_read(&priv->tx_bytes);
	} while (u64_stats_fetch_retry(&priv->tx_stats_sync, start));

	do {
		start = u64_stats_fetch_begin(&priv->tx_drop_stats_sync);
		stats->tx_dropped = u64_stats_read(&priv->tx_dropped);
	} while (u64_stats_fetch_retry(&priv->tx_drop_stats_sync, start));
}

static const struct net_device_ops sysport_netdev_ops = {
	.ndo_open		= sysport_open,
	.ndo_stop		= sysport_stop,
	.ndo_start_xmit		= sysport_xmit,
	.ndo_set_mac_address	= sysport_set_mac_address,
	.ndo_change_mtu		= sysport_change_mtu,
	.ndo_set_rx_mode	= sysport_set_rx_mode,
	.ndo_get_stats64	= sysport_get_stats64,
	.ndo_validate_addr	= eth_validate_addr,
	.ndo_eth_ioctl		= sysport_ioctl,
};

static int sysport_get_link_ksettings(struct net_device *ndev,
				      struct ethtool_link_ksettings *cmd)
{
	struct bcmbca_sysport *priv = netdev_priv(ndev);

	return phylink_ethtool_ksettings_get(priv->phylink, cmd);
}

static int sysport_set_link_ksettings(struct net_device *ndev,
				      const struct ethtool_link_ksettings *cmd)
{
	struct bcmbca_sysport *priv = netdev_priv(ndev);

	return phylink_ethtool_ksettings_set(priv->phylink, cmd);
}

static const struct ethtool_ops sysport_ethtool_ops = {
	.get_link		= ethtool_op_get_link,
	.get_link_ksettings	= sysport_get_link_ksettings,
	.set_link_ksettings	= sysport_set_link_ksettings,
};

static int bcmbca_sysport_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct bcmbca_sysport *priv;
	struct net_device *ndev;
	struct resource *res;
	phy_interface_t mode;
	int ret;

	ndev = devm_alloc_etherdev(dev, sizeof(*priv));
	if (!ndev)
		return -ENOMEM;
	SET_NETDEV_DEV(ndev, dev);
	platform_set_drvdata(pdev, ndev);

	priv = netdev_priv(ndev);
	priv->ndev = ndev;
	priv->dev = dev;
	spin_lock_init(&priv->cmd_lock);
	u64_stats_init(&priv->rx_stats_sync);
	u64_stats_init(&priv->tx_stats_sync);
	u64_stats_init(&priv->tx_drop_stats_sync);

	priv->base = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
	if (IS_ERR(priv->base))
		return PTR_ERR(priv->base);

	priv->irq_rx = platform_get_irq_byname(pdev, "intrl2-0");
	if (priv->irq_rx < 0)
		return priv->irq_rx;
	priv->irq_tx = platform_get_irq_byname(pdev, "intrl2-1");
	if (priv->irq_tx < 0)
		return priv->irq_tx;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	/* CFE leaves RX DMA running into its own buffers */
	sysport_umac_reset(priv);
	ret = sysport_dma_stop(priv);
	if (ret)
		return ret;
	intrl2_disable_all(priv);

	ret = of_get_ethdev_address(dev->of_node, ndev);
	if (ret == -EPROBE_DEFER)
		return ret;
	if (ret)
		eth_hw_addr_random(ndev);

	ret = of_get_phy_mode(dev->of_node, &mode);
	if (ret)
		return dev_err_probe(dev, ret, "missing phy-mode\n");

	priv->phylink_config.dev = &ndev->dev;
	priv->phylink_config.type = PHYLINK_NETDEV;
	priv->phylink_config.mac_capabilities = MAC_SYM_PAUSE | MAC_ASYM_PAUSE |
						MAC_10 | MAC_100 | MAC_1000FD;
	__set_bit(mode, priv->phylink_config.supported_interfaces);

	priv->phylink = phylink_create(&priv->phylink_config,
				       of_fwnode_handle(dev->of_node), mode,
				       &sysport_phylink_ops);
	if (IS_ERR(priv->phylink))
		return PTR_ERR(priv->phylink);

	ndev->netdev_ops = &sysport_netdev_ops;
	ndev->ethtool_ops = &sysport_ethtool_ops;
	ndev->max_mtu = SYSPORT_MAX_MTU;
	netif_napi_add_weight(ndev, &priv->rx_napi, sysport_rx_poll, NAPI_WEIGHT);
	netif_napi_add_tx(ndev, &priv->tx_napi, sysport_tx_poll);
	/* no xmit (e.g. netpoll) before the rings exist */
	netif_stop_queue(ndev);

	ret = register_netdev(ndev);
	if (ret) {
		phylink_destroy(priv->phylink);
		return ret;
	}

	netdev_info(ndev, "BCMBCA SYSTEMPORT rev %u at %pa, irq %d/%d\n",
		    sysport_readl(priv, TOPCTRL_REV_CNTL) & REV_MASK,
		    &res->start, priv->irq_rx, priv->irq_tx);
	return 0;
}

static void bcmbca_sysport_remove(struct platform_device *pdev)
{
	struct net_device *ndev = platform_get_drvdata(pdev);
	struct bcmbca_sysport *priv = netdev_priv(ndev);

	unregister_netdev(ndev);
	phylink_destroy(priv->phylink);
}

/* stop DMA into kernel memory, e.g. before kexec */
static void bcmbca_sysport_shutdown(struct platform_device *pdev)
{
	struct net_device *ndev = platform_get_drvdata(pdev);

	rtnl_lock();
	netif_device_detach(ndev);
	if (netif_running(ndev))
		dev_close(ndev);
	rtnl_unlock();
}

static const struct of_device_id bcmbca_sysport_of_match[] = {
	{ .compatible = "brcm,bcm47622-systemport" },
	{ }
};
MODULE_DEVICE_TABLE(of, bcmbca_sysport_of_match);

static struct platform_driver bcmbca_sysport_driver = {
	.probe	= bcmbca_sysport_probe,
	.remove	= bcmbca_sysport_remove,
	.shutdown = bcmbca_sysport_shutdown,
	.driver	= {
		.name		= "bcmbca-sysport",
		.of_match_table	= bcmbca_sysport_of_match,
	},
};
module_platform_driver(bcmbca_sysport_driver);

MODULE_AUTHOR("Wadim Mueller <wafgo01@gmail.com>");
MODULE_DESCRIPTION("Broadcom BCMBCA SYSTEMPORT Ethernet driver");
MODULE_LICENSE("GPL");
