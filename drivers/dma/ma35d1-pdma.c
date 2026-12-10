// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Nuvoton MA35D1 PDMA controller driver
 *
 * Copyright (C) 2026 Nuvoton Technology Corp.
 *
 * Author: Shan-Chun Hung <shanchun1218@gmail.com>
 */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/dmaengine.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_dma.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/types.h>

#include "virt-dma.h"

/* PDMA registers */
#define PDMA_DSCT_CTL		0x000
#define PDMA_DSCT_SA		0x004
#define PDMA_DSCT_DA		0x008
#define PDMA_DSCT_NEXT		0x00c
#define PDMA_CHCTL		0x400
#define PDMA_SWREQ		0x408
#define PDMA_INTEN		0x418
#define PDMA_ABTSTS		0x420
#define PDMA_TDSTS		0x424
#define PDMA_CHRST		0x460
#define PDMA_REQSEL		0x480

/* Bitfields in PDMA registers */
#define PDMA_OP_BASIC		BIT(0)
#define PDMA_OP_SCATTER		BIT(1)
#define PDMA_OP_MSK		GENMASK(1, 0)
#define PDMA_TXTYPE		BIT(2)
#define PDMA_TBINTDIS		BIT(7)
#define PDMA_SAFIX		GENMASK(9, 8)
#define PDMA_DAFIX		GENMASK(11, 10)

#define PDMA_MAX_CHANS		10
#define PDMA_MAX_CHAN_BEATS	(U16_MAX + 1)

#define PDMA_WIDTH(w)		FIELD_PREP(GENMASK(13, 12), (w) >> 1)
#define PDMA_TXCNT(cnt)		FIELD_PREP(GENMASK(31, 16), (cnt) - 1)
#define PDMA_CH_OFFSET(ch)	((ch) * 0x10)

#define PDMA_SLAVE_BUSWIDTHS	(BIT(DMA_SLAVE_BUSWIDTH_1_BYTE)  | \
				 BIT(DMA_SLAVE_BUSWIDTH_2_BYTES) | \
				 BIT(DMA_SLAVE_BUSWIDTH_4_BYTES))

struct ma35d1_sg {
	u32 ctl;
	u32 src;
	u32 dst;
	u32 next;
};

struct ma35d1_desc {
	struct ma35d1_chan *ch;
	bool cyclic;
	struct virt_dma_desc vd;
	dma_addr_t dma_addr;
	size_t dma_len;
	u32 sg_len;
	struct ma35d1_sg *sg;
};

struct ma35d1_chan {
	struct device *dev;
	struct ma35d1_pdmadev *pdmadev;
	struct virt_dma_chan vc;
	void __iomem *base;
	int id;
	struct ma35d1_desc *desc;
	struct dma_slave_config cfg;
	/* second #dma-cells argument from devicetree */
	u32 request;
};

struct ma35d1_pdmadev {
	struct dma_device ddev;
	/* protects read-modify-write of shared controller registers */
	spinlock_t reg_lock;
	/* serializes a whole IRQ pass against terminate_all */
	spinlock_t irq_lock;
	int irq;
	struct ma35d1_chan channels[PDMA_MAX_CHANS];
};

static inline struct ma35d1_chan *to_ma35d1_pdma_chan(struct dma_chan *c)
{
	return container_of(c, struct ma35d1_chan, vc.chan);
}

static inline struct ma35d1_desc *to_ma35d1_pdma_desc(struct virt_dma_desc *vd)
{
	return container_of(vd, struct ma35d1_desc, vd);
}

static inline void ma35d1_pdma_reg_set(struct ma35d1_chan *ch, u32 offset, u32 mask)
{
	writel(readl(ch->base + offset) | mask, ch->base + offset);
}

static inline void ma35d1_pdma_reg_clear(struct ma35d1_chan *ch, u32 offset, u32 mask)
{
	writel(readl(ch->base + offset) & ~mask, ch->base + offset);
}

static void ma35d1_pdma_desc_free(struct virt_dma_desc *vd)
{
	struct ma35d1_desc *d = to_ma35d1_pdma_desc(vd);

	dma_free_coherent(d->ch->dev, d->dma_len, d->sg, d->dma_addr);
	kfree(d);
}

