// SPDX-License-Identifier: GPL-2.0-only
/*
 * Renesas R-Car MFIS (Multifunctional Interface) driver
 *
 * Copyright (C) Renesas Solutions Corp.
 * Kuninori Morimoto <kuninori.morimoto.gx@renesas.com>
 * Wolfram Sang <wsa+renesas@sang-engineering.com>
 */
#include <dt-bindings/soc/renesas,r8a78000-mfis.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/hwspinlock.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/mailbox_controller.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>

/* FIXME: hwspinlock core refactoring to not need internal header is on-going */
#include "../../hwspinlock/hwspinlock_internal.h"

#define MFISLCKR0	0xc0
#define MFISLCKR8	0x0724
#define MFISWPCNTR	0x0900
#define MFISWACNTR	0x0904

#define MFIS_X5H_IICR(i) ((i) * 0x1000 + 0x00)
#define MFIS_X5H_EICR(i) ((i) * 0x1000 + 0x04)

#define MFIS_V4H_LOCK_TIMEOUT_MS	2
#define MFIS_V4H_TX_TIMEOUT_US		100000

#define MFIS_NUM_LOCKS 64
#define MFIS_UNPROTECT_KEY 0xACCE0000

struct mfis_priv;

struct mfis_reg {
	void __iomem *base;
	resource_size_t start;
	resource_size_t size;
	struct mfis_priv *priv;
};

struct mfis_info {
	u32 unprotect_mask;
	unsigned int mb_num_channels;
	unsigned int mb_reg_comes_from_dt:1;
	unsigned int mb_tx_uses_eicr:1;
	unsigned int mb_channels_are_unidir:1;
	u32 (*mb_calc_reg)(u32 chan_num, bool tx_uses_eicr, bool is_only_rx);
	int hwsp_base_id;
};

struct mfis_chan_priv {
	u32 reg;
	int irq;
};

struct mfis_priv {
	struct mutex tx_lock; /* One outstanding protected doorbell. */
	struct mutex writer; /* Serialize local users of the shared authorizer. */
	u32 wp_lock; /* MFISLCKR offset, or zero for local serialization. */
	bool failed;
	raw_spinlock_t unprotect_lock; /* guards access to unprotection reg */
	struct device *dev;
	struct mfis_reg common_reg;
	struct mfis_reg mbox_reg;
	const struct mfis_info *info;

	/* mailbox private data */
	struct mbox_controller mbox;
	struct mfis_chan_priv *chan_privs;

	/* hwspinlock private data */
	struct hwspinlock_device bank; /* flex array inside, must be last! */
};

static u32 mfis_read(struct mfis_reg *mreg, unsigned int reg)
{
	return ioread32(mreg->base + reg);
}

static void mfis_write(struct mfis_reg *mreg, u32 reg, u32 val)
{
	struct mfis_priv *priv = mreg->priv;
	u32 unprotect_mask = priv->info->unprotect_mask;
	unsigned long flags;
	u32 unprotect_code;

	/*
	 * [Gen4] key: 0xACCE0000, mask: 0x0000FFFF
	 * [Gen5] key: 0xACC00000, mask: 0x000FFFFF
	 */
	unprotect_code = (MFIS_UNPROTECT_KEY & ~unprotect_mask) |
			 ((mreg->start + reg) & unprotect_mask);

	raw_spin_lock_irqsave(&priv->unprotect_lock, flags);
	iowrite32(unprotect_code, priv->common_reg.base + MFISWACNTR);
	iowrite32(val, mreg->base + reg);
	raw_spin_unlock_irqrestore(&priv->unprotect_lock, flags);
}

/********************************************************
 *			HW Spinlocks			*
 ********************************************************/

#define MFISLCKR8_CH_OFS (MFISLCKR8 - 8 * sizeof(u32))

static u32 mfis_lock_reg(unsigned int id)
{
	return id * sizeof(u32) + (id < 8 ? MFISLCKR0 : MFISLCKR8_CH_OFS);
}

static int rcar_mfis_hwsp_trylock(struct hwspinlock *lock)
{
	struct mfis_priv *priv = lock->priv;
	int id = hwlock_to_id(lock) - lock->bank->base_id;
	u32 val, reg;

	reg = mfis_lock_reg(id);
	val = mfis_read(&priv->common_reg, reg);
	return !val;
}

static void rcar_mfis_hwsp_unlock(struct hwspinlock *lock)
{
	struct mfis_priv *priv = lock->priv;
	int id = hwlock_to_id(lock) - lock->bank->base_id;
	u32 reg;

	reg = mfis_lock_reg(id);
	mfis_write(&priv->common_reg, reg, 0);
}

