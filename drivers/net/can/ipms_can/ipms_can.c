// SPDX-License-Identifier: GPL-2.0-only
/*
 * IPMS CAN-CTRL IP Core driver for Linux
 *
 * Copyright (C) Fraunhofer-Institut for Photonic Microsystems (IPMS)
 * Maria-Reiche-Str. 2
 * 01109 Dresden
 *
 * This file is licensed under the terms of the GNU General Public
 * License version 2. This program is licensed "as is" without any
 * warranty of any kind, whether express or implied.
 *
 * \author  SVT
 * \date    2024-01-18
 * \brief   CAN Linux Kernel Module functions
 *
 * Copyright (C) 2026 StarFive Technology Co., Ltd.
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/can/dev.h>
#include <linux/can/error.h>
#include <linux/clk.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/ethtool.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/lockdep.h>
#include <linux/math.h>
#include <linux/mfd/syscon.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/string.h>

#define CAN_CTRL_NODECFG		0x2
/* CAN Error Signaling: disabled (0) or enabled (1), required for TDC */
#define   CAN_CTRL_CES			BIT(0)

#define CAN_CTRL_AC_TIME		0x4
#define   CAN_CTRL_AC_SEG_1		GENMASK(8, 0)
#define   CAN_CTRL_AC_SEG_2		GENMASK(22, 16)
#define   CAN_CTRL_AC_SJW		GENMASK(30, 24)

#define CAN_CTRL_FD_TIME		0x8
#define   CAN_CTRL_FD_SEG_1		GENMASK(7, 0)
#define   CAN_CTRL_FD_SEG_2		GENMASK(22, 16)
#define   CAN_CTRL_FD_SJW		GENMASK(30, 24)

#define CAN_CTRL_PRESC			0x10
#define   CAN_CTRL_PRESC_MASK		GENMASK(4, 0)	/* CAN bit timing: (all) prescaler */

#define CAN_CTRL_FD_TDC			0x11
/* Secondary Sample Point OFFset in TQ, TDC is enabled if != 0 and CES=1 */
#define   CAN_CTRL_FD_SSPOFF		GENMASK(7, 0)

#define CAN_CTRL_INTF			0x14
#define   CAN_CTRL_AIF			BIT(0)	/* Abort Interrupt Flag */
#define   CAN_CTRL_EIF			BIT(1)	/* Error Interrupt Flag */
#define   CAN_CTRL_TPIF			BIT(3)	/* Transmission Primary Interrupt Flag */
#define   CAN_CTRL_ROIF			BIT(6)	/* RB Overflow Interrupt Flag */
#define   CAN_CTRL_RIF			BIT(7)	/* Receive Interrupt Flag */
#define   CAN_CTRL_BEIF			BIT(8)	/* Bus Error Interrupt Flag */
#define   CAN_CTRL_ALIF			BIT(9)	/* Arbitration Lost Interrupt Flag */
#define   CAN_CTRL_EPIF			BIT(10)	/* Error Passive Interrupt Flag */
#define   CAN_CTRL_EPASS		BIT(30)	/* Error Passive status */
#define   CAN_CTRL_EWARN		BIT(31)	/* Error WARNing limit reached */
/* mask for all interrupt flags */
#define   CAN_CTRL_INTF_MASK		GENMASK(18, 0)

#define CAN_CTRL_INTE			0x18
#define   CAN_CTRL_EIE			BIT(1)	/* Error Interrupt Enable */
#define   CAN_CTRL_TPIE			BIT(3)	/* Transmission Primary Interrupt Enable */
#define   CAN_CTRL_ROIE			BIT(6)	/* RB Overflow Interrupt Enable */
#define   CAN_CTRL_RIE			BIT(7)	/* Receive Interrupt Enable */
#define   CAN_CTRL_BEIE			BIT(8)	/* Bus Error Interrupt Enable */
#define   CAN_CTRL_ALIE			BIT(9)	/* Arbitration Lost Interrupt Enable */
#define   CAN_CTRL_EPIE			BIT(10)	/* Error Passive Interrupt Enable */

#define CAN_CTRL_CFG_STAT		0x28
/* Bus Off: error active / error passive (0) or bus off (1) */
#define   CAN_CTRL_BUSOFF		BIT(0)
/* Loop Back Mode, Internal: disabled (0) or enabled (1) */
#define   CAN_CTRL_LBMI			BIT(5)
/* Loop Back Mode, External: disabled (0) or enabled (1) */
#define   CAN_CTRL_LBME			BIT(6)
#define   CAN_CTRL_RESET		BIT(7)	/* software reset: no reset (0) or reset (1) */

#define CAN_CTRL_TCMD			0x29
#define   CAN_CTRL_TSA			BIT(0)	/* Transmit Secondary Abort: abort if (1) */
/* Transmit Secondary ALL frames: start transmission if (1) */
#define   CAN_CTRL_TSALL		BIT(1)
/* Transmit Secondary ONE frame: start transmission if (1) */
#define   CAN_CTRL_TSONE		BIT(2)
#define   CAN_CTRL_TPA			BIT(3)	/* Transmit Primary Abort: abort if (1) */
/* Transmit Primary Enable: start transmission if (1) */
#define   CAN_CTRL_TPE			BIT(4)
#define   CAN_CTRL_LOM			BIT(6)	/* Listen Only Mode: disabled (0) or enabled (1) */
#define   CAN_CTRL_TBSEL		BIT(7)	/* Transmit Buffer SELect: PTB (0) or STB (1) */

#define CAN_CTRL_RCTRL			0x2b
#define   CAN_CTRL_RSTAT		GENMASK(1, 0)
/* Receive buffer RELease: set RB slot as released if (1) */
#define   CAN_CTRL_RREL			BIT(4)
#define   CAN_CTRL_ROM			BIT(6)
/* Self-ACKnowledge: no self-ACK (0) or self-ACK if LBME=1 (1) */
#define   CAN_CTRL_SACK			BIT(7)

#define CAN_CTRL_EALCAP			0x2d
#define   CAN_CTRL_ALC			GENMASK(4, 0)	/* Arbitration Lost Capture */
#define   CAN_CTRL_KOER			GENMASK(7, 5)	/* Kind Of ERror (error code) */
#define   KOER_BIT_ERROR		1
#define   KOER_FORM_ERROR		2
#define   KOER_STUFF_ERROR		3
#define   KOER_ACK_ERROR		4
#define   KOER_CRC_ERROR		5

#define CAN_CTRL_RECNT			0x2e

#define CAN_CTRL_TECNT			0x2f

#define CAN_CTRL_RBUF_IDENTIFIER	0x70
#define   CAN_CTRL_ID			GENMASK(28, 0)	/* LLC frame: IDentifier */

#define CAN_CTRL_RBUF_FORMAT		0x74
#define   CAN_CTRL_DLC			GENMASK(10, 0)	/* LLC frame: Data Length Code */
#define   CAN_CTRL_IDE			BIT(16)	/* LLC frame: IDentifier Extension */
#define   CAN_CTRL_FDF			BIT(17)	/* LLC frame: FD frame Format */
#define   CAN_CTRL_BRS			BIT(18)	/* LLC frame: Bit Rate Switching */
#define   CAN_CTRL_XLF			BIT(19)	/* LLC frame: XL frame Format */
#define   CAN_CTRL_RMF			BIT(20)	/* LLC frame: Remote Frame */
#define   CAN_CTRL_ESI			BIT(27)	/* LLC frame: Error State Indicator */