static int ma35d1_terminate_all(struct dma_chan *chan)
{
	LIST_HEAD(head);
	struct ma35d1_chan *ch = to_ma35d1_pdma_chan(chan);
	unsigned long flags, pdmadev_flags, irq_flags;

	spin_lock_irqsave(&ch->pdmadev->irq_lock, irq_flags);
	spin_lock_irqsave(&ch->vc.lock, flags);

	spin_lock_irqsave(&ch->pdmadev->reg_lock, pdmadev_flags);
	ma35d1_pdma_reg_clear(ch, PDMA_CHCTL, BIT(ch->id));
	spin_unlock_irqrestore(&ch->pdmadev->reg_lock, pdmadev_flags);

	writel(BIT(ch->id), ch->base + PDMA_TDSTS);
	writel(BIT(ch->id), ch->base + PDMA_ABTSTS);

	if (ch->desc) {
		vchan_terminate_vdesc(&ch->desc->vd);
		ch->desc = NULL;
	}

	vchan_get_all_descriptors(&ch->vc, &head);
	list_splice_tail(&head, &ch->vc.desc_terminated);
	spin_unlock_irqrestore(&ch->vc.lock, flags);
	spin_unlock_irqrestore(&ch->pdmadev->irq_lock, irq_flags);

	return 0;
}

static void ma35d1_synchronize(struct dma_chan *chan)
{
	struct ma35d1_chan *ch = to_ma35d1_pdma_chan(chan);

	vchan_synchronize(&ch->vc);
}

static void ma35d1_pdma_setup_channel(struct ma35d1_chan *ch)
{
	u32 offset, reg, shift;
	unsigned long flags;

	spin_lock_irqsave(&ch->pdmadev->reg_lock, flags);

	if ((readl(ch->base + PDMA_CH_OFFSET(ch->id)) & GENMASK(1, 0)) != 0) {
		reg = readl(ch->base + PDMA_CHCTL);
		writel(0, ch->base + PDMA_CH_OFFSET(ch->id));
		ma35d1_pdma_reg_set(ch, PDMA_CHRST, BIT(ch->id));
		writel(reg | BIT(ch->id), ch->base + PDMA_CHCTL);
	} else {
		writel(0, ch->base + PDMA_CH_OFFSET(ch->id));
		ma35d1_pdma_reg_set(ch, PDMA_CHCTL, BIT(ch->id));
	}
	ma35d1_pdma_reg_set(ch, PDMA_INTEN, BIT(ch->id));

	offset = PDMA_REQSEL + (ch->id & ~GENMASK(1, 0));
	shift = (ch->id & GENMASK(1, 0)) * 8;
	ma35d1_pdma_reg_clear(ch, offset, GENMASK(7, 0) << shift);
	ma35d1_pdma_reg_set(ch, offset, ch->request << shift);

	spin_unlock_irqrestore(&ch->pdmadev->reg_lock, flags);
}

static int ma35d1_slave_config(struct dma_chan *chan, struct dma_slave_config *cfg)
{
	struct ma35d1_chan *ch = to_ma35d1_pdma_chan(chan);

	memcpy(&ch->cfg, cfg, sizeof(*cfg));

	return 0;
}

static int ma35d1_slave_width(struct ma35d1_chan *ch, enum dma_transfer_direction dir)
{
	enum dma_slave_buswidth width;

	if (dir == DMA_MEM_TO_DEV) {
		width = ch->cfg.dst_addr_width;
	} else if (dir == DMA_DEV_TO_MEM) {
		width = ch->cfg.src_addr_width;
	} else {
		dev_err(ch->dev, "invalid DMA direction %d\n", dir);
		return -EINVAL;
	}

	if (width != DMA_SLAVE_BUSWIDTH_1_BYTE && width != DMA_SLAVE_BUSWIDTH_2_BYTES &&
	    width != DMA_SLAVE_BUSWIDTH_4_BYTES) {
		dev_err(ch->dev, "invalid DMA width %d\n", width);
		return -EINVAL;
	}

	return width;
}

static struct ma35d1_desc *ma35d1_desc_alloc(struct ma35d1_chan *ch, u32 sg_len)
{
	struct ma35d1_desc *d;

	d = kzalloc_obj(*d, GFP_NOWAIT);
	if (!d)
		return NULL;

	d->sg_len = sg_len;
	d->dma_len = sizeof(*d->sg) * sg_len;
	d->sg = dma_alloc_coherent(ch->dev, d->dma_len, &d->dma_addr, GFP_NOWAIT);
	if (!d->sg) {
		kfree(d);
		return NULL;
	}

	return d;
}