static const struct hwspinlock_ops rcar_mfis_hwsp_ops = {
	.trylock	= rcar_mfis_hwsp_trylock,
	.unlock		= rcar_mfis_hwsp_unlock,
};

/********************************************************
 *			Mailbox				*
 ********************************************************/

#define mfis_mb_mbox_to_priv(_m) container_of((_m), struct mfis_priv, mbox)

static bool mfis_writer_ready(struct mfis_priv *priv)
{
	return !READ_ONCE(priv->failed) &&
	       !(mfis_read(&priv->common_reg, MFISWPCNTR) & BIT(0));
}

/*
 * Read-to-acquire. Only a busy result permits another read. Never probe
 * MFISLCKR for availability at startup or for completion after release.
 */
static int mfis_try_doorbell(struct mfis_priv *priv, u32 reg, u32 value)
{
	struct mfis_reg *common = &priv->common_reg;
	u32 expected = value ^ BIT(0);
	int ret = 0;
	u32 lock;

	if (!mfis_writer_ready(priv))
		return -EIO;

	/* The peers use bit 0 only. Never discard an IIC or EIC source. */
	if (mfis_read(&priv->mbox_reg, reg) != expected)
		return -EPROTO;

	/* Keep the read-to-acquire through unlock sequence short. */
	guard(irqsave)();
	lock = mfis_read(common, priv->wp_lock);
	if (lock == 1)
		return -EAGAIN;
	if (lock || !mfis_writer_ready(priv))
		return -EIO;

	if (mfis_read(&priv->mbox_reg, reg) != expected) {
		/* The state changed before acquisition. Only unlock below. */
		ret = -EPROTO;
	} else {
		mfis_write(&priv->mbox_reg, reg, value);
		/* A disputed store must retain the lock for recovery. */
		if (mfis_read(&priv->mbox_reg, reg) != value)
			return -EIO;
	}

	/* Unlock is itself a protected write. Never read the lock back. */
	if (!mfis_writer_ready(priv))
		return -EIO;

	mfis_write(common, priv->wp_lock, 0);
	return ret;
}

static int mfis_doorbell(struct mfis_priv *priv, struct mfis_chan_priv *cp, u32 value)
{
	ktime_t deadline;
	int ret;

	guard(mutex)(&priv->writer);
	deadline = ktime_add_ms(ktime_get(), MFIS_V4H_LOCK_TIMEOUT_MS);
	do {
		ret = mfis_try_doorbell(priv, cp->reg, value);
		if (ret != -EAGAIN)
			break;
		usleep_range(10, 20);
	} while (ktime_compare(ktime_get(), deadline) < 0);

	if (ret == -EAGAIN) {
		/* TX posted nothing. RX still owes the peer an ACK. */
		if (value)
			return -ETIMEDOUT;
		ret = -ETIMEDOUT;
	}

	if (ret) {
		WRITE_ONCE(priv->failed, true);
		dev_err(priv->dev, "MFIS protected write failed at %#x (%d)\n",
			cp->reg, ret);
	}
	return ret;
}

/*
 * Direct calls have no mailbox queue or completion timer. A second sender
 * must not mistake the first sender's acknowledgment for its own.
 */
static int mfis_mb_send_sync_sleepable(struct mbox_chan *chan, void *data)
{
	struct mfis_priv *priv = mfis_mb_mbox_to_priv(chan->mbox);
	struct mfis_chan_priv *cp = chan->con_priv;
	u32 val;
	int ret;

	if (!priv->wp_lock || cp->irq)
		return -EOPNOTSUPP;

	scoped_guard(mutex_try, &priv->tx_lock) {
		if (!mfis_writer_ready(priv))
			return -EIO;
		if (mfis_read(&priv->mbox_reg, cp->reg) & BIT(0))
			return -EBUSY;

		ret = mfis_doorbell(priv, cp, BIT(0));
		if (ret)
			return ret;

		/*
		 * Only the peer clears IIR. Leave both writer locks available
		 * to the RX thread and the peer while waiting for that clear.
		 * A timeout must never withdraw an already posted doorbell.
		 */
		ret = read_poll_timeout(mfis_read, val,
					!(val & BIT(0)) || !mfis_writer_ready(priv),
					1000, MFIS_V4H_TX_TIMEOUT_US, false,
					&priv->mbox_reg, cp->reg);
		if (!mfis_writer_ready(priv))
			return -EIO;

		return ret ? -ETIME : 0;
	}

	return -EBUSY;
}