#define CAN_CTRL_RBUF_PAYLOAD(n)	(0x80 + (n) * 4)

#define CAN_CTRL_TBUF_IDENTIFIER	0x890

#define CAN_CTRL_TBUF_FORMAT		0x894
/* DLC, IDE, FDF, BRS, RMF: same layout as RBUF_FORMAT */

#define CAN_CTRL_TBUF_TYPE		0x898

#define CAN_CTRL_TBUF_PAYLOAD(n)	(0x8a0 + (n) * 4)

/*
 * JHB100 system controller: control register 0 of a CAN controller, its offset
 * comes with the starfive,syscon phandle
 */
#define JHB100_CAN_CTRL0_FD_ENABLE	BIT(0)	/* can_fd_enable input */

enum ipms_can_bittiming_type {
	IPMS_CAN_BITTIMING_AC, /* arbitration phase and classic CAN */
	IPMS_CAN_BITTIMING_FD, /* CAN FD data phase */
};

/*
 * JHB100 workaround: the RB RAM is too small
 *
 * On the JHB100 the RAM of the receive buffer only holds 14 frames, while the
 * RB slot pointer still counts 16 slots before it wraps. The 15th and the
 * 16th frame received since the pointer was at its start are read back as
 * garbage, and the controller does not flag them in any way.
 *
 * Reset(CFG_STAT.RESET) the slot pointer before the RB slot has written
 * through frame 15 . So the RX poll counts the slots it has released since
 * the pointer was at its start, never reads more of them than the RAM holds,
 * and resets the controller to rewind the pointer, see ipms_can_rb_rewind().
 *
 * The rewind is put off until at most IPMS_CAN_RB_REWIND_MARGIN slots are left,
 * to reduce the number of rewinds.
 */
#define IPMS_CAN_RB_REWIND_MARGIN	4

struct ipms_can_priv;

/**
 * struct ipms_can_devtype - properties of an integration of the IP core
 * @rb_rewind_slots: number of frames the RB RAM holds if the RB pointer has to
 *	be rewound by a reset before more slots are used (JHB100 workaround), 0
 *	if the RB needs no rewind
 * @init: looks up what the integration needs on top of the IP core, called
 *	once from probe, optional
 * @set_fd_mode: drives the can_fd_enable input of the IP core, optional. It is
 *	only called with RESET=1, as the input must not change otherwise.
 */
struct ipms_can_devtype {
	int rb_rewind_slots;
	int (*init)(struct ipms_can_priv *private);
	int (*set_fd_mode)(struct ipms_can_priv *private, bool enable);
};

struct ipms_can_priv {
	struct can_priv can;
	struct napi_struct napi;
	struct device *dev;
	const struct ipms_can_devtype *devtype;
	struct regmap *syscon;
	u32 syscon_reg;
	void __iomem *base;
	/*
	 * serializes PTB access between xmit, TPIF handling and RB rewind, and
	 * the updates of INTE by the ISR, the RX poll and the restart. The RX
	 * poll also holds it while it reads the RB.
	 */
	spinlock_t tx_lock;
	bool tx_busy; /* a frame is loaded in the PTB, protected by tx_lock */
	/*
	 * the RB rewind waits for the frame in the PTB to be sent or aborted,
	 * the queue stays stopped meanwhile, protected by tx_lock
	 */
	bool rewind_wait;
	/*
	 * RB slots released since the RB pointer was at its start, counted
	 * by the RX poll and cleared when the controller is started or reset
	 */
	int rb_slots;
	/*
	 * serializes the bus state handling between the ISR, the RX poll (after
	 * an RB rewind) and the restart, taken before tx_lock if both are
	 * needed
	 */
	spinlock_t state_lock;
	/* serializes napi_disable() between ndo_stop and do_set_mode */
	struct mutex napi_lock;
};

#define DRIVER_NAME "ipms_can"

static void ipms_can_update_bits8(void __iomem *can, u32 reg, u8 mask, u8 val)
{
	u8 tmp = readb(can + reg);

	tmp = (tmp & ~mask) | (val & mask);
	writeb(tmp, can + reg);
}

/*
 * CFG_STAT.BUSOFF reads as status, but writing 1 to it resets the error
 * counters and forces the node out of bus off. So never write back the value
 * that was read.
 */
static void ipms_can_cfg_stat_update(void __iomem *can, u8 mask, u8 val)
{
	u8 tmp = readb(can + CAN_CTRL_CFG_STAT);

	tmp = (tmp & ~(mask | CAN_CTRL_BUSOFF)) | (val & mask);
	writeb(tmp, can + CAN_CTRL_CFG_STAT);
}

static void ipms_can_update_bits32(void __iomem *can, u32 reg, u32 mask, u32 val)
{
	u32 tmp = readl(can + reg);

	tmp = (tmp & ~mask) | (val & mask);
	writel(tmp, can + reg);
}

#define IPMS_CAN_WORD_SIZE (4u) /* CAN word access size in bytes */
#define IPMS_CAN_IDE_SHIFT (18u) /* CAN ID shift between extended and basic ID */

/*
 * The payload registers hold the first data byte in bits 7:0, which is the
 * byte order of a little endian word whatever the endianness of the CPU is.
 */
static void ipms_can_tbuf_payload(void __iomem *can, const u8 *data, u32 len)
{
	/* the DLC may cover more bytes than len, don't send stale TBUF data */
	u32 dlc_len = can_fd_dlc2len(can_fd_len2dlc(len));

	for (u32 ofs = 0; ofs < dlc_len; ofs += IPMS_CAN_WORD_SIZE) {
		__le32 word = 0;

		if (ofs < len)
			memcpy(&word, data + ofs, min(len - ofs, IPMS_CAN_WORD_SIZE));

		writel(le32_to_cpu(word),
		       can + CAN_CTRL_TBUF_PAYLOAD(ofs / IPMS_CAN_WORD_SIZE));
	}
}

static void ipms_can_rbuf_payload(void __iomem *can, u8 *data, u32 len)
{
	for (u32 ofs = 0; ofs < len; ofs += IPMS_CAN_WORD_SIZE) {
		__le32 word;

		word = cpu_to_le32(readl(can +
					 CAN_CTRL_RBUF_PAYLOAD(ofs / IPMS_CAN_WORD_SIZE)));
		memcpy(data + ofs, &word, min(len - ofs, IPMS_CAN_WORD_SIZE));
	}
}

/*
 * Set or release RESET. Setting it always returns 0, the release returns
 * -ETIMEDOUT if RESET does not read back 0 in time.
 */
static int ipms_can_reset(void __iomem *can, bool active)
{
	u8 val;

	ipms_can_cfg_stat_update(can, CAN_CTRL_RESET,
				 active ? CAN_CTRL_RESET : 0);
	if (active)
		return 0;

	/*
	 * The release of RESET has to cross into the CAN clock domain, RESET
	 * stays active until it reads back 0. TPE and LBME are held clear as
	 * long as it does, so setting them right away would be lost.
	 */
	return readb_poll_timeout_atomic(can + CAN_CTRL_CFG_STAT, val,
					 !(val & CAN_CTRL_RESET), 1, 100);
}