static struct dma_async_tx_descriptor *
ma35d1_desc_prep_done(struct ma35d1_chan *ch, struct ma35d1_desc *d, bool cyclic,
		      unsigned long tx_flags)
{
	d->cyclic = cyclic;
	d->ch = ch;

	return vchan_tx_prep(&ch->vc, &d->vd, tx_flags);
}

static struct dma_async_tx_descriptor *
ma35d1_prep_dma_memcpy(struct dma_chan *chan, dma_addr_t dst, dma_addr_t src,
		       size_t len, unsigned long tx_flags)
{
	int i;
	size_t tlen, max_chunk;
	struct ma35d1_chan *ch = to_ma35d1_pdma_chan(chan);
	struct ma35d1_desc *d;
	u32 sg_len, width = 1;

	if (ch->request != 0) {
		dev_err(ch->dev, "%s: channel is bound to a peripheral request\n", __func__);
		return NULL;
	}

	if (!len) {
		dev_err(ch->dev, "invalid memcpy length\n");
		return NULL;
	}

	/* Use 32-bit transfers when possible for higher throughput. */
	if (IS_ALIGNED(src, 4) && IS_ALIGNED(dst, 4) && IS_ALIGNED(len, 4))
		width = 4;

	max_chunk = (size_t)PDMA_MAX_CHAN_BEATS * width;

	sg_len = DIV_ROUND_UP_ULL(len, max_chunk);
	d = ma35d1_desc_alloc(ch, sg_len);
	if (!d)
		return NULL;

	for (i = 0; i < sg_len; i++) {
		tlen = min_t(size_t, len, max_chunk);
		d->sg[i].src = src;
		d->sg[i].dst = dst;
		d->sg[i].ctl = PDMA_WIDTH(width) | PDMA_TXCNT(tlen / width) | PDMA_TBINTDIS |
				PDMA_OP_SCATTER;
		d->sg[i].next = d->dma_addr + PDMA_CH_OFFSET(i + 1);
		src += tlen;
		dst += tlen;
		len -= tlen;
	}
	d->sg[sg_len - 1].ctl &= ~(PDMA_OP_MSK | PDMA_TBINTDIS);
	d->sg[sg_len - 1].ctl |= PDMA_OP_BASIC;

	return ma35d1_desc_prep_done(ch, d, false, tx_flags);
}

static struct dma_async_tx_descriptor *
ma35d1_prep_slave_sg(struct dma_chan *chan, struct scatterlist *sgl,
		     u32 sg_len, enum dma_transfer_direction dir,
		     unsigned long tx_flags, void *context)
{
	int i, width;
	struct ma35d1_chan *ch = to_ma35d1_pdma_chan(chan);
	struct ma35d1_desc *d;
	struct scatterlist *sgent;

	width = ma35d1_slave_width(ch, dir);
	if (width < 0)
		return NULL;

	if (!sg_len) {
		dev_err(ch->dev, "SG entry length is zero\n");
		return NULL;
	}

	for_each_sg(sgl, sgent, sg_len, i) {
		unsigned int len = sg_dma_len(sgent);

		if (!len || len % width || len / width > PDMA_MAX_CHAN_BEATS) {
			dev_err(ch->dev, "invalid SG segment length %u\n", len);
			return NULL;
		}

		if (!IS_ALIGNED(sg_dma_address(sgent), width)) {
			dev_err(ch->dev, "SG address not aligned to DMA width\n");
			return NULL;
		}
	}

	d = ma35d1_desc_alloc(ch, sg_len);
	if (!d)
		return NULL;

	for_each_sg(sgl, sgent, sg_len, i) {
		if (dir == DMA_MEM_TO_DEV) {
			d->sg[i].ctl = PDMA_WIDTH(width) | PDMA_DAFIX;
			d->sg[i].src = sg_dma_address(sgent);
			d->sg[i].dst = ch->cfg.dst_addr;
		} else {
			d->sg[i].ctl = PDMA_WIDTH(width) | PDMA_SAFIX;
			d->sg[i].src = ch->cfg.src_addr;
			d->sg[i].dst = sg_dma_address(sgent);
		}
		d->sg[i].ctl |= PDMA_TXCNT(sg_dma_len(sgent) / width) | PDMA_TBINTDIS |
				PDMA_TXTYPE | PDMA_OP_SCATTER;
		d->sg[i].next = d->dma_addr + PDMA_CH_OFFSET(i + 1);
	}

	d->sg[sg_len - 1].ctl &= ~(PDMA_OP_MSK | PDMA_TBINTDIS);
	d->sg[sg_len - 1].ctl |= PDMA_OP_BASIC;

	return ma35d1_desc_prep_done(ch, d, false, tx_flags);
}