static int mfis_wp_lock_init(struct mfis_priv *priv)
{
	struct device_node *np = priv->dev->of_node;
	u32 id;

	if (!of_device_is_compatible(np, "renesas,r8a779g0-mfis") ||
	    of_property_present(np, "#hwlock-cells") ||
	    priv->mbox_reg.base != priv->common_reg.base ||
	    priv->common_reg.size < priv->info->mb_calc_reg(0, false, true) + sizeof(u32))
		return -EOPNOTSUPP;

	if (of_property_count_u32_elems(np, "renesas,write-protect-lock") != 1 ||
	    of_property_read_u32(np, "renesas,write-protect-lock", &id) ||
	    id >= MFIS_NUM_LOCKS)
		return -EINVAL;

	mutex_init(&priv->tx_lock);
	mutex_init(&priv->writer);
	priv->wp_lock = mfis_lock_reg(id);
	return mfis_writer_ready(priv) ? 0 : -EBUSY;
}

static irqreturn_t mfis_mb_iicr_interrupt(int irq, void *data)
{
	struct mbox_chan *chan = data;
	struct mfis_priv *priv = mfis_mb_mbox_to_priv(chan->mbox);
	struct mfis_chan_priv *chan_priv = chan->con_priv;

	if (priv->wp_lock) {
		if (!(mfis_read(&priv->mbox_reg, chan_priv->reg) & BIT(0)))
			return IRQ_NONE;
		if (mfis_doorbell(priv, chan_priv, 0)) {
			/* Keep the uncleared level masked until a fenced recovery. */
			disable_irq_nosync(irq);
		} else {
			/*
			 * EIR carries no payload. Only the client can grant
			 * the next reply. Verify the clear before waking it
			 * so a failed ACK cannot signal a completed turn.
			 */
			mbox_chan_received_data(chan, NULL);
		}
		return IRQ_HANDLED;
	}

	mbox_chan_received_data(chan, NULL);
	/* Stop remote(!) doorbell */
	mfis_write(&priv->mbox_reg, chan_priv->reg, 0);

	return IRQ_HANDLED;
}

static int mfis_mb_startup(struct mbox_chan *chan)
{
	struct mfis_chan_priv *chan_priv = chan->con_priv;
	struct mfis_priv *priv = mfis_mb_mbox_to_priv(chan->mbox);

	if (priv->wp_lock) {
		if (!mfis_writer_ready(priv) ||
		    mfis_read(&priv->mbox_reg, chan_priv->reg))
			return -EBUSY;
		if (chan_priv->irq)
			return request_threaded_irq(chan_priv->irq, NULL,
						    mfis_mb_iicr_interrupt, IRQF_ONESHOT,
						    dev_name(chan->mbox->dev), chan);
	}
	if (!chan_priv->irq)
		return 0;

	return request_irq(chan_priv->irq, mfis_mb_iicr_interrupt, 0,
			   dev_name(chan->mbox->dev), chan);
}

static void mfis_mb_shutdown(struct mbox_chan *chan)
{
	struct mfis_chan_priv *chan_priv = chan->con_priv;

	if (chan_priv->irq)
		free_irq(chan_priv->irq, chan);
}

static int mfis_mb_iicr_send_data(struct mbox_chan *chan, void *data)
{
	struct mfis_priv *priv = mfis_mb_mbox_to_priv(chan->mbox);
	struct mfis_chan_priv *chan_priv = chan->con_priv;

	/* The protected TX channel only accepts direct sends. */
	if (priv->wp_lock)
		return -EOPNOTSUPP;

	/* Our doorbell still active? */
	if (mfis_read(&priv->mbox_reg, chan_priv->reg) & BIT(0))
		return -EBUSY;

	/* Start our doorbell */
	mfis_write(&priv->mbox_reg, chan_priv->reg, BIT(0));

	return 0;
}

static bool mfis_mb_iicr_last_tx_done(struct mbox_chan *chan)
{
	struct mfis_priv *priv = mfis_mb_mbox_to_priv(chan->mbox);
	struct mfis_chan_priv *chan_priv = chan->con_priv;

	/* Our doorbell still active? */
	return !(mfis_read(&priv->mbox_reg, chan_priv->reg) & BIT(0));
}

/* For MFIS variants using the IICR/EICR register pair */
static const struct mbox_chan_ops mfis_iicr_ops = {
	.startup = mfis_mb_startup,
	.shutdown = mfis_mb_shutdown,
	.send_data = mfis_mb_iicr_send_data,
	.last_tx_done = mfis_mb_iicr_last_tx_done,
	.send_data_sync_sleepable = mfis_mb_send_sync_sleepable,
};

