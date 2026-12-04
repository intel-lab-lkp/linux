// SPDX-License-Identifier: GPL-2.0-only
/*
 * Broadcom BCMBCA SYSTEMPORT Ethernet driver (BCM47622 family)
 *
 * Only RX queue 0 and TX ring 0 are used, no Broadcom tag offload.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/of_net.h>
#include <linux/phylink.h>
#include <linux/platform_device.h>

#include "unimac.h"

/* Top level control */
#define TOPCTRL_RX_FLUSH_CNTL		0x0004
#define TOPCTRL_TX_FLUSH_CNTL		0x0008
#define  TOPCTRL_FLUSH			BIT(0)
#define TOPCTRL_MISC_CNTL		0x000c
#define TOPCTRL_PM_CNTL			0x0010
#define TOPCTRL_TIMER_TICK_CNTL		0x0018
#define TOPCTRL_MISC_SWAP_CFG		0x0020
#define  SWAP_CFG_SPE_SWAP		GENMASK(13, 12)

/* RX checker */
#define RXCHK_CONTROL			0x0300
#define  RXCHK_EN			BIT(0)
#define  RXCHK_SKIP_FCS			BIT(1)
#define  RXCHK_BIT19			BIT(19)
#define  RXCHK_MLT_EN			BIT(27)
#define RXCHK_RSB32BX_CFG1		0x0368
#define RXCHK_RSB32BX_CFG2		0x036c

/* RX buffer */
#define RBUF_CONTROL			0x0400
#define  RBUF_RSB_MODE_MASK		GENMASK(2, 0)
#define  RBUF_RSB_MODE_RSB32		0x2
#define  RBUF_BAD_PKT_DISCARD		BIT(4)

#define SYS_PORT_UMAC_OFFSET		0x0800

/* RX DMA */
#define RDMA_CONTROL			0x3080
#define  RDMA_EN			BIT(0)
#define  RDMA_RING_CFG			BIT(1)
#define  RDMA_BIT2			BIT(2)
#define RDMA_STATUS			0x3084
#define  RDMA_DISABLED			BIT(0)
#define RDMA_LOCRAM_DESCRING_SIZE(q)	(0x30b0 + (q) * 4)
#define  LOCRAM_RING_EN			BIT(17)
#define RDMA_PINDEX(q)			(0x30f0 + (q) * 4)
#define RDMA_CINDEX(q)			(0x3110 + (q) * 4)
#define RDMA_BUFDONE_INTR_CFG(q)	(0x3130 + (q) * 4)
#define RDMA_DDR_DESC_RING_START_LO(q)	(0x3170 + (q) * 8)
#define RDMA_DDR_DESC_RING_START_HI(q)	(0x3174 + (q) * 8)
#define RDMA_DDR_DESC_RING_SIZE(q)	(0x31b0 + (q) * 4)

/* TX DMA */
#define TDMA_DESC_RING_CONTROL(r)	(0x4200 + (r) * 4)
#define  TDMA_RING_EN			BIT(1)
#define TDMA_DESC_RING_MAX_THRESHOLD(r)	(0x4380 + (r) * 4)
#define TDMA_DESC_RING_INTR_CONTROL(r)	(0x4400 + (r) * 4)
#define TDMA_DESC_RING_PROD_CONS(r)	(0x4480 + (r) * 4)
#define TDMA_DESC_RING_MAPPING(r)	(0x4500 + (r) * 4)
#define  TDMA_MAPPING_IGNORE_STATUS	BIT(6)
#define TDMA_DDR_DESC_RING_START_LO(r)	(0x4600 + (r) * 8)
#define TDMA_DDR_DESC_RING_START_HI(r)	(0x4604 + (r) * 8)
#define TDMA_DDR_DESC_RING_SIZE(r)	(0x4700 + (r) * 4)
#define TDMA_DDR_DESC_RING_CTRL(r)	(0x4780 + (r) * 4)
#define TDMA_DDR_DESC_RING_PUSH_TIMER(r) (0x4800 + (r) * 4)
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
#define  INTRL2_CPU_MASK_SET		0x10
#define  INTRL2_CPU_MASK_CLEAR		0x14
#define INTC(n)				(0x8300 + (n) * 0x20)
#define  INTC_MAPPING_1			0x00
#define  INTC_MAPPING_0			0x04
#define  INTC_CSB_EN			0x0c
#define  INTC_SEL_RDMA_BUF_DONE		1
#define  INTC_SEL_CSB_DONE		2