static struct dma_async_tx_descriptor *
ma35d1_prep_dma_cyclic(struct dma_chan *chan, dma_addr_t dma_addr, size_t buf_len,
		       size_t period_len, enum dma_transfer_direction dir,
		       unsigned long flags)
{
	int i, sg_len, width;
	size_t offset = 0;
	struct ma35d1_chan *ch = to_ma35d1_pdma_chan(chan);
	struct ma35d1_desc *d;

	width = ma35d1_slave_width(ch, dir);
	if (width < 0)
		return NULL;

	if (!buf_len || !period_len || period_len / width > PDMA_MAX_CHAN_BEATS) {
		dev_err(ch->dev, "Invalid buffer/period length\n");
		return NULL;
	}

	if (buf_len % period_len) {
		dev_err(ch->dev, "Buffer length not multiple of period length\n");
		return NULL;
	}

	if (period_len % width) {
		dev_err(ch->dev, "Period length must be a multiple of DMA width\n");
		return NULL;
	}

	if (!IS_ALIGNED(dma_addr, width)) {
		dev_err(ch->dev, "Buffer address not aligned to DMA width\n");
		return NULL;
	}

	sg_len = buf_len / period_len;
	d = ma35d1_desc_alloc(ch, sg_len);
	if (!d)
		return NULL;

	/* Split the buffer into period size chunks. */
	for (offset = 0, i = 0; offset < buf_len; offset += period_len, i++) {
		if (dir == DMA_MEM_TO_DEV) {
			d->sg[i].ctl = PDMA_WIDTH(width) | PDMA_TXCNT(period_len / width) |
					PDMA_DAFIX;
			d->sg[i].src = dma_addr + offset;
			d->sg[i].dst = ch->cfg.dst_addr;
		} else {
			d->sg[i].ctl = PDMA_WIDTH(width) | PDMA_TXCNT(period_len / width) |
					PDMA_SAFIX;
			d->sg[i].src = ch->cfg.src_addr;
			d->sg[i].dst = dma_addr + offset;
		}
		d->sg[i].ctl |= PDMA_TXTYPE | PDMA_OP_SCATTER;
		d->sg[i].next = d->dma_addr + PDMA_CH_OFFSET(i + 1);
	}
	d->sg[sg_len - 1].next = d->dma_addr;

	return ma35d1_desc_prep_done(ch, d, true, flags);
}

static struct dma_chan *ma35d1_of_xlate(struct of_phandle_args *dma_spec, struct of_dma *of)
{
	struct ma35d1_pdmadev *pdmadev = of->of_dma_data;
	struct dma_chan *chan;
	unsigned int chan_id, reqsel;

	if (dma_spec->args_count != 2)
		return NULL;

	chan_id = dma_spec->args[0];
	reqsel = dma_spec->args[1];
	if (chan_id >= PDMA_MAX_CHANS || reqsel > GENMASK(7, 0))
		return NULL;

	chan = dma_get_slave_channel(&pdmadev->channels[chan_id].vc.chan);
	if (chan)
		pdmadev->channels[chan_id].request = reqsel;

	return chan;
}

static void ma35d1_free_chan_resources(struct dma_chan *chan)
{
	struct ma35d1_chan *ch = to_ma35d1_pdma_chan(chan);

	ma35d1_terminate_all(chan);
	ma35d1_synchronize(chan);
	vchan_free_chan_resources(&ch->vc);
	ch->request = 0;
	memset(&ch->cfg, 0, sizeof(ch->cfg));
}

static void ma35d1_pdma_start(struct ma35d1_chan *ch)
{
	struct ma35d1_desc *d = ch->desc;

	if (d->sg_len == 1 && !d->cyclic) {
		writel(d->sg[0].src, ch->base + PDMA_CH_OFFSET(ch->id) + PDMA_DSCT_SA);
		writel(d->sg[0].dst, ch->base + PDMA_CH_OFFSET(ch->id) + PDMA_DSCT_DA);
		writel(d->sg[0].ctl, ch->base + PDMA_CH_OFFSET(ch->id) + PDMA_DSCT_CTL);
	} else {
		writel(d->dma_addr, ch->base + PDMA_CH_OFFSET(ch->id) + PDMA_DSCT_NEXT);
		ma35d1_pdma_reg_clear(ch, PDMA_CH_OFFSET(ch->id) + PDMA_DSCT_CTL, PDMA_OP_MSK);
		ma35d1_pdma_reg_set(ch, PDMA_CH_OFFSET(ch->id) + PDMA_DSCT_CTL, PDMA_OP_SCATTER);
	}

	/* Memory-to-memory has no peripheral request, so trigger it by software. */
	if (ch->request == 0)
		writel(BIT(ch->id), ch->base + PDMA_SWREQ);
}