static u32 mfis_mb_r8a779g0_calc_reg(u32 chan_num, bool tx_uses_eicr, bool is_only_rx)
{
	unsigned int i, k;
	u32 reg;

	i = chan_num & 3;
	k = chan_num >> 2;

	if (is_only_rx) {
		if (k < 2)
			reg = 0x9404 + 0x1020 * k + 0x08 * i;
		else
			reg = 0xb504 + 0x08 * i;
	} else {
		if (k < 2)
			reg = 0x1400 + 0x1008 * i + 0x20 * k;
		else
			reg = 0x1500 + 0x1008 * i;
	}

	return reg;
}

static u32 mfis_mb_r8a78000_calc_reg(u32 chan_num, bool tx_uses_eicr, bool is_only_rx)
{
	return (tx_uses_eicr ^ is_only_rx) ? MFIS_X5H_EICR(chan_num) :
					     MFIS_X5H_IICR(chan_num);
}

static struct mbox_chan *mfis_mb_of_xlate(struct mbox_controller *mbox,
					  const struct of_phandle_args *sp)
{
	struct mfis_priv *priv = mfis_mb_mbox_to_priv(mbox);
	struct mfis_chan_priv *chan_priv;
	bool tx_uses_eicr, is_only_rx;
	u32 chan_num, chan_flags;
	struct mbox_chan *chan;

	if (sp->args_count != 2)
		return ERR_PTR(-EINVAL);

	chan_num = sp->args[0];
	chan_flags = sp->args[1];

	if (priv->wp_lock && (chan_num || chan_flags > MFIS_CHANNEL_RX))
		return ERR_PTR(-EINVAL);
	if (chan_num >= priv->info->mb_num_channels)
		return ERR_PTR(-EINVAL);

	/* Channel layout is described in mfis_mb_probe() */
	if (priv->info->mb_channels_are_unidir) {
		is_only_rx = chan_flags & MFIS_CHANNEL_RX;
		chan = mbox->chans + 2 * chan_num + is_only_rx;
	} else {
		is_only_rx = false;
		chan = mbox->chans + chan_num;
	}

	if (priv->info->mb_reg_comes_from_dt) {
		tx_uses_eicr = chan_flags & MFIS_CHANNEL_EICR;
		if (tx_uses_eicr)
			chan += mbox->num_chans / 2;
	} else {
		tx_uses_eicr = priv->info->mb_tx_uses_eicr;
	}

	chan_priv = chan->con_priv;
	chan_priv->reg = priv->info->mb_calc_reg(chan_num, tx_uses_eicr, is_only_rx);

	if (!priv->info->mb_channels_are_unidir || is_only_rx) {
		char irqname[8];
		char suffix = tx_uses_eicr ? 'i' : 'e';

		/* "ch0i" or "ch0e" */
		scnprintf(irqname, sizeof(irqname), "ch%u%c", chan_num, suffix);

		chan_priv->irq = of_irq_get_byname(mbox->dev->of_node, irqname);
		if (chan_priv->irq < 0)
			return ERR_PTR(chan_priv->irq);
		if (chan_priv->irq == 0)
			return ERR_PTR(-ENOENT);
	}

	return chan;
}

static int mfis_mb_probe(struct mfis_priv *priv)
{
	unsigned int num_chan = priv->info->mb_num_channels;
	struct device *dev = priv->dev;
	struct mbox_controller *mbox;
	struct mbox_chan *chan;

	if (priv->info->mb_channels_are_unidir) {
		/* Channel layout: Ch0-TX, Ch0-RX, Ch1-TX... */
		num_chan *= 2;
	}

	if (priv->info->mb_reg_comes_from_dt) {
		/* Channel layout: <n> IICR channels, <n> EICR channels */
		num_chan *= 2;
	}

	chan  = devm_kzalloc_objs(dev, *chan, num_chan);
	if (!chan)
		return -ENOMEM;

	priv->chan_privs = devm_kzalloc_objs(dev, *priv->chan_privs, num_chan);
	if (!priv->chan_privs)
		return -ENOMEM;

	mbox = &priv->mbox;

	for (unsigned int i = 0; i < num_chan; i++)
		chan[i].con_priv = &priv->chan_privs[i];

	/* Protected mode admits only AP0 to RT0 TX and its RX partner. */
	if (priv->wp_lock)
		chan[0].sync_caps = MBOX_CHAN_CAP_SYNC_SLEEPABLE;

	mbox->chans = chan;
	mbox->num_chans = num_chan;
	mbox->txdone_poll = !priv->wp_lock;
	mbox->ops = &mfis_iicr_ops;
	mbox->dev = dev;
	mbox->of_xlate = mfis_mb_of_xlate;

	return devm_mbox_controller_register(dev, mbox);
}

