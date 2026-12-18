// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright (C) 2019 BayLibre, SAS
 * Author: Neil Armstrong <narmstrong@baylibre.com>
 */

#include <linux/bitfield.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/platform_device.h>

#include "meson_drv.h"
#include "meson_registers.h"
#include "meson_rdma.h"

/*
 * The VPU embeds a "Register DMA" that can write a sequence of registers
 * on the VPU AHB bus, either manually or triggered by an internal IRQ
 * event like VSYNC or a line input counter.
 * The initial implementation handles a single channel (over 8), triggered
 * by the VSYNC irq and does not handle the RDMA irq.
 */

#define RDMA_DESC_SIZE	(sizeof(uint32_t) * 2)
#define MAX_RDMA_CHANNELS 8
#define RDMA_BUFFER_SIZE (16 * SZ_4K)
#define RDMA_BUFFER_NUM 2

enum meson_rdma_state {
	RDMA_IDLE = 0,
	RDMA_PENDING,
	RDMA_RUNNING,
};

struct rdma_entry {
	u32 reg;
	u32 val;
};

struct meson_rdma_buf {
	struct rdma_entry *entry;
	dma_addr_t dma_addr;
	u32 write_ptr;
	u32 max_entries;
	struct xarray reg_map;
};

struct meson_rdma_channel {
	struct meson_rdma_dev *rdma_dev;
	int id;

	struct meson_rdma_buf buf[RDMA_BUFFER_NUM];
	int active;
	int pending;

	enum meson_rdma_state state;
	spinlock_t lock;

	/*
	 * Completion callback is invoked from IRQ context.
	 */
	void (*done_cb)(void *data);
	void *cb_data;
};

struct meson_rdma_dev {
	struct device *dev;
	void __iomem *base;
	int irq;
	/* Serializes RMW updates to shared RDMA control registers. */
	spinlock_t reg_lock;

	struct meson_rdma_channel *channels[MAX_RDMA_CHANNELS];
	DECLARE_BITMAP(channel_bitmap, MAX_RDMA_CHANNELS);

	const struct meson_rdma_channel_group *groups;
	u32 num_groups;
};

struct meson_rdma_channel_group {
	u32 reg;

	u8 first_chan;
	u8 num_chan;
	u8 trig_shift;
	u8 trig_width;
	u8 trig_stride;

	u8 rw_shift;
	u8 rw_stride;

	u8 addr_shift;
	u8 addr_stride;
};

static const struct meson_rdma_channel_group rdma_groups[] = {
	/* channel 1-3 */
	{
		.reg = RDMA_ACCESS_AUTO,
		.first_chan = 1,
		.num_chan = 3,

		.trig_shift = 8,
		.trig_width = 8,
		.trig_stride = 8,

		.rw_shift = 5,
		.rw_stride = 1,

		.addr_shift = 1,
		.addr_stride = 1,
	},

	/* channel 4-7 */
	{
		.reg = RDMA_ACCESS_AUTO2,
		.first_chan = 4,
		.num_chan = 4,

		.rw_shift = 4,
		.rw_stride = 1,

		.addr_shift = 0,
		.addr_stride = 1,
	},

	/* channel 4-7 */
	{
		.reg = RDMA_ACCESS_AUTO3,
		.first_chan = 4,
		.num_chan = 4,

		.trig_shift = 0,
		.trig_width = 8,
		.trig_stride = 8,
	},
};

static void meson_rdma_channel_stop_locked(struct meson_rdma_channel *ch);

static void meson_rdma_buf_reset(struct meson_rdma_buf *buf)
{
	buf->write_ptr = 0;
	xa_destroy(&buf->reg_map);
	xa_init(&buf->reg_map);
}

static struct meson_rdma_buf *meson_rdma_pending(struct meson_rdma_channel *chan)
{
	return &chan->buf[chan->pending];
}