static void ipms_can_tbuf_id_write(void __iomem *can, canid_t can_id, u32 *tbuf_format)
{
	u32 id;

	if (can_id & CAN_EFF_FLAG) {
		id = can_id & CAN_EFF_MASK;
		*tbuf_format |= CAN_CTRL_IDE;
	} else {
		id = (can_id & CAN_SFF_MASK) << IPMS_CAN_IDE_SHIFT;
	}

	writel(FIELD_PREP(CAN_CTRL_ID, id), can + CAN_CTRL_TBUF_IDENTIFIER);
}

static void ipms_can_transmit(void __iomem *can, const struct sk_buff *skb)
{
	/* can_id, len and data are at the same place in struct can_frame */
	const struct canfd_frame *cf = (const struct canfd_frame *)skb->data;
	u32 tbuf_format = FIELD_PREP(CAN_CTRL_DLC, can_fd_len2dlc(cf->len));

	ipms_can_tbuf_id_write(can, cf->can_id, &tbuf_format);

	if (can_is_canfd_skb(skb)) {
		tbuf_format |= CAN_CTRL_FDF;
		if (cf->flags & CANFD_BRS)
			tbuf_format |= CAN_CTRL_BRS;
	} else if (cf->can_id & CAN_RTR_FLAG) {
		tbuf_format |= CAN_CTRL_RMF;
	}

	writel(tbuf_format, can + CAN_CTRL_TBUF_FORMAT);
	writel(0, can + CAN_CTRL_TBUF_TYPE); /* only used for CAN XL */

	ipms_can_tbuf_payload(can, cf->data, cf->len);
}

/* CAN_CTRLMODE_LOOPBACK uses the external loopback mode */
static void ipms_can_loopback_set(void __iomem *can)
{
	ipms_can_cfg_stat_update(can, CAN_CTRL_LBMI | CAN_CTRL_LBME, CAN_CTRL_LBME);
	/* keep ROM and RBALL, never write RREL back as it releases an RB slot */
	ipms_can_update_bits8(can, CAN_CTRL_RCTRL, CAN_CTRL_SACK | CAN_CTRL_RREL,
			      CAN_CTRL_SACK);
}

static void ipms_can_interrupt_enable(void __iomem *can, u32 mask)
{
	ipms_can_update_bits32(can, CAN_CTRL_INTE, mask, mask);
}

static void ipms_can_interrupt_disable(void __iomem *can, u32 mask)
{
	ipms_can_update_bits32(can, CAN_CTRL_INTE, mask, 0);
}

static canid_t ipms_can_rbuf_id_read(void __iomem *can, u32 format)
{
	u32 id = FIELD_GET(CAN_CTRL_ID, readl(can + CAN_CTRL_RBUF_IDENTIFIER));

	if (format & CAN_CTRL_IDE)
		return (id & CAN_EFF_MASK) | CAN_EFF_FLAG;

	return (id >> IPMS_CAN_IDE_SHIFT) & CAN_SFF_MASK;
}

/*
 * Read the frame in the current RB slot, format is its RBUF_FORMAT. The caller
 * has checked that the RB is not empty.
 */
static void ipms_can_receive_data(void __iomem *can, struct can_frame *cf,
				  u32 format)
{
	cf->can_id = ipms_can_rbuf_id_read(can, format);
	cf->len = can_cc_dlc2len(FIELD_GET(CAN_CTRL_DLC, format));

	if (format & CAN_CTRL_RMF)
		cf->can_id |= CAN_RTR_FLAG;
	else
		ipms_can_rbuf_payload(can, cf->data, cf->len);
}

/* as ipms_can_receive_data(), for a CAN FD frame */
static void ipms_can_fd_receive_data(void __iomem *can, struct canfd_frame *cf,
				     u32 format)
{
	cf->can_id = ipms_can_rbuf_id_read(can, format);
	cf->len = can_fd_dlc2len(FIELD_GET(CAN_CTRL_DLC, format));

	if (format & CAN_CTRL_BRS)
		cf->flags |= CANFD_BRS;

	if (format & CAN_CTRL_ESI)
		cf->flags |= CANFD_ESI;

	ipms_can_rbuf_payload(can, cf->data, cf->len);
}

static void ipms_can_bittiming_set(void __iomem *can, enum ipms_can_bittiming_type type,
				   const struct can_bittiming *bt)
{
	u32 seg1, seg2, sjw;

	seg1 = bt->phase_seg1 + bt->prop_seg - 1;
	seg2 = bt->phase_seg2 - 1;
	sjw = bt->sjw - 1;

	if (type == IPMS_CAN_BITTIMING_AC) {
		writel(FIELD_PREP(CAN_CTRL_AC_SEG_1, seg1) |
		       FIELD_PREP(CAN_CTRL_AC_SEG_2, seg2) |
		       FIELD_PREP(CAN_CTRL_AC_SJW, sjw),
		       can + CAN_CTRL_AC_TIME);
		writeb(FIELD_PREP(CAN_CTRL_PRESC_MASK, bt->brp - 1),
		       can + CAN_CTRL_PRESC);
	} else {
		writel(FIELD_PREP(CAN_CTRL_FD_SEG_1, seg1) |
		       FIELD_PREP(CAN_CTRL_FD_SEG_2, seg2) |
		       FIELD_PREP(CAN_CTRL_FD_SJW, sjw),
		       can + CAN_CTRL_FD_TIME);
	}
}

static void ipms_can_initialize_inte(struct ipms_can_priv *private)
{
	u32 inte = CAN_CTRL_EIE | CAN_CTRL_TPIE | CAN_CTRL_ROIE |
		   CAN_CTRL_RIE | CAN_CTRL_EPIE | CAN_CTRL_ALIE;

	if (private->can.ctrlmode & CAN_CTRLMODE_BERR_REPORTING)
		inte |= CAN_CTRL_BEIE;

	writel(inte, private->base + CAN_CTRL_INTE);
}

static void ipms_can_set_tdc(struct ipms_can_priv *private)
{
	const struct can_bittiming *dbt = &private->can.fd.data_bittiming;
	u32 sspoff = 0;

	if ((private->can.ctrlmode & CAN_CTRLMODE_FD) &&
	    can_fd_tdc_is_enabled(&private->can)) {
		/*
		 * tdco is given in clock periods but FD_SSPOFF in TQ. Round
		 * up so that the SSP is not placed before the requested
		 * position.
		 */
		sspoff = DIV_ROUND_UP(private->can.fd.tdc.tdco, dbt->brp);
	}

	writeb(FIELD_PREP(CAN_CTRL_FD_SSPOFF, sspoff),
	       private->base + CAN_CTRL_FD_TDC);

	/*
	 * Error signaling is always enabled, and TDC is only active if CES=1.
	 * CES is not affected by RESET.
	 */
	ipms_can_update_bits8(private->base, CAN_CTRL_NODECFG, CAN_CTRL_CES,
			      CAN_CTRL_CES);
}

static void ipms_can_set_protocol_bittime(struct ipms_can_priv *private, struct can_bittiming *bt,
					  struct can_bittiming *dbt)
{
	dev_dbg(private->dev, "AC: prop_seg: %u, pha_seg1: %u, pha_seg2: %u, sjw: %u, brp: %u\n",
		bt->prop_seg, bt->phase_seg1, bt->phase_seg2, bt->sjw, bt->brp);
	dev_dbg(private->dev, "FD: prop_seg: %u, pha_seg1: %u, pha_seg2: %u, sjw: %u, brp: %u\n",
		dbt->prop_seg, dbt->phase_seg1, dbt->phase_seg2, dbt->sjw, dbt->brp);