/* TX descriptor, word 1 */
#define TX_DESC_LEN			GENMASK(31, 18)
#define TX_DESC_EOP			BIT(17)
#define TX_DESC_SOP			BIT(16)
#define TX_DESC_APP_CRC			BIT(11)

/* RX status block in front of each frame */
#define RSB_LEN				32
#define RSB_LEN_OFFSET			2	/* u16, bits 15:2: RSB + frame, no FCS */
#define RSB_FLAGS_OFFSET		0x0e
#define  RSB_FLAG_ERROR			BIT(0)

#define RX_RING_ORDER			9
#define RX_RING_SIZE			BIT(RX_RING_ORDER)
#define TX_RING_ORDER			9
#define TX_RING_SIZE			BIT(TX_RING_ORDER)
#define RX_BUF_SIZE			2048	/* RDMA_PKTBUF_SIZE reset value */
#define RX_BUF_ALLOC			(RX_BUF_SIZE + \
					 SKB_DATA_ALIGN(sizeof(struct skb_shared_info)))
#define CSB_SIZE			128
#define NAPI_WEIGHT			64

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

	struct napi_struct rx_napi;
	struct napi_struct tx_napi;

	struct sysport_rx_desc *rx_ring;
	dma_addr_t rx_ring_dma;
	struct sysport_rx_slot rx_slots[RX_RING_SIZE];
	u16 rx_cons;

	struct sysport_tx_desc *tx_ring;
	dma_addr_t tx_ring_dma;
	struct sysport_tx_slot tx_slots[TX_RING_SIZE];
	u16 tx_prod;
	u16 tx_cons;
	spinlock_t tx_lock;		/* tx_prod, TX ring */

	__le16 *csb;
	dma_addr_t csb_dma;

	struct phylink *phylink;
	struct phylink_config phylink_config;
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

static void *sysport_rx_alloc(struct bcmbca_sysport *priv, dma_addr_t *dma,
			      bool in_napi)
{
	void *buf;

	buf = in_napi ? napi_alloc_frag(RX_BUF_ALLOC) :
			netdev_alloc_frag(RX_BUF_ALLOC);
	if (!buf)
		return NULL;

	*dma = dma_map_single(priv->dev, buf, RX_BUF_SIZE, DMA_FROM_DEVICE);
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
	struct net_device *ndev = priv->ndev;
	int done = 0;
	u16 pindex;

	pindex = sysport_readl(priv, RDMA_PINDEX(0));

	while (done < budget && priv->rx_cons != pindex) {
		unsigned int idx = priv->rx_cons & (RX_RING_SIZE - 1);
		struct sysport_rx_slot *slot = &priv->rx_slots[idx];
		void *buf = slot->buf, *new_buf;
		struct sk_buff *skb;
		dma_addr_t new_dma;
		unsigned int len;
		u8 flags;

		new_buf = sysport_rx_alloc(priv, &new_dma, true);
		if (!new_buf) {
			/* keep old buffer in the ring */
			ndev->stats.rx_dropped++;
			dma_sync_single_for_device(priv->dev, slot->dma,
						   RX_BUF_SIZE, DMA_FROM_DEVICE);
			goto next;
		}
		dma_unmap_single(priv->dev, slot->dma, RX_BUF_SIZE, DMA_FROM_DEVICE);
		sysport_rx_post(priv, idx, new_buf, new_dma);

		len = get_unaligned_le16(buf + RSB_LEN_OFFSET) >> 2;
		flags = *(u8 *)(buf + RSB_FLAGS_OFFSET);

		if ((flags & RSB_FLAG_ERROR) || len < RSB_LEN + ETH_ZLEN ||
		    len > RX_BUF_SIZE) {
			ndev->stats.rx_errors++;
			skb_free_frag(buf);
			goto next;
		}
		len -= RSB_LEN;	/* no FCS */

		skb = napi_build_skb(buf, RX_BUF_ALLOC);
		if (!skb) {
			ndev->stats.rx_dropped++;
			skb_free_frag(buf);
			goto next;
		}
		skb_reserve(skb, RSB_LEN);
		skb_put(skb, len);
		skb->protocol = eth_type_trans(skb, ndev);

		ndev->stats.rx_packets++;
		ndev->stats.rx_bytes += len;
		napi_gro_receive(napi, skb);
next:
		priv->rx_cons++;
		done++;
	}

	dma_wmb();
	sysport_writel(priv, priv->rx_cons, RDMA_CINDEX(0));

	if (done < budget && napi_complete_done(napi, done)) {
		intrl2_ack(priv, 0);
		intrl2_unmask(priv, 0);
	}

	return done;
}