int meson_rdma_start(struct meson_rdma_channel *ch)
{
	unsigned long flags;

	spin_lock_irqsave(&ch->lock, flags);
	if (ch->state != RDMA_IDLE) {
		spin_unlock_irqrestore(&ch->lock, flags);
		return -EBUSY;
	}

	meson_rdma_buf_reset(&ch->buf[ch->pending]);
	ch->state = RDMA_PENDING;
	spin_unlock_irqrestore(&ch->lock, flags);

	return 0;
}

int meson_rdma_append_register(struct meson_rdma_channel *ch, u32 reg, u32 val)
{
	struct meson_rdma_buf *buf;
	struct rdma_entry *entry;
	unsigned long index;
	void *xa_entry;

	buf = meson_rdma_pending(ch);
	if (buf->write_ptr >= buf->max_entries)
		return -ENOMEM;
	index = buf->write_ptr++;

	entry = &buf->entry[index];
	entry->reg = reg;
	entry->val = val;

	xa_entry = xa_store(&buf->reg_map, reg, xa_mk_value(index), GFP_ATOMIC);
	if (xa_is_err(xa_entry)) {
		memset(entry, 0, sizeof(*entry));
		buf->write_ptr--;
		return xa_err(xa_entry);
	}

	return 0;
}

int meson_rdma_write_register(struct meson_rdma_channel *ch, u32 reg, u32 val)
{
	struct meson_rdma_buf *buf;
	struct rdma_entry *entry;
	unsigned long index;
	void *xa_entry;

	buf = meson_rdma_pending(ch);
	xa_entry = xa_load(&buf->reg_map, reg);
	if (xa_entry) {
		index = xa_to_value(xa_entry);
		entry = &buf->entry[index];
		entry->val = val;
		return 0;
	}

	return meson_rdma_append_register(ch, reg, val);
}

u32 meson_rdma_cached_read(struct meson_rdma_channel *ch, u32 reg)
{
	struct meson_rdma_buf *buf;
	struct rdma_entry *entry;
	unsigned long index;
	void *xa_entry;
	struct meson_rdma_dev *rdma_dev;

	buf = meson_rdma_pending(ch);
	rdma_dev = ch->rdma_dev;

	xa_entry = xa_load(&buf->reg_map, reg);
	if (xa_entry) {
		index = xa_to_value(xa_entry);
		entry = &buf->entry[index];
		return entry->val;
	}

	return readl(rdma_dev->base + _REG(reg));
}

int meson_rdma_write_register_bits(struct meson_rdma_channel *ch, u32 mask, u32 val, u32 reg)
{
	u32 old;
	u32 new;

	old = meson_rdma_cached_read(ch, reg);
	new = (old & ~mask) | (val & mask);

	if (new == old)
		return 0;

	return meson_rdma_write_register(ch, reg, new);
}

/*
 * Channel allocation only happens during driver
 * initialization and is not expected to be called
 * concurrently.
 */
struct meson_rdma_channel *meson_rdma_channel_register(struct meson_drm *priv)
{
	struct meson_rdma_channel *ch;
	int i, id;
	struct meson_rdma_dev *rdma_dev = priv->rdma_dev;

	id = find_next_zero_bit(rdma_dev->channel_bitmap, MAX_RDMA_CHANNELS, 0);
	if (id >= MAX_RDMA_CHANNELS)
		return ERR_PTR(-ENOSPC);

	ch = kzalloc_obj(*ch, GFP_KERNEL);
	if (!ch)
		return ERR_PTR(-ENOMEM);

	set_bit(id, rdma_dev->channel_bitmap);
	spin_lock_init(&ch->lock);

	for (i = 0; i < RDMA_BUFFER_NUM; i++) {
		xa_init(&ch->buf[i].reg_map);
		ch->buf[i].entry = dma_alloc_coherent(rdma_dev->dev,
						      RDMA_BUFFER_SIZE,
						      &ch->buf[i].dma_addr,
						      GFP_KERNEL);
		if (!ch->buf[i].entry)
			goto err;
		ch->buf[i].max_entries = RDMA_BUFFER_SIZE / sizeof(struct rdma_entry);
	}