	ipms_can_bittiming_set(private->base, IPMS_CAN_BITTIMING_AC, bt);

	if (private->can.ctrlmode & CAN_CTRLMODE_FD)
		ipms_can_bittiming_set(private->base, IPMS_CAN_BITTIMING_FD, dbt);

	ipms_can_set_tdc(private);
}

/*
 * Set up the controller, called with RESET=1. It enables the interrupts, so
 * state_lock and tx_lock are held to keep the interrupt handler away from
 * what is set up here.
 */
static void ipms_can_chip_start(struct net_device *ndev)
{
	struct ipms_can_priv *private = netdev_priv(ndev);

	lockdep_assert_held(&private->state_lock);
	lockdep_assert_held(&private->tx_lock);

	ipms_can_set_protocol_bittime(private, &private->can.bittiming,
				      &private->can.fd.data_bittiming);

	/*
	 * LOM can't be changed while a transmission is active, which is
	 * guaranteed here as RESET=1. LOM is not affected by RESET, so it
	 * must be cleared explicitly when listen-only mode is off.
	 */
	ipms_can_update_bits8(private->base, CAN_CTRL_TCMD, CAN_CTRL_LOM,
			      (private->can.ctrlmode & CAN_CTRLMODE_LISTENONLY) ?
				CAN_CTRL_LOM : 0);

	/*
	 * Discard new frames when the RB is full instead of overwriting the
	 * oldest one.
	 */
	ipms_can_update_bits8(private->base, CAN_CTRL_RCTRL,
			      CAN_CTRL_ROM | CAN_CTRL_RREL, CAN_CTRL_ROM);

	private->tx_busy = false;
	private->rewind_wait = false;
	private->rb_slots = 0;

	/*
	 * BUSOFF is not affected by RESET. Writing 1 to it resets the error
	 * counters and takes the node out of bus off.
	 */
	ipms_can_update_bits8(private->base, CAN_CTRL_CFG_STAT,
			      CAN_CTRL_BUSOFF, CAN_CTRL_BUSOFF);

	/* the start state */
	private->can.state = CAN_STATE_ERROR_ACTIVE;

	/* interrupts enable */
	ipms_can_initialize_inte(private);
	ipms_can_cfg_stat_update(private->base,
				 CAN_CTRL_LBME | CAN_CTRL_LBMI, 0);
}

static int ipms_can_set_mode(struct net_device *ndev, enum can_mode mode)
{
	struct ipms_can_priv *private = netdev_priv(ndev);
	unsigned long flags;
	int ret;

	if (mode != CAN_MODE_START)
		return -EOPNOTSUPP;

	/* RESET empties the RB, keep the RX poll from reading it meanwhile */
	mutex_lock(&private->napi_lock);
	if (!netif_running(ndev)) {
		mutex_unlock(&private->napi_lock);
		return -ENETDOWN;
	}
	napi_disable(&private->napi);

	/*
	 * state_lock keeps the interrupt handler from evaluating the bus state
	 * while it is set up again, tx_lock keeps the TPIF handling and new
	 * frames out of the way.
	 */
	spin_lock_irqsave(&private->state_lock, flags);
	spin_lock(&private->tx_lock);
	ipms_can_reset(private->base, true);
	ipms_can_chip_start(ndev);
	spin_unlock(&private->tx_lock);
	spin_unlock_irqrestore(&private->state_lock, flags);

	/*
	 * No frame is received while RESET=1. So enable NAPI before RESET is
	 * released: the interrupt handler does not schedule the RX poll while
	 * NAPI is disabled, and a frame received meanwhile would stay in the
	 * RB until the next one arrives.
	 */
	napi_enable(&private->napi);

	/* as in ipms_can_open(), the RB rewind may run from now on */
	spin_lock_irqsave(&private->tx_lock, flags);
	ret = ipms_can_reset(private->base, false);

	if (!ret && (private->can.ctrlmode & CAN_CTRLMODE_LOOPBACK))
		ipms_can_loopback_set(private->base);

	spin_unlock_irqrestore(&private->tx_lock, flags);
	mutex_unlock(&private->napi_lock);

	if (ret)
		return ret;

	netif_wake_queue(ndev);

	return 0;
}

static const struct can_bittiming_const ipms_can_bittiming_const = {
	.name = DRIVER_NAME, /* Name of the CAN controller hardware */
	.tseg1_min = 2, /* Time segment 1 = prop_seg + phase_seg1 */
	.tseg1_max = 512, /* AC_SEG_1 (9 bit) = tseg1 - 1 */
	.tseg2_min = 1, /* Time segment 2 = phase_seg2 */
	.tseg2_max = 128, /* AC_SEG_2 (7 bit) = tseg2 - 1 */
	.sjw_max = 128, /* AC_SJW (7 bit) = sjw - 1 */
	.brp_min = 2, /* Bit-rate prescaler */
	.brp_max = 2,
	.brp_inc = 1,
};

static const struct can_bittiming_const ipms_can_data_bittiming_const = {
	.name = DRIVER_NAME, /* Name of the CAN controller hardware */
	.tseg1_min = 2, /* Time segment 1 = prop_seg + phase_seg1 */
	.tseg1_max = 256, /* FD_SEG_1 (8 bit) = tseg1 - 1 */
	.tseg2_min = 1, /* Time segment 2 = phase_seg2 */
	.tseg2_max = 128, /* FD_SEG_2 (7 bit) = tseg2 - 1 */
	.sjw_max = 128, /* FD_SJW (7 bit) = sjw - 1 */
	.brp_min = 2, /* Bit-rate prescaler */
	.brp_max = 2,
	.brp_inc = 1,
};

static const struct can_tdc_const ipms_can_tdc_const = {
	.tdcv_min = 0,
	.tdcv_max = 0, /* manual mode not supported, TDCV is always measured */
	.tdco_min = 1, /* FD_SSPOFF = 0 disables TDC */
	/*
	 * tdco is in clock periods while FD_SSPOFF (8 bit) is in TQ, so 255
	 * clock periods always fit into FD_SSPOFF whatever the prescaler is.
	 */
	.tdco_max = 255,
	.tdcf_min = 0, /* filter window not supported */
	.tdcf_max = 0,
};

/*
 * The RB is read with tx_lock held, so a received frame is only queued here.
 * The RX poll passes it to the stack once it has released tx_lock.
 */
static void ipms_can_queue_skb(struct sk_buff_head *rxq, struct sk_buff *skb,
			       struct net_device_stats *stats, u16 len)
{
	__skb_queue_tail(rxq, skb);
	stats->rx_bytes += len;
	stats->rx_packets++;
}

static void ipms_can_rx(struct net_device *ndev, struct sk_buff_head *rxq,
			u32 format)
{
	struct ipms_can_priv *private = netdev_priv(ndev);
	struct net_device_stats *stats = &ndev->stats;
	struct can_frame *cf;
	struct sk_buff *skb;

	skb = alloc_can_skb(ndev, &cf);
	if (!skb) {
		stats->rx_dropped++;
		return;
	}

	ipms_can_receive_data(private->base, cf, format);
	ipms_can_queue_skb(rxq, skb, stats,
			   (cf->can_id & CAN_RTR_FLAG) ? 0 : cf->len);
}