static irqreturn_t sysport_rx_isr(int irq, void *data)
{
	struct bcmbca_sysport *priv = data;

	intrl2_mask(priv, 0);
	intrl2_ack(priv, 0);
	napi_schedule(&priv->rx_napi);
	return IRQ_HANDLED;
}

static int sysport_tx_poll(struct napi_struct *napi, int budget)
{
	struct bcmbca_sysport *priv = container_of(napi, struct bcmbca_sysport, tx_napi);
	struct net_device *ndev = priv->ndev;
	unsigned int pkts = 0, bytes = 0;
	u16 hw_cons;

	dma_rmb();
	hw_cons = le16_to_cpu(READ_ONCE(priv->csb[0]));

	while (priv->tx_cons != hw_cons) {
		struct sysport_tx_slot *slot;

		slot = &priv->tx_slots[priv->tx_cons & (TX_RING_SIZE - 1)];
		dma_unmap_single(priv->dev, slot->dma, slot->len, DMA_TO_DEVICE);
		bytes += slot->len;
		pkts++;
		napi_consume_skb(slot->skb, budget);
		slot->skb = NULL;
		priv->tx_cons++;
	}

	ndev->stats.tx_packets += pkts;
	ndev->stats.tx_bytes += bytes;
	netdev_completed_queue(ndev, pkts, bytes);

	if (netif_queue_stopped(ndev) && pkts)
		netif_wake_queue(ndev);

	if (napi_complete_done(napi, 0)) {
		intrl2_ack(priv, 1);
		intrl2_unmask(priv, 1);
	}

	return 0;
}

static irqreturn_t sysport_tx_isr(int irq, void *data)
{
	struct bcmbca_sysport *priv = data;

	intrl2_mask(priv, 1);
	intrl2_ack(priv, 1);
	napi_schedule(&priv->tx_napi);
	return IRQ_HANDLED;
}