	ch->id = id;
	ch->pending = 1;
	ch->active = 0;
	ch->rdma_dev = rdma_dev;

	rdma_dev->channels[id] = ch;

	return ch;

err:
	for (i = 0; i < RDMA_BUFFER_NUM; i++) {
		if (ch->buf[i].entry)
			dma_free_coherent(rdma_dev->dev, RDMA_BUFFER_SIZE,
					  ch->buf[i].entry,
					  ch->buf[i].dma_addr);
		xa_destroy(&ch->buf[i].reg_map);
	}
	clear_bit(id, rdma_dev->channel_bitmap);
	kfree(ch);
	return ERR_PTR(-ENOMEM);
}

void meson_rdma_channel_unregister(struct meson_rdma_channel *ch)
{
	int i;
	struct meson_rdma_dev *rdma_dev;

	if (!ch)
		return;

	rdma_dev = ch->rdma_dev;

	meson_rdma_channel_stop(ch);
	synchronize_irq(rdma_dev->irq);
	rdma_dev->channels[ch->id] = NULL;

	for (i = 0; i < RDMA_BUFFER_NUM; i++) {
		xa_destroy(&ch->buf[i].reg_map);
		dma_free_coherent(rdma_dev->dev, RDMA_BUFFER_SIZE,
				  ch->buf[i].entry, ch->buf[i].dma_addr);
	}

	clear_bit(ch->id, rdma_dev->channel_bitmap);
	kfree(ch);
}

void meson_rdma_channel_set_callback(struct meson_rdma_channel *ch,
		void (*cb)(void *),
		void *data)
{
	unsigned long flags;

	spin_lock_irqsave(&ch->lock, flags);
	ch->done_cb = cb;
	ch->cb_data = data;
	spin_unlock_irqrestore(&ch->lock, flags);
}

static irqreturn_t meson_rdma_irq(int irq, void *data)
{
	struct meson_rdma_dev *rdma = data;
	struct meson_rdma_channel *ch;
	void (*done_cb)(void *data);
	void *cb_data;
	unsigned long flags;
	u32 status, ch_mask;
	int id;

	status = readl(rdma->base + _REG(RDMA_STATUS));
	ch_mask = (status >> 24) & 0xff;
	if (!ch_mask)
		return IRQ_NONE;

	while (ch_mask) {
		id = __ffs(ch_mask);
		ch_mask &= ch_mask - 1;

		if (id >= MAX_RDMA_CHANNELS ||
		    !test_bit(id, rdma->channel_bitmap))
			continue;

		ch = rdma->channels[id];
		if (!ch)
			continue;

		spin_lock_irqsave(&ch->lock, flags);
		/* Stop and acknowledge before publishing IDLE. */
		meson_rdma_channel_stop_locked(ch);
		if (ch->state == RDMA_RUNNING) {
			ch->state = RDMA_IDLE;
			done_cb = ch->done_cb;
			cb_data = ch->cb_data;
		} else {
			done_cb = NULL;
			cb_data = NULL;
		}
		spin_unlock_irqrestore(&ch->lock, flags);

		if (done_cb)
			done_cb(cb_data);
	}

	return IRQ_HANDLED;
}