static void ma35d1_pdma_start_desc(struct dma_chan *chan)
{
	struct ma35d1_chan *ch = to_ma35d1_pdma_chan(chan);
	struct virt_dma_desc *vd;

	vd = vchan_next_desc(&ch->vc);
	if (!vd) {
		ch->desc = NULL;
		return;
	}

	list_del(&vd->node);
	ch->desc = to_ma35d1_pdma_desc(vd);
	ma35d1_pdma_setup_channel(ch);
	ma35d1_pdma_start(ch);
}

static void ma35d1_issue_pending(struct dma_chan *chan)
{
	struct ma35d1_chan *ch = to_ma35d1_pdma_chan(chan);
	unsigned long flags;

	spin_lock_irqsave(&ch->vc.lock, flags);

	if (vchan_issue_pending(&ch->vc) && !ch->desc)
		ma35d1_pdma_start_desc(chan);

	spin_unlock_irqrestore(&ch->vc.lock, flags);
}

static void ma35d1_pdma_complete(struct ma35d1_chan *ch)
{
	if (!ch->desc)
		return;

	vchan_cookie_complete(&ch->desc->vd);
	ma35d1_pdma_start_desc(&ch->vc.chan);
}

static irqreturn_t ma35d1_pdma_interrupt(int irq, void *devid)
{
	struct ma35d1_pdmadev *pdmadev = devid;
	unsigned long pending, done, abort;
	struct ma35d1_chan *ch;
	unsigned long flags, irq_flags;
	int i;

	spin_lock_irqsave(&pdmadev->irq_lock, irq_flags);

	done = readl(pdmadev->channels[0].base + PDMA_TDSTS);
	abort = readl(pdmadev->channels[0].base + PDMA_ABTSTS);
	pending = done | abort;
	if (!pending) {
		spin_unlock_irqrestore(&pdmadev->irq_lock, irq_flags);
		return IRQ_NONE;
	}

	writel(done, pdmadev->channels[0].base + PDMA_TDSTS);
	writel(abort, pdmadev->channels[0].base + PDMA_ABTSTS);

	for_each_set_bit(i, &pending, PDMA_MAX_CHANS) {
		ch = &pdmadev->channels[i];

		spin_lock_irqsave(&ch->vc.lock, flags);

		if (ch->desc) {
			if (test_bit(i, &abort) && ch->desc->cyclic) {
				vchan_terminate_vdesc(&ch->desc->vd);
				ch->desc = NULL;
			} else if (test_bit(i, &abort)) {
				ch->desc->vd.tx_result.result = DMA_TRANS_ABORTED;
				ma35d1_pdma_complete(ch);
			} else if (ch->desc->cyclic) {
				vchan_cyclic_callback(&ch->desc->vd);
			} else {
				ma35d1_pdma_complete(ch);
			}
		}

		spin_unlock_irqrestore(&ch->vc.lock, flags);
	}

	spin_unlock_irqrestore(&pdmadev->irq_lock, irq_flags);

	return IRQ_HANDLED;
}

static void ma35d1_pdma_hw_disable(void *data)
{
	struct ma35d1_pdmadev *pdmadev = data;
	void __iomem *base = pdmadev->channels[0].base;

	writel(0, base + PDMA_INTEN);
	synchronize_irq(pdmadev->irq);
	writel(0, base + PDMA_CHCTL);
	writel(0, base + PDMA_INTEN);
}

static void ma35d1_pdma_tasklet_kill(void *data)
{
	struct ma35d1_pdmadev *pdmadev = data;
	int i;

	for (i = 0; i < PDMA_MAX_CHANS; i++)
		tasklet_kill(&pdmadev->channels[i].vc.task);
}