static void ipms_can_fd_rx(struct net_device *ndev, struct sk_buff_head *rxq,
			   u32 format)
{
	struct ipms_can_priv *private = netdev_priv(ndev);
	struct net_device_stats *stats = &ndev->stats;
	struct canfd_frame *cf;
	struct sk_buff *skb;

	skb = alloc_canfd_skb(ndev, &cf);
	if (!skb) {
		stats->rx_dropped++;
		return;
	}

	ipms_can_fd_receive_data(private->base, cf, format);
	ipms_can_queue_skb(rxq, skb, stats, cf->len);
}

/* report received frames lost because the RB overflowed */
static void ipms_can_rx_overflow(struct net_device *ndev)
{
	struct can_frame *cf;
	struct sk_buff *skb;

	ndev->stats.rx_over_errors++;
	ndev->stats.rx_errors++;

	skb = alloc_can_err_skb(ndev, &cf);
	if (!skb)
		return;

	cf->can_id |= CAN_ERR_CRTL;
	cf->data[1] = CAN_ERR_CRTL_RX_OVERFLOW;
	netif_rx(skb);
}

/* ealcap is the value of EALCAP that was read along with ALIF */
static void ipms_can_handle_arb_lost(struct net_device *ndev, u8 ealcap)
{
	struct ipms_can_priv *private = netdev_priv(ndev);
	struct can_frame *cf;
	struct sk_buff *skb;
	u8 alc;

	alc = FIELD_GET(CAN_CTRL_ALC, ealcap);

	private->can.can_stats.arbitration_lost++;

	skb = alloc_can_err_skb(ndev, &cf);
	if (unlikely(!skb))
		return;

	cf->can_id |= CAN_ERR_LOSTARB;
	cf->data[0] = alc;
	netif_rx(skb);
}

/* complete the frame in the PTB, called with tx_lock held */
static void ipms_can_tx_done(struct net_device *ndev)
{
	struct ipms_can_priv *private = netdev_priv(ndev);

	lockdep_assert_held(&private->tx_lock);

	if (!private->tx_busy)
		return;

	private->tx_busy = false;
	ndev->stats.tx_bytes += can_get_echo_skb(ndev, 0, NULL);
	ndev->stats.tx_packets++;
	/* an RB rewind which waits for this frame wakes the queue itself */
	if (!private->rewind_wait)
		netif_wake_queue(ndev);
}

/* abort the PTB frame, keep STBY / LOM / TBSEL, TPE can only be cleared by TPA */
static void ipms_can_ptb_abort(void __iomem *can)
{
	u8 tcmd = readb(can + CAN_CTRL_TCMD);

	tcmd &= ~(CAN_CTRL_TPE | CAN_CTRL_TPA | CAN_CTRL_TSONE |
		  CAN_CTRL_TSALL | CAN_CTRL_TSA);
	writeb(tcmd | CAN_CTRL_TPA, can + CAN_CTRL_TCMD);
}

static int ipms_can_get_berr_counter(const struct net_device *ndev,
				     struct can_berr_counter *bec)
{
	struct ipms_can_priv *private = netdev_priv(ndev);

	bec->rxerr = readb(private->base + CAN_CTRL_RECNT);

	/*
	 * TECNT rolls over when the node enters bus off and may then hold a
	 * small value, so report a TEC above 255 instead.
	 */
	if (readb(private->base + CAN_CTRL_CFG_STAT) & CAN_CTRL_BUSOFF)
		bec->txerr = 256;
	else
		bec->txerr = readb(private->base + CAN_CTRL_TECNT);

	return 0;
}

static void ipms_can_bus_off_stop(struct net_device *ndev)
{
	struct ipms_can_priv *private = netdev_priv(ndev);

	spin_lock(&private->tx_lock);

	/*
	 * TPE can't be set while RESET is active, so a frame loaded from now on
	 * would never be sent. ipms_can_set_mode() wakes the queue once RESET
	 * is released.
	 */
	netif_stop_queue(ndev);

	if (private->tx_busy) {
		ipms_can_ptb_abort(private->base);
		private->tx_busy = false;
		can_free_echo_skb(ndev, 0, NULL);
		ndev->stats.tx_dropped++;
	}

	ipms_can_reset(private->base, true);
	private->rb_slots = 0;

	spin_unlock(&private->tx_lock);
}

static void ipms_can_handle_state_change(struct net_device *ndev,
					 enum can_state new_state)
{
	enum can_state tx_state, rx_state;
	struct can_berr_counter bec;
	struct can_frame *cf;
	struct sk_buff *skb;

	ipms_can_get_berr_counter(ndev, &bec);

	tx_state = bec.txerr >= bec.rxerr ? new_state : CAN_STATE_ERROR_ACTIVE;
	rx_state = bec.txerr <= bec.rxerr ? new_state : CAN_STATE_ERROR_ACTIVE;

	skb = alloc_can_err_skb(ndev, &cf);
	can_change_state(ndev, cf, tx_state, rx_state);

	if (new_state == CAN_STATE_BUS_OFF) {
		ipms_can_bus_off_stop(ndev);
		can_bus_off(ndev);
	}

	if (unlikely(!skb))
		return;

	if (new_state != CAN_STATE_BUS_OFF) {
		cf->can_id |= CAN_ERR_CNT;
		cf->data[6] = bec.txerr;
		cf->data[7] = bec.rxerr;
	}

	netif_rx(skb);
}

static void ipms_can_handle_state_errors(struct net_device *ndev)
{
	struct ipms_can_priv *private = netdev_priv(ndev);
	enum can_state new_state;
	u32 intf;

	lockdep_assert_held(&private->state_lock);

	/* bus off is only left by a restart, whatever the controller reports */
	if (private->can.state == CAN_STATE_BUS_OFF)
		return;

	intf = readl(private->base + CAN_CTRL_INTF);

	if (readb(private->base + CAN_CTRL_CFG_STAT) & CAN_CTRL_BUSOFF)
		new_state = CAN_STATE_BUS_OFF;
	else if (intf & CAN_CTRL_EPASS)
		new_state = CAN_STATE_ERROR_PASSIVE;
	else if (intf & CAN_CTRL_EWARN)
		new_state = CAN_STATE_ERROR_WARNING;
	else
		new_state = CAN_STATE_ERROR_ACTIVE;

	if (new_state != private->can.state)
		ipms_can_handle_state_change(ndev, new_state);
}

/* ealcap is the value of EALCAP that was read along with BEIF */
static void ipms_can_handle_bus_error(struct net_device *ndev, u8 ealcap)
{
	struct ipms_can_priv *private = netdev_priv(ndev);
	struct net_device_stats *stats = &ndev->stats;
	struct can_frame *cf;
	struct sk_buff *skb;
	u8 koer;

	koer = FIELD_GET(CAN_CTRL_KOER, ealcap);

	private->can.can_stats.bus_error++;

	skb = alloc_can_err_skb(ndev, &cf);
	if (likely(skb))
		cf->can_id |= CAN_ERR_PROT | CAN_ERR_BUSERROR;

	switch (koer) {
	case KOER_BIT_ERROR:
		stats->tx_errors++;
		if (likely(skb))
			cf->data[2] |= CAN_ERR_PROT_BIT;
		break;
	case KOER_FORM_ERROR:
		stats->rx_errors++;
		if (likely(skb))
			cf->data[2] |= CAN_ERR_PROT_FORM;
		break;
	case KOER_STUFF_ERROR:
		stats->rx_errors++;
		if (likely(skb))
			cf->data[2] |= CAN_ERR_PROT_STUFF;
		break;
	case KOER_ACK_ERROR:
		stats->tx_errors++;
		if (likely(skb)) {
			cf->can_id |= CAN_ERR_ACK;
			cf->data[3] = CAN_ERR_PROT_LOC_ACK;
		}
		break;
	case KOER_CRC_ERROR:
		stats->rx_errors++;
		if (likely(skb))
			cf->data[3] = CAN_ERR_PROT_LOC_CRC_SEQ;
		break;
	default:
		netdev_dbg(ndev, "unknown bus error, KOER = %u\n", koer);
		if (likely(skb))
			cf->data[2] |= CAN_ERR_PROT_UNSPEC;
		break;
	}

	if (unlikely(!skb))
		return;

	netif_rx(skb);
}