int meson_rdma_manager_init(struct meson_drm *priv)
{
	int ret;
	struct meson_rdma_dev *rdma_dev;
	struct device *dev = priv->dev;
	struct platform_device *pdev = to_platform_device(dev);

	rdma_dev = devm_kzalloc(dev, sizeof(*rdma_dev), GFP_KERNEL);
	if (!rdma_dev)
		return -ENOMEM;

	spin_lock_init(&rdma_dev->reg_lock);
	bitmap_zero(rdma_dev->channel_bitmap, MAX_RDMA_CHANNELS);

	/*
	 * Hardware channel 0 is reserved by VPU RDMA controller.
	 */
	set_bit(0, rdma_dev->channel_bitmap);
	rdma_dev->base = priv->io_base;
	rdma_dev->dev = dev;

	ret = platform_get_irq_byname(pdev, "rdma");
	if (ret < 0)
		return ret;
	rdma_dev->irq = ret;

	rdma_dev->groups = rdma_groups;
	rdma_dev->num_groups = ARRAY_SIZE(rdma_groups);

	writel_relaxed(RDMA_CTRL_SW_RESET,
		       priv->io_base + _REG(RDMA_CTRL));
	writel_relaxed(RDMA_DEFAULT_CONFIG |
		       FIELD_PREP(RDMA_CTRL_AHB_WR_BURST, 3) |
		       FIELD_PREP(RDMA_CTRL_AHB_RD_BURST, 0),
		       priv->io_base + _REG(RDMA_CTRL));

	ret = devm_request_irq(dev, rdma_dev->irq, meson_rdma_irq,
					IRQF_SHARED, "meson-rdma", rdma_dev);
	if (ret)
		return ret;

	priv->rdma_dev = rdma_dev;

	return 0;
}

void meson_rdma_manager_remove(struct meson_drm *priv)
{
	int i;
	struct meson_rdma_dev *rdma_dev = priv->rdma_dev;

	if (!rdma_dev)
		return;

	for (i = 0; i < MAX_RDMA_CHANNELS; i++)
		meson_rdma_channel_unregister(rdma_dev->channels[i]);

	devm_free_irq(rdma_dev->dev, rdma_dev->irq, rdma_dev);
	priv->rdma_dev = NULL;
}

static const struct meson_rdma_channel_group *
meson_rdma_find_group(struct meson_rdma_dev *rdma, struct meson_rdma_channel *ch,
		bool need_trig, bool need_rw, bool need_addr)
{
	int i;

	for (i = 0; i < rdma->num_groups; i++) {
		const struct meson_rdma_channel_group *g = &rdma->groups[i];

		if (ch->id < g->first_chan ||
		    ch->id >= g->first_chan + g->num_chan)
			continue;

		if (need_trig && !g->trig_width)
			continue;

		if (need_rw && !g->rw_stride)
			continue;

		if (need_addr && !g->addr_stride)
			continue;

		return g;
	}

	return NULL;
}

static void meson_rdma_set_trigger(struct meson_rdma_dev *rdma,
			     struct meson_rdma_channel *ch, u32 trig)
{
	const struct meson_rdma_channel_group *g;
	u32 idx, shift, mask, val;

	g = meson_rdma_find_group(rdma, ch, true, false, false);
	if (!g)
		return;

	idx = ch->id - g->first_chan;

	shift = g->trig_shift + idx * g->trig_stride;
	mask = GENMASK(shift + g->trig_width - 1, shift);

	val = readl(rdma->base + _REG(g->reg));
	val &= ~mask;
	val |= (trig << shift) & mask;

	writel(val, rdma->base + _REG(g->reg));
}

static void meson_rdma_set_rw(struct meson_rdma_dev *rdma,
			struct meson_rdma_channel *ch, bool write)
{
	const struct meson_rdma_channel_group *g;
	u32 idx, shift, mask, val;

	g = meson_rdma_find_group(rdma, ch, false, true, false);
	if (!g)
		return;

	idx = ch->id - g->first_chan;

	shift = g->rw_shift + idx * g->rw_stride;
	mask = BIT(shift);

	val = readl(rdma->base + _REG(g->reg));
	val &= ~mask;

	if (write)
		val |= mask;

	writel_relaxed(val, rdma->base + _REG(g->reg));
}

static void meson_rdma_set_addr_type(struct meson_rdma_dev *rdma,
			       struct meson_rdma_channel *ch, bool type)
{
	const struct meson_rdma_channel_group *g;
	u32 idx, shift, mask, val;

	g = meson_rdma_find_group(rdma, ch, false, false, true);
	if (!g)
		return;

	idx = ch->id - g->first_chan;

	shift = g->addr_shift + idx * g->addr_stride;
	mask = BIT(shift);