static int ma35d1_pdma_probe(struct platform_device *pdev)
{
	int i, ret;
	struct clk *pdma_clk;
	struct reset_control *rst;
	struct device *dev = &pdev->dev;
	struct device_node *node = dev->of_node;
	struct ma35d1_chan *ch;
	struct ma35d1_pdmadev *pdmadev;
	void __iomem *reg_base;

	pdma_clk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(pdma_clk))
		return dev_err_probe(dev, PTR_ERR(pdma_clk), "Failed to get clk\n");

	rst = devm_reset_control_get_optional_exclusive_deasserted(dev, NULL);
	if (IS_ERR(rst))
		return dev_err_probe(dev, PTR_ERR(rst), "Failed to get reset\n");

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	pdmadev = devm_kzalloc(dev, sizeof(*pdmadev), GFP_KERNEL);
	if (!pdmadev)
		return -ENOMEM;

	pdmadev->irq = platform_get_irq(pdev, 0);
	if (pdmadev->irq < 0)
		return pdmadev->irq;

	reg_base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(reg_base))
		return dev_err_probe(dev, PTR_ERR(reg_base),
				     "Failed to map pdma global registers\n");

	dma_cap_zero(pdmadev->ddev.cap_mask);
	dma_cap_set(DMA_SLAVE, pdmadev->ddev.cap_mask);
	dma_cap_set(DMA_PRIVATE, pdmadev->ddev.cap_mask);
	dma_cap_set(DMA_MEMCPY, pdmadev->ddev.cap_mask);
	dma_cap_set(DMA_CYCLIC, pdmadev->ddev.cap_mask);

	pdmadev->ddev.dev = dev;
	pdmadev->ddev.copy_align = DMAENGINE_ALIGN_1_BYTE;
	pdmadev->ddev.src_addr_widths = PDMA_SLAVE_BUSWIDTHS;
	pdmadev->ddev.dst_addr_widths = PDMA_SLAVE_BUSWIDTHS;
	pdmadev->ddev.directions = BIT(DMA_MEM_TO_DEV) | BIT(DMA_DEV_TO_MEM) | BIT(DMA_MEM_TO_MEM);
	pdmadev->ddev.device_prep_dma_memcpy = ma35d1_prep_dma_memcpy;
	pdmadev->ddev.device_prep_slave_sg = ma35d1_prep_slave_sg;
	pdmadev->ddev.device_prep_dma_cyclic = ma35d1_prep_dma_cyclic;
	pdmadev->ddev.device_free_chan_resources = ma35d1_free_chan_resources;
	pdmadev->ddev.device_issue_pending = ma35d1_issue_pending;
	pdmadev->ddev.device_tx_status = dma_cookie_status;
	pdmadev->ddev.device_config = ma35d1_slave_config;
	pdmadev->ddev.device_terminate_all = ma35d1_terminate_all;
	pdmadev->ddev.device_synchronize = ma35d1_synchronize;

	spin_lock_init(&pdmadev->reg_lock);
	spin_lock_init(&pdmadev->irq_lock);
	INIT_LIST_HEAD(&pdmadev->ddev.channels);
	for (i = 0; i < PDMA_MAX_CHANS; i++) {
		ch = &pdmadev->channels[i];
		ch->dev = dev;
		ch->pdmadev = pdmadev;
		ch->id = i;
		ch->base = reg_base;
		ch->vc.desc_free = ma35d1_pdma_desc_free;
		vchan_init(&ch->vc, &pdmadev->ddev);
	}

	ret = devm_add_action_or_reset(dev, ma35d1_pdma_tasklet_kill, pdmadev);
	if (ret)
		return ret;

	ret = dmaenginem_async_device_register(&pdmadev->ddev);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to register DMA device\n");

	ret = devm_request_irq(dev, pdmadev->irq, ma35d1_pdma_interrupt, 0, pdev->name, pdmadev);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to request IRQ\n");

	ret = devm_add_action_or_reset(dev, ma35d1_pdma_hw_disable, pdmadev);
	if (ret)
		return ret;

	ret = devm_of_dma_controller_register(dev, node, ma35d1_of_xlate, pdmadev);
	if (ret)
		return dev_err_probe(dev, ret, "of_dma_controller_register failed\n");

	return 0;
}

static const struct of_device_id ma35d1_pdma_match[] = {
	{ .compatible = "nuvoton,ma35d1-pdma" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, ma35d1_pdma_match);

static struct platform_driver ma35d1_pdma_driver = {
	.probe = ma35d1_pdma_probe,
	.driver = {
		.name = "ma35d1-pdma",
		.of_match_table = ma35d1_pdma_match,
	},
};
module_platform_driver(ma35d1_pdma_driver);

MODULE_DESCRIPTION("PDMA controller driver for Nuvoton MA35D1");
MODULE_AUTHOR("Shan-Chun Hung <shanchun1218@gmail.com>");
MODULE_LICENSE("GPL");