/*
 * The RB rewind must not be done while a frame is requested from the PTB
 * (TPE): its RESET would cut a frame which is being sent, and take the TPIF
 * of a frame which is completed right before it.
 *
 * So abort the frame and put the rewind off. TPA does not cut a frame either:
 * a frame which is on the bus, or which still wins the arbitration, is sent
 * and raises TPIF, any other is withdrawn and raises AIF. TPE is clear in both
 * cases, and the interrupt handler runs the RX poll again.
 *
 * Called with tx_lock held. Returns true if the rewind can be done.
 */
static bool ipms_can_ptb_settle(struct net_device *ndev)
{
	struct ipms_can_priv *private = netdev_priv(ndev);

	if (private->tx_busy &&
	    (readb(private->base + CAN_CTRL_TCMD) & CAN_CTRL_TPE)) {
		ipms_can_ptb_abort(private->base);
		private->rewind_wait = true;
		return false;
	}

	/* ipms_can_tx_done() has left the queue stopped for the rewind */
	if (private->rewind_wait && !private->tx_busy)
		netif_wake_queue(ndev);
	private->rewind_wait = false;

	return true;
}

/*
 * Rewind the RB pointer with a reset of the controller, see the JHB100
 * workaround above.
 *
 * The RB rewind (RESET=1) also clears TPE and TPIF, but the frame data in the
 * PTB is kept. It is only done once ipms_can_ptb_settle() has found no frame
 * requested from the PTB, so it can't cut a frame which this node is sending.
 * A frame which has been aborted for the rewind is requested again after it.
 *
 * Called with tx_lock held. Returns true if the bus state has to be evaluated
 * once tx_lock is released, see ipms_can_rx_poll().
 */
static bool ipms_can_rb_rewind(struct net_device *ndev)
{
	struct ipms_can_priv *private = netdev_priv(ndev);
	bool resend = false;
	u8 ealcap = 0;
	u32 pending;
	int err;

	/*
	 * TPE is clear, see ipms_can_ptb_settle(). Only TPIF tells that the
	 * frame in the PTB has been sent, its interrupt is still pending then.
	 * Otherwise the frame has been aborted and has to be requested again.
	 */
	if (private->tx_busy) {
		if (readl(private->base + CAN_CTRL_INTF) & CAN_CTRL_TPIF)
			ipms_can_tx_done(ndev);
		else
			resend = true;
	}

	/*
	 * RESET also clears EPIF, BEIF, KOER, ALIF and ALC.
	 * An interrupt handler which has not read INTF yet is kept waiting for
	 * tx_lock meanwhile and does not see these flags afterwards, so the
	 * events would be lost. Report the bus error and the lost
	 * arbitration while KOER and ALC are still valid. The bus state is
	 * left to the caller: EPASS, EWARN and BUSOFF are not affected by
	 * RESET, so it can still be evaluated after the rewind.
	 * An interrupt handler which has already read the flags has read KOER
	 * and ALC along with them, with tx_lock held.
	 */
	pending = readl(private->base + CAN_CTRL_INTF) &
		  (CAN_CTRL_EPIF | CAN_CTRL_BEIF | CAN_CTRL_ALIF);

	if (pending & (CAN_CTRL_BEIF | CAN_CTRL_ALIF))
		ealcap = readb(private->base + CAN_CTRL_EALCAP);

	if ((pending & CAN_CTRL_BEIF) &&
	    (private->can.ctrlmode & CAN_CTRLMODE_BERR_REPORTING))
		ipms_can_handle_bus_error(ndev, ealcap);

	if (pending & CAN_CTRL_ALIF)
		ipms_can_handle_arb_lost(ndev, ealcap);

	private->rb_slots = 0;
	ipms_can_reset(private->base, true);
	err = ipms_can_reset(private->base, false);
	if (err) {
		/*
		 * TPE and LBME can't be set while RESET is active. So the
		 * loopback mode is not restored, and a frame in the PTB can't
		 * be requested again. Drop it, as nothing would complete it
		 * and the queue would stay stopped.
		 */
		if (net_ratelimit())
			netdev_err(ndev, "Failed to release RESET after the RB rewind\n");

		if (resend) {
			private->tx_busy = false;
			can_free_echo_skb(ndev, 0, NULL);
			ndev->stats.tx_dropped++;
			netif_wake_queue(ndev);
		}

		return pending & CAN_CTRL_EPIF;
	}

	/* Restore loopback mode if enabled */
	if (private->can.ctrlmode & CAN_CTRLMODE_LOOPBACK)
		ipms_can_loopback_set(private->base);

	if (resend)
		ipms_can_update_bits8(private->base, CAN_CTRL_TCMD,
				      CAN_CTRL_TPE, CAN_CTRL_TPE);

	return pending & CAN_CTRL_EPIF;
}

static bool ipms_can_rb_empty(struct ipms_can_priv *private)
{
	return !FIELD_GET(CAN_CTRL_RSTAT, readb(private->base + CAN_CTRL_RCTRL));
}

/*
 * Read the frame in the current RB slot, queue it to rxq and release the slot.
 * The slot is also released if the frame is dropped.
 */
static void ipms_can_rx_slot(struct net_device *ndev, struct sk_buff_head *rxq)
{
	struct ipms_can_priv *private = netdev_priv(ndev);
	u32 format = readl(private->base + CAN_CTRL_RBUF_FORMAT);

	if (format & CAN_CTRL_XLF) {
		/* CAN XL frames are not supported, drop them */
		ndev->stats.rx_dropped++;
		netdev_dbg(ndev, "RX: CAN XL frame dropped\n");
	} else if (format & CAN_CTRL_FDF) {
		ipms_can_fd_rx(ndev, rxq, format);
	} else {
		ipms_can_rx(ndev, rxq, format);
	}

	ipms_can_update_bits8(private->base, CAN_CTRL_RCTRL,
			      CAN_CTRL_RREL, CAN_CTRL_RREL);
}