	val = readl(rdma->base + _REG(g->reg));
	val &= ~mask;
	val |= (type ? mask : 0);

	writel_relaxed(val, rdma->base + _REG(g->reg));
}

static void meson_rdma_set_addr_reg(struct meson_rdma_dev *rdma,
			       struct meson_rdma_channel *ch, struct meson_rdma_buf *buf)
{
	dma_addr_t start_addr, end_addr;

	start_addr = buf->dma_addr;
	end_addr = buf->dma_addr + buf->write_ptr * RDMA_DESC_SIZE - 1;

	WARN_ON_ONCE(upper_32_bits(start_addr));
	WARN_ON_ONCE(upper_32_bits(end_addr));

	writel_relaxed(lower_32_bits(start_addr), rdma->base +
		       _REG(RDMA_AHB_START_ADDR_MAN + ch->id * 2));
	writel_relaxed(lower_32_bits(end_addr), rdma->base +
		       _REG(RDMA_AHB_END_ADDR_MAN + ch->id * 2));
}

int meson_rdma_channel_config(struct meson_rdma_channel *ch,
			      enum meson_rdma_trigger_type trig,
			      bool write, bool addr_type)
{
	struct meson_rdma_dev *rdma_dev = ch->rdma_dev;
	struct meson_rdma_buf *buf;
	unsigned long flags, reg_flags;
	int ret = 0;

	spin_lock_irqsave(&ch->lock, flags);
	if (ch->state != RDMA_PENDING) {
		ret = -EBUSY;
		goto unlock;
	}

	buf = &ch->buf[ch->pending];
	if (!buf->write_ptr) {
		ret = -EINVAL;
		goto unlock;
	}

	/* Make coherent DMA descriptor stores visible before arming RDMA. */
	dma_wmb();

	spin_lock_irqsave(&rdma_dev->reg_lock, reg_flags);
	meson_rdma_set_trigger(rdma_dev, ch, RDMA_ACCESS_TRIGGER_STOP);
	meson_rdma_set_rw(rdma_dev, ch, write);
	meson_rdma_set_addr_type(rdma_dev, ch, addr_type);
	meson_rdma_set_addr_reg(rdma_dev, ch, buf);

	/* Publish buffer ownership and state before hardware can complete. */
	swap(ch->active, ch->pending);
	ch->state = RDMA_RUNNING;
	meson_rdma_set_trigger(rdma_dev, ch, trig);
	spin_unlock_irqrestore(&rdma_dev->reg_lock, reg_flags);

unlock:
	spin_unlock_irqrestore(&ch->lock, flags);
	return ret;
}

static void meson_rdma_channel_stop_locked(struct meson_rdma_channel *ch)
{
	struct meson_rdma_dev *rdma_dev = ch->rdma_dev;
	unsigned long flags;

	spin_lock_irqsave(&rdma_dev->reg_lock, flags);
	meson_rdma_set_trigger(rdma_dev, ch, RDMA_ACCESS_TRIGGER_STOP);
	writel_bits_relaxed(BIT(24 + ch->id), BIT(24 + ch->id),
			    rdma_dev->base + _REG(RDMA_CTRL));
	spin_unlock_irqrestore(&rdma_dev->reg_lock, flags);
}

void meson_rdma_channel_stop(struct meson_rdma_channel *ch)
{
	unsigned long flags;

	spin_lock_irqsave(&ch->lock, flags);
	meson_rdma_channel_stop_locked(ch);
	ch->state = RDMA_IDLE;
	spin_unlock_irqrestore(&ch->lock, flags);
}