/********************************************************
 *			Common				*
 ********************************************************/
static int mfis_reg_probe(struct platform_device *pdev, struct mfis_priv *priv,
			  struct mfis_reg *mreg, const char *name, bool required)
{
	struct resource *res;
	void __iomem *base;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);

	/* If there is no mailbox resource, registers are in the common space */
	if (!res && !required) {
		*mreg = priv->common_reg;
	} else {
		base = devm_ioremap_resource(&pdev->dev, res);
		if (IS_ERR(base))
			return PTR_ERR(base);

		mreg->base = base;
		mreg->start = res->start;
		mreg->size = resource_size(res);
		mreg->priv = priv;
	}

	return 0;
}

static int mfis_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mfis_priv *priv;
	int ret;

	priv = devm_kzalloc_flex(dev, *priv, bank.lock, MFIS_NUM_LOCKS);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;
	priv->info = of_device_get_match_data(dev);
	if (!priv->info)
		return -ENOENT;

	raw_spin_lock_init(&priv->unprotect_lock);

	ret = mfis_reg_probe(pdev, priv, &priv->common_reg, "common", true);
	if (ret)
		return ret;

	ret = mfis_reg_probe(pdev, priv, &priv->mbox_reg, "mboxes", false);
	if (ret)
		return ret;

	if (of_property_present(dev->of_node, "renesas,write-protect-lock")) {
		ret = mfis_wp_lock_init(priv);
		if (ret)
			return ret;
		/* Generic unlock would be a second, uncoordinated writer. */
		return mfis_mb_probe(priv);
	}

	for (unsigned int ch = 0; ch < MFIS_NUM_LOCKS; ch++)
		priv->bank.lock[ch].priv = priv;

	ret = devm_hwspin_lock_register(dev, &priv->bank, &rcar_mfis_hwsp_ops,
					priv->info->hwsp_base_id, MFIS_NUM_LOCKS);
	if (ret)
		return ret;

	return mfis_mb_probe(priv);
}

static const struct mfis_info mfis_info_r8a779g0 = {
	.unprotect_mask	= 0x0000ffff,
	.mb_num_channels = 12,
	.mb_channels_are_unidir = true,
	.mb_calc_reg = mfis_mb_r8a779g0_calc_reg,
};

static const struct mfis_info mfis_info_r8a78000 = {
	.unprotect_mask	= 0x000fffff,
	.mb_num_channels = 64,
	.mb_reg_comes_from_dt = true,
	.mb_channels_are_unidir = true,
	.mb_calc_reg = mfis_mb_r8a78000_calc_reg,
};

static const struct mfis_info mfis_info_r8a78000_scp = {
	.unprotect_mask	= 0x000fffff,
	.mb_num_channels = 32,
	.mb_tx_uses_eicr = true,
	.mb_channels_are_unidir = true,
	.mb_calc_reg = mfis_mb_r8a78000_calc_reg,
	.hwsp_base_id = MFIS_NUM_LOCKS,
};

static const struct of_device_id mfis_mfd_of_match[] = {
	{ .compatible = "renesas,r8a779g0-mfis", .data = &mfis_info_r8a779g0, },
	{ .compatible = "renesas,r8a779h0-mfis", .data = &mfis_info_r8a779g0, },
	{ .compatible = "renesas,r8a78000-mfis", .data = &mfis_info_r8a78000, },
	{ .compatible = "renesas,r8a78000-mfis-scp", .data = &mfis_info_r8a78000_scp, },
	{}
};
MODULE_DEVICE_TABLE(of, mfis_mfd_of_match);

static struct platform_driver mfis_driver = {
	.driver = {
		.name = "rcar-mfis",
		.of_match_table = mfis_mfd_of_match,
		.suppress_bind_attrs = true,
	},
	.probe	= mfis_probe,
};
module_platform_driver(mfis_driver);

MODULE_AUTHOR("Kuninori Morimoto <kuninori.morimoto.gx@renesas.com>");
MODULE_AUTHOR("Wolfram Sang <wsa+renesas@sang-engineering.com>");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Renesas R-Car MFIS driver");