static netdev_tx_t sysport_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct bcmbca_sysport *priv = netdev_priv(ndev);
	struct sysport_tx_desc *desc;
	struct sysport_tx_slot *slot;
	unsigned int idx;
	dma_addr_t dma;

	if (skb_put_padto(skb, ETH_ZLEN))
		return NETDEV_TX_OK;

	dma = dma_map_single(priv->dev, skb->data, skb->len, DMA_TO_DEVICE);
	if (dma_mapping_error(priv->dev, dma)) {
		ndev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	spin_lock_bh(&priv->tx_lock);

	idx = priv->tx_prod & (TX_RING_SIZE - 1);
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
	priv->tx_prod++;

	dma_wmb();
	writel(priv->tx_prod, priv->base + TDMA_DESC_RING_PROD_CONS(0));

	if ((u16)(priv->tx_prod - READ_ONCE(priv->tx_cons)) >= TX_RING_SIZE - 1)
		netif_stop_queue(ndev);

	spin_unlock_bh(&priv->tx_lock);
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
	if (ret)
		dev_warn(priv->dev, "RDMA did not stop: %08x\n", val);

	ret = readl_poll_timeout(priv->base + TDMA_STATUS, val,
				 val & TDMA_DISABLED, 10, 10000);
	if (ret)
		dev_warn(priv->dev, "TDMA did not stop: %08x\n", val);

	return 0;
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

static int sysport_hw_init(struct bcmbca_sysport *priv)
{
	u32 val;
	int ret;

	sysport_dma_stop(priv);
	/* ring stays off until doorbell is reset, see below */
	sysport_writel(priv, 0, TDMA_DESC_RING_CONTROL(0));

	/* ring indexes survive a soft reset, only the flush clears them */
	sysport_writel(priv, TOPCTRL_FLUSH, TOPCTRL_RX_FLUSH_CNTL);
	sysport_writel(priv, TOPCTRL_FLUSH, TOPCTRL_TX_FLUSH_CNTL);
	usleep_range(1000, 2000);
	sysport_writel(priv, 0, TOPCTRL_RX_FLUSH_CNTL);
	sysport_writel(priv, 0, TOPCTRL_TX_FLUSH_CNTL);

	/* RX/TX are enabled in mac_link_up */
	umac_writel(priv, CMD_SW_RESET, UMAC_CMD);
	usleep_range(10, 20);
	umac_writel(priv, 0, UMAC_CMD);
	sysport_set_mac(priv, priv->ndev->dev_addr);

	sysport_rmw(priv, TOPCTRL_MISC_SWAP_CFG, SWAP_CFG_SPE_SWAP, 0);
	sysport_writel(priv, 0xfa, TOPCTRL_TIMER_TICK_CNTL);

	sysport_rmw(priv, RXCHK_CONTROL, RXCHK_BIT19, RXCHK_EN | RXCHK_SKIP_FCS);
	sysport_rmw(priv, RXCHK_RSB32BX_CFG1, 0, 0xf);
	sysport_writel(priv, 0x3ffff, RXCHK_RSB32BX_CFG2);
	sysport_rmw(priv, RBUF_CONTROL, RBUF_RSB_MODE_MASK,
		    RBUF_RSB_MODE_RSB32 | RBUF_BAD_PKT_DISCARD);

	priv->rx_cons = 0;
	priv->tx_prod = 0;
	priv->tx_cons = 0;
	priv->csb[0] = 0;

	sysport_rmw(priv, RDMA_CONTROL, RDMA_EN | RDMA_BIT2, RDMA_RING_CFG);
	sysport_writel(priv, 0, RDMA_CINDEX(0));
	sysport_writel(priv, lower_32_bits(priv->rx_ring_dma),
		       RDMA_DDR_DESC_RING_START_LO(0));
	sysport_writel(priv, upper_32_bits(priv->rx_ring_dma),
		       RDMA_DDR_DESC_RING_START_HI(0));
	sysport_writel(priv, RX_RING_ORDER, RDMA_DDR_DESC_RING_SIZE(0));
	sysport_writel(priv, LOCRAM_RING_EN | 0x80, RDMA_LOCRAM_DESCRING_SIZE(0));
	sysport_writel(priv, 0x00a00020, RDMA_BUFDONE_INTR_CFG(0));

	sysport_writel(priv, 1, TDMA_CSB_INTR_CFG);
	sysport_writel(priv, lower_32_bits(priv->csb_dma), TDMA_CSB_ADDR_LO);
	sysport_writel(priv, upper_32_bits(priv->csb_dma), TDMA_CSB_ADDR_HI);
	sysport_rmw(priv, TDMA_CONTROL, 0, TDMA_CSB_WR_EN);

	sysport_writel(priv, 0x20, TDMA_DESC_RING_MAX_THRESHOLD(0));
	sysport_writel(priv, lower_32_bits(priv->tx_ring_dma),
		       TDMA_DDR_DESC_RING_START_LO(0));
	sysport_writel(priv, upper_32_bits(priv->tx_ring_dma),
		       TDMA_DDR_DESC_RING_START_HI(0));
	sysport_writel(priv, TX_RING_ORDER, TDMA_DDR_DESC_RING_SIZE(0));
	sysport_writel(priv, 0x808, TDMA_DDR_DESC_RING_CTRL(0));
	sysport_writel(priv, 0x10, TDMA_DDR_DESC_RING_PUSH_TIMER(0));
	sysport_writel(priv, 0x033a0080, TDMA_DESC_RING_INTR_CONTROL(0));
	sysport_writel(priv, TDMA_MAPPING_IGNORE_STATUS, TDMA_DESC_RING_MAPPING(0));
	sysport_writel(priv, 0, TDMA_TIER1_ARB_CTRL(0));
	sysport_writel(priv, BIT(0), TDMA_TIER1_ARB_QUEUE_EN(0));

	sysport_writel(priv, INTC_SEL_RDMA_BUF_DONE, INTC(0) + INTC_MAPPING_0);
	sysport_writel(priv, 0, INTC(1) + INTC_MAPPING_1);
	sysport_writel(priv, INTC_SEL_CSB_DONE, INTC(1) + INTC_MAPPING_0);
	sysport_writel(priv, 0xff, INTC(1) + INTC_CSB_EN);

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

	sysport_rmw(priv, TOPCTRL_MISC_CNTL, ~0xff00U, 0x800);
	sysport_rmw(priv, TOPCTRL_PM_CNTL, 0, 0x7);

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
	u32 cmd = umac_readl(priv, UMAC_CMD);

	umac_writel(priv, cmd & ~(CMD_TX_EN | CMD_RX_EN), UMAC_CMD);
}

static void sysport_mac_link_up(struct phylink_config *config,
				struct phy_device *phy, unsigned int mode,
				phy_interface_t interface, int speed, int duplex,
				bool tx_pause, bool rx_pause)
{
	struct bcmbca_sysport *priv = netdev_priv(to_net_dev(config->dev));
	u32 cmd = umac_readl(priv, UMAC_CMD);

	cmd &= ~((CMD_SPEED_MASK << CMD_SPEED_SHIFT) | CMD_HD_EN |
		 CMD_RX_PAUSE_IGNORE | CMD_TX_PAUSE_IGNORE);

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

	umac_writel(priv, cmd | CMD_TX_EN | CMD_RX_EN, UMAC_CMD);
}

static const struct phylink_mac_ops sysport_phylink_ops = {
	.mac_config	= sysport_mac_config,
	.mac_link_down	= sysport_mac_link_down,
	.mac_link_up	= sysport_mac_link_up,
};

static int sysport_open(struct net_device *ndev)
{
	struct bcmbca_sysport *priv = netdev_priv(ndev);
	int ret;

	ret = sysport_alloc_rings(priv);
	if (ret)
		return ret;

	ret = sysport_hw_init(priv);
	if (ret)
		goto err_rings;

	ret = phylink_of_phy_connect(priv->phylink, priv->dev->of_node, 0);
	if (ret)
		goto err_dma;

	ret = request_irq(priv->irq_rx, sysport_rx_isr, 0, "sysport-rx", priv);
	if (ret)
		goto err_phy;
	ret = request_irq(priv->irq_tx, sysport_tx_isr, 0, "sysport-tx", priv);
	if (ret)
		goto err_irq_rx;

	napi_enable(&priv->rx_napi);
	napi_enable(&priv->tx_napi);
	intrl2_ack(priv, 0);
	intrl2_ack(priv, 1);
	intrl2_unmask(priv, 0);
	intrl2_unmask(priv, 1);

	phylink_start(priv->phylink);
	netif_start_queue(ndev);
	return 0;

err_irq_rx:
	free_irq(priv->irq_rx, priv);
err_phy:
	phylink_disconnect_phy(priv->phylink);
err_dma:
	sysport_dma_stop(priv);
err_rings:
	sysport_free_rings(priv);
	return ret;
}

static int sysport_stop(struct net_device *ndev)
{
	struct bcmbca_sysport *priv = netdev_priv(ndev);

	netif_stop_queue(ndev);
	phylink_stop(priv->phylink);
	phylink_disconnect_phy(priv->phylink);

	intrl2_mask(priv, 0);
	intrl2_mask(priv, 1);
	napi_disable(&priv->rx_napi);
	napi_disable(&priv->tx_napi);
	free_irq(priv->irq_rx, priv);
	free_irq(priv->irq_tx, priv);

	sysport_dma_stop(priv);
	sysport_free_rings(priv);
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

static const struct net_device_ops sysport_netdev_ops = {
	.ndo_open		= sysport_open,
	.ndo_stop		= sysport_stop,
	.ndo_start_xmit		= sysport_xmit,
	.ndo_set_mac_address	= sysport_set_mac_address,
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
	spin_lock_init(&priv->tx_lock);

	priv->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(priv->base))
		return PTR_ERR(priv->base);

	priv->irq_rx = platform_get_irq_byname(pdev, "rx");
	if (priv->irq_rx < 0)
		return priv->irq_rx;
	priv->irq_tx = platform_get_irq_byname(pdev, "tx");
	if (priv->irq_tx < 0)
		return priv->irq_tx;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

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
	ndev->min_mtu = ETH_ZLEN;
	ndev->max_mtu = ETH_DATA_LEN;
	netif_napi_add_weight(ndev, &priv->rx_napi, sysport_rx_poll, NAPI_WEIGHT);
	netif_napi_add_tx(ndev, &priv->tx_napi, sysport_tx_poll);

	ret = register_netdev(ndev);
	if (ret) {
		phylink_destroy(priv->phylink);
		return ret;
	}

	netdev_info(ndev, "BCMBCA SYSTEMPORT at %pa, irq %d/%d\n",
		    &pdev->resource[0].start, priv->irq_rx, priv->irq_tx);
	return 0;
}

static void bcmbca_sysport_remove(struct platform_device *pdev)
{
	struct net_device *ndev = platform_get_drvdata(pdev);
	struct bcmbca_sysport *priv = netdev_priv(ndev);

	unregister_netdev(ndev);
	phylink_destroy(priv->phylink);
}

static const struct of_device_id bcmbca_sysport_of_match[] = {
	{ .compatible = "brcm,bcm47622-systemport" },
	{ }
};
MODULE_DEVICE_TABLE(of, bcmbca_sysport_of_match);

static struct platform_driver bcmbca_sysport_driver = {
	.probe	= bcmbca_sysport_probe,
	.remove	= bcmbca_sysport_remove,
	.driver	= {
		.name		= "bcmbca-sysport",
		.of_match_table	= bcmbca_sysport_of_match,
	},
};
module_platform_driver(bcmbca_sysport_driver);

MODULE_DESCRIPTION("Broadcom BCMBCA SYSTEMPORT Ethernet driver");
MODULE_LICENSE("GPL");