int meson_rdma_init(struct meson_drm *priv)
{
	if (!priv->rdma.addr) {
		/* Allocate a PAGE buffer */
		priv->rdma.addr =
			dma_alloc_coherent(priv->dev, SZ_4K,
					   &priv->rdma.addr_dma,
					   GFP_KERNEL);
		if (!priv->rdma.addr)
			return -ENOMEM;
	}

	priv->rdma.offset = 0;

	writel_relaxed(RDMA_CTRL_SW_RESET,
		       priv->io_base + _REG(RDMA_CTRL));
	writel_relaxed(RDMA_DEFAULT_CONFIG |
		       FIELD_PREP(RDMA_CTRL_AHB_WR_BURST, 3) |
		       FIELD_PREP(RDMA_CTRL_AHB_RD_BURST, 0),
		       priv->io_base + _REG(RDMA_CTRL));

	return 0;
}

void meson_rdma_free(struct meson_drm *priv)
{
	if (!priv->rdma.addr && !priv->rdma.addr_dma)
		return;

	meson_rdma_stop(priv);

	dma_free_coherent(priv->dev, SZ_4K,
			  priv->rdma.addr, priv->rdma.addr_dma);

	priv->rdma.addr = NULL;
	priv->rdma.addr_dma = (dma_addr_t)0;
}

void meson_rdma_setup(struct meson_drm *priv)
{
	/* Channel 1: Write Flag, No Address Increment */
	writel_bits_relaxed(RDMA_ACCESS_RW_FLAG_CHAN1 |
			    RDMA_ACCESS_ADDR_INC_CHAN1,
			    RDMA_ACCESS_RW_FLAG_CHAN1,
			    priv->io_base + _REG(RDMA_ACCESS_AUTO));
}

void meson_rdma_stop(struct meson_drm *priv)
{
	writel_bits_relaxed(RDMA_IRQ_CLEAR_CHAN1,
			    RDMA_IRQ_CLEAR_CHAN1,
			    priv->io_base + _REG(RDMA_CTRL));

	/* Stop Channel 1 */
	writel_bits_relaxed(RDMA_ACCESS_TRIGGER_CHAN1,
			    FIELD_PREP(RDMA_ACCESS_ADDR_INC_CHAN1,
				       RDMA_ACCESS_TRIGGER_STOP),
			    priv->io_base + _REG(RDMA_ACCESS_AUTO));
}

void meson_rdma_reset(struct meson_drm *priv)
{
	meson_rdma_stop(priv);

	priv->rdma.offset = 0;
}

static void meson_rdma_writel(struct meson_drm *priv, uint32_t val,
			      uint32_t reg)
{
	if (priv->rdma.offset >= (SZ_4K / RDMA_DESC_SIZE)) {
		dev_warn_once(priv->dev, "%s: overflow\n", __func__);
		return;
	}

	priv->rdma.addr[priv->rdma.offset++] = reg;
	priv->rdma.addr[priv->rdma.offset++] = val;
}

/*
 * This will add the register to the RDMA buffer and write it to the
 * hardware at the same time.
 * When meson_rdma_flush is called, the RDMA will replay the register
 * writes in order.
 */
void meson_rdma_writel_sync(struct meson_drm *priv, uint32_t val, uint32_t reg)
{
	meson_rdma_writel(priv, val, reg);

	writel_relaxed(val, priv->io_base + _REG(reg));
}

void meson_rdma_flush(struct meson_drm *priv)
{
	meson_rdma_stop(priv);

	/* Start of Channel 1 register writes buffer */
	writel(priv->rdma.addr_dma,
	       priv->io_base + _REG(RDMA_AHB_START_ADDR_1));

	/* Last byte on Channel 1 register writes buffer */
	writel(priv->rdma.addr_dma + (priv->rdma.offset * RDMA_DESC_SIZE) - 1,
	       priv->io_base + _REG(RDMA_AHB_END_ADDR_1));

	/* Trigger Channel 1 on VSYNC event */
	writel_bits_relaxed(RDMA_ACCESS_TRIGGER_CHAN1,
			    FIELD_PREP(RDMA_ACCESS_TRIGGER_CHAN1,
				       RDMA_ACCESS_TRIGGER_VSYNC),
			    priv->io_base + _REG(RDMA_ACCESS_AUTO));

	priv->rdma.offset = 0;
}