static int ipms_can_rx_poll(struct napi_struct *napi, int budget)
{
	struct net_device *ndev = napi->dev;
	struct ipms_can_priv *private = netdev_priv(ndev);
	int rewind_slots = private->devtype->rb_rewind_slots;
	bool state_check = false;
	struct sk_buff_head rxq;
	struct sk_buff *skb;
	unsigned long flags;
	int quota = budget;
	int slots = 0;

	__skb_queue_head_init(&rxq);

	spin_lock_irqsave(&private->tx_lock, flags);

	/* the slots which are left in the RB RAM until the next rewind */
	if (rewind_slots)
		quota = min(budget, rewind_slots - private->rb_slots);

	while (slots < quota && !ipms_can_rb_empty(private)) {
		ipms_can_rx_slot(ndev, &rxq);
		slots++;
	}
	private->rb_slots += slots;

	/*
	 * Put the rewind off until the RB RAM is nearly used up, and do it
	 * while the RB is empty. Once all slots are used it can't wait any
	 * longer, except for a frame in the PTB.
	 */
	if (rewind_slots &&
	    (private->rb_slots >= rewind_slots ||
	     (private->rb_slots >= rewind_slots - IPMS_CAN_RB_REWIND_MARGIN &&
	      ipms_can_rb_empty(private))) &&
	    ipms_can_ptb_settle(ndev)) {
		/* Frames still in the RB are lost by the rewind below. */
		if (!ipms_can_rb_empty(private))
			ipms_can_rx_overflow(ndev);

		state_check = ipms_can_rb_rewind(ndev);
	}

	spin_unlock_irqrestore(&private->tx_lock, flags);

	while ((skb = __skb_dequeue(&rxq)))
		netif_receive_skb(skb);

	/* napi_disable() only waits for what is done before napi_complete_done() */
	if (state_check) {
		spin_lock_irqsave(&private->state_lock, flags);
		ipms_can_handle_state_errors(ndev);
		spin_unlock_irqrestore(&private->state_lock, flags);
	}

	if (slots < budget && napi_complete_done(napi, slots)) {
		spin_lock_irqsave(&private->tx_lock, flags);
		ipms_can_interrupt_enable(private->base, CAN_CTRL_RIE);
		spin_unlock_irqrestore(&private->tx_lock, flags);
	}

	return slots;
}

static netdev_tx_t ipms_can_start_xmit(struct sk_buff *skb,
				       struct net_device *ndev)
{
	struct ipms_can_priv *private = netdev_priv(ndev);
	unsigned long flags;

	if (can_dev_dropped_skb(ndev, skb))
		return NETDEV_TX_OK;

	spin_lock_irqsave(&private->tx_lock, flags);

	/* bus off may have stopped the queue while tx_lock was waited for */
	if (private->tx_busy || netif_queue_stopped(ndev)) {
		netif_stop_queue(ndev);
		spin_unlock_irqrestore(&private->tx_lock, flags);
		return NETDEV_TX_BUSY;
	}

	/* frames are always transmitted through the PTB */
	ipms_can_update_bits8(private->base, CAN_CTRL_TCMD, CAN_CTRL_TBSEL, 0);

	ipms_can_transmit(private->base, skb);

	netif_stop_queue(ndev);
	can_put_echo_skb(skb, ndev, 0, 0);
	private->tx_busy = true;

	ipms_can_update_bits8(private->base, CAN_CTRL_TCMD, CAN_CTRL_TPE, CAN_CTRL_TPE);

	spin_unlock_irqrestore(&private->tx_lock, flags);

	return NETDEV_TX_OK;
}

static void ipms_can_chip_stop(struct net_device *ndev)
{
	struct ipms_can_priv *private = netdev_priv(ndev);

	writel(0, private->base + CAN_CTRL_INTE);
	ipms_can_reset(private->base, true);
	private->can.state = CAN_STATE_STOPPED;
}

static int ipms_can_stop(struct net_device *ndev)
{
	struct ipms_can_priv *private = netdev_priv(ndev);

	netif_stop_queue(ndev);
	mutex_lock(&private->napi_lock);
	napi_disable(&private->napi);
	mutex_unlock(&private->napi_lock);
	free_irq(ndev->irq, ndev);
	close_candev(ndev);
	ipms_can_chip_stop(ndev);

	return 0;
}

static irqreturn_t ipms_can_interrupt(int irq, void *dev_id)
{
	struct net_device *ndev = dev_id;
	struct ipms_can_priv *private = netdev_priv(ndev);
	u8 ealcap = 0;
	u32 intf;

	/*
	 * The RB rewind checks TPIF with tx_lock held, don't clear it
	 * meanwhile. Its RESET also clears KOER(Kind Of Error) and
	 * ALC(Arbitration Lost Capture), so they are read here
	 * along with the flags they belong to.
	 */
	spin_lock(&private->tx_lock);
	intf = readl(private->base + CAN_CTRL_INTF) & CAN_CTRL_INTF_MASK;
	writel(intf, private->base + CAN_CTRL_INTF);

	if (intf & (CAN_CTRL_BEIF | CAN_CTRL_ALIF))
		ealcap = readb(private->base + CAN_CTRL_EALCAP);

	if (intf & CAN_CTRL_TPIF)
		ipms_can_tx_done(ndev);

	/*
	 * Only clear RIE if this schedules the RX poll, which sets it again.
	 * So RIE can't stay clear if NAPI is disabled, as it is during a
	 * restart and before ipms_can_open() has enabled it.
	 * The RX poll is also run for an RB rewind which waits for the frame
	 * in the PTB. AIF has no enable bit.
	 */
	if (((intf & CAN_CTRL_RIF) ||
	     (private->rewind_wait &&
	      (intf & (CAN_CTRL_TPIF | CAN_CTRL_AIF)))) &&
	    napi_schedule_prep(&private->napi)) {
		ipms_can_interrupt_disable(private->base, CAN_CTRL_RIE);
		__napi_schedule(&private->napi);
	}

	spin_unlock(&private->tx_lock);

	if (!intf)
		return IRQ_NONE;

	if (intf & CAN_CTRL_ROIF)
		ipms_can_rx_overflow(ndev);

	/* handle bus state changes */
	if (intf & (CAN_CTRL_EIF | CAN_CTRL_EPIF)) {
		spin_lock(&private->state_lock);
		ipms_can_handle_state_errors(ndev);
		spin_unlock(&private->state_lock);
	}

	/* handle bus errors, BEIE is only set with berr-reporting */
	if ((intf & CAN_CTRL_BEIF) &&
	    (private->can.ctrlmode & CAN_CTRLMODE_BERR_REPORTING))
		ipms_can_handle_bus_error(ndev, ealcap);

	/* handle lost arbitration */
	if (intf & CAN_CTRL_ALIF)
		ipms_can_handle_arb_lost(ndev, ealcap);

	return IRQ_HANDLED;
}

/*
 * Follow CAN_CTRLMODE_FD with the can_fd_enable input: without it the
 * controller is a classic CAN node which does not accept FD frames.
 */
static int ipms_can_set_fd_mode(struct ipms_can_priv *private)
{
	if (!private->devtype->set_fd_mode)
		return 0;

	return private->devtype->set_fd_mode(private,
					     private->can.ctrlmode & CAN_CTRLMODE_FD);
}

static int ipms_can_open(struct net_device *ndev)
{
	struct ipms_can_priv *private = netdev_priv(ndev);
	unsigned long flags;
	int ret;

	ret = open_candev(ndev);
	if (ret) {
		netdev_err(ndev, "opening can device failed!\n");
		return ret;
	}

	ret = request_irq(ndev->irq, ipms_can_interrupt, 0, ndev->name, ndev);
	if (ret) {
		netdev_err(ndev, "irq allocation for CAN failed\n");
		goto err_close;
	}

	ipms_can_reset(private->base, true);

	ret = ipms_can_set_fd_mode(private);
	if (ret) {
		netdev_err(ndev, "Failed to set CAN FD mode\n");
		goto err_free_irq;
	}

	/* as in ipms_can_set_mode(), the interrupts are enabled from here on */
	spin_lock_irqsave(&private->state_lock, flags);
	spin_lock(&private->tx_lock);
	ipms_can_chip_start(ndev);
	spin_unlock(&private->tx_lock);
	spin_unlock_irqrestore(&private->state_lock, flags);

	napi_enable(&private->napi);

	/*
	 * The RX poll, which runs once frames are received, takes tx_lock to
	 * release RB slots through RCTRL and to toggle RESET for an RB rewind.
	 * Keep it away from the RCTRL and CFG_STAT updates of the loopback
	 * setup. LBME must not be changed while a frame is sent either, so the
	 * queue is only started afterwards.
	 */
	spin_lock_irqsave(&private->tx_lock, flags);
	ret = ipms_can_reset(private->base, false);

	if (!ret && (private->can.ctrlmode & CAN_CTRLMODE_LOOPBACK))
		ipms_can_loopback_set(private->base);

	spin_unlock_irqrestore(&private->tx_lock, flags);

	if (ret) {
		netdev_err(ndev, "Failed to release RESET\n");
		goto err_napi_disable;
	}

	netif_start_queue(ndev);

	return 0;

err_napi_disable:
	napi_disable(&private->napi);
err_free_irq:
	free_irq(ndev->irq, ndev);
	/*
	 * Leave the controller as ipms_can_stop() does. Coming from
	 * err_napi_disable INTE is set, and RESET may still be released later
	 * on. Otherwise this changes nothing: INTE is still clear and RESET=1.
	 */
	ipms_can_chip_stop(ndev);
err_close:
	close_candev(ndev);
	return ret;
}

static int ipms_can_jhb100_set_fd_mode(struct ipms_can_priv *private, bool enable)
{
	return regmap_update_bits(private->syscon, private->syscon_reg,
				  JHB100_CAN_CTRL0_FD_ENABLE,
				  enable ? JHB100_CAN_CTRL0_FD_ENABLE : 0);
}

static int ipms_can_jhb100_init(struct ipms_can_priv *private)
{
	private->syscon =
		syscon_regmap_lookup_by_phandle_args(dev_of_node(private->dev),
						     "starfive,syscon", 1,
						     &private->syscon_reg);
	if (IS_ERR(private->syscon))
		return dev_err_probe(private->dev, PTR_ERR(private->syscon),
				     "syscon regmap lookup failed\n");

	return 0;
}

static const struct net_device_ops ipms_can_netdev_ops = {
	.ndo_open = ipms_can_open,
	.ndo_stop = ipms_can_stop,
	.ndo_start_xmit = ipms_can_start_xmit,
};

static const struct ethtool_ops ipms_can_ethtool_ops = {
	.get_ts_info = ethtool_op_get_ts_info,
};

static void ipms_can_free_candev(void *data)
{
	free_candev(data);
}

static int ipms_can_probe(struct platform_device *pdev)
{
	struct ipms_can_priv *private;
	struct reset_control *reset;
	struct net_device *ndev;
	void __iomem *addr;
	struct clk *clk;
	int ret;

	addr = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(addr))
		return PTR_ERR(addr);

	ndev = alloc_candev(sizeof(struct ipms_can_priv), 1);
	if (!ndev)
		return -ENOMEM;

	ret = devm_add_action_or_reset(&pdev->dev, ipms_can_free_candev, ndev);
	if (ret)
		return ret;

	private = netdev_priv(ndev);

	private->dev = &pdev->dev;
	private->can.bittiming_const = &ipms_can_bittiming_const;
	private->can.fd.data_bittiming_const = &ipms_can_data_bittiming_const;
	private->can.fd.tdc_const = &ipms_can_tdc_const;
	private->base = addr;
	private->can.do_set_mode = ipms_can_set_mode;
	private->can.do_get_berr_counter = ipms_can_get_berr_counter;
	spin_lock_init(&private->tx_lock);
	spin_lock_init(&private->state_lock);
	ret = devm_mutex_init(&pdev->dev, &private->napi_lock);
	if (ret)
		return ret;

	private->can.ctrlmode_supported = CAN_CTRLMODE_LOOPBACK | CAN_CTRLMODE_FD |
					  CAN_CTRLMODE_BERR_REPORTING |
					  CAN_CTRLMODE_LISTENONLY |
					  CAN_CTRLMODE_TDC_AUTO;

	private->devtype = device_get_match_data(&pdev->dev);
	if (!private->devtype)
		return -ENODEV;

	if (private->devtype->init) {
		ret = private->devtype->init(private);
		if (ret)
			return ret;
	}

	clk = devm_clk_get_enabled(&pdev->dev, "can");
	if (IS_ERR(clk))
		return dev_err_probe(&pdev->dev, PTR_ERR(clk),
				     "Failed to get and enable can clock\n");

	private->can.clock.freq = clk_get_rate(clk);

	clk = devm_clk_get_enabled(&pdev->dev, "host");
	if (IS_ERR(clk))
		return dev_err_probe(&pdev->dev, PTR_ERR(clk),
				     "Failed to get and enable host clock\n");

	reset = devm_reset_control_get_exclusive_deasserted(&pdev->dev, NULL);
	if (IS_ERR(reset))
		return dev_err_probe(&pdev->dev, PTR_ERR(reset),
				     "Failed to get and deassert reset\n");

	/*
	 * Whatever state the controller has been left in, hold it in reset
	 * with its interrupts disabled until the interface is opened.
	 */
	ipms_can_chip_stop(ndev);

	ret = platform_get_irq(pdev, 0);
	if (ret < 0)
		return ret;

	ndev->irq = ret;
	ndev->flags |= IFF_ECHO; /* local echo is supported */

	platform_set_drvdata(pdev, ndev);
	SET_NETDEV_DEV(ndev, &pdev->dev);
	ndev->netdev_ops = &ipms_can_netdev_ops;
	ndev->ethtool_ops = &ipms_can_ethtool_ops;

	netif_napi_add(ndev, &private->napi, ipms_can_rx_poll);

	ret = register_candev(ndev);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "Failed to register CAN device\n");

	return 0;
}

static void ipms_can_remove(struct platform_device *pdev)
{
	struct net_device *ndev = platform_get_drvdata(pdev);
	struct ipms_can_priv *private = netdev_priv(ndev);

	unregister_candev(ndev);
	netif_napi_del(&private->napi);
}

static const struct ipms_can_devtype ipms_can_devtype_generic = {
};

static const struct ipms_can_devtype ipms_can_devtype_jhb100 = {
	.rb_rewind_slots = 14,
	.init = ipms_can_jhb100_init,
	.set_fd_mode = ipms_can_jhb100_set_fd_mode,
};

static const struct of_device_id ipms_can_of_match[] = {
	{
		.compatible = "starfive,jhb100-can",
		.data = &ipms_can_devtype_jhb100,
	}, {
		.compatible = "ipms,can",
		.data = &ipms_can_devtype_generic,
	},
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, ipms_can_of_match);

static struct platform_driver ipms_can_driver = {
	.probe = ipms_can_probe,
	.remove = ipms_can_remove,
	.driver = {
		.name = DRIVER_NAME,
		.of_match_table = ipms_can_of_match,
	},
};

module_platform_driver(ipms_can_driver);

MODULE_DESCRIPTION("Fraunhofer IPMS CAN-CTRL driver");
MODULE_AUTHOR("Changhuang Liang <changhuang.liang@starfivetech.com>");
MODULE_AUTHOR("SVT");
MODULE_LICENSE("GPL");
