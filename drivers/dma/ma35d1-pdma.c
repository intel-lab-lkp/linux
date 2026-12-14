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
#include <linux/dmapool.h>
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

/* PDMA per-channel descriptor registers */
enum {
	PDMA_DSCT_CTL	= 0x000,
	PDMA_DSCT_SA	= 0x004,
	PDMA_DSCT_DA	= 0x008,
	PDMA_DSCT_NEXT	= 0x00c,
};

/* PDMA global registers */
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

/* Each descriptor takes one fixed-size pool block, which bounds its SG segments. */
#define PDMA_POOL_SIZE		512
#define PDMA_MAX_SG		(PDMA_POOL_SIZE / sizeof(struct ma35d1_sg))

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
	struct dma_pool *pool;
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

	dma_pool_free(d->ch->pdmadev->pool, d->sg, d->dma_addr);
	kfree(d);
}

static int ma35d1_terminate_all(struct dma_chan *chan)
{
	struct ma35d1_chan *ch = to_ma35d1_pdma_chan(chan);
	LIST_HEAD(head);

	guard(spinlock_irqsave)(&ch->pdmadev->irq_lock);
	guard(spinlock_irqsave)(&ch->vc.lock);

	scoped_guard(spinlock_irqsave, &ch->pdmadev->reg_lock) {
		ma35d1_pdma_reg_clear(ch, PDMA_CHCTL, BIT(ch->id));
		ma35d1_pdma_reg_clear(ch, PDMA_INTEN, BIT(ch->id));
	}

	writel(BIT(ch->id), ch->base + PDMA_TDSTS);
	writel(BIT(ch->id), ch->base + PDMA_ABTSTS);

	if (ch->desc) {
		vchan_terminate_vdesc(&ch->desc->vd);
		ch->desc = NULL;
	}

	vchan_get_all_descriptors(&ch->vc, &head);
	list_splice_tail(&head, &ch->vc.desc_terminated);

	return 0;
}

static void ma35d1_synchronize(struct dma_chan *chan)
{
	struct ma35d1_chan *ch = to_ma35d1_pdma_chan(chan);

	synchronize_irq(ch->pdmadev->irq);
	vchan_synchronize(&ch->vc);
}

static void ma35d1_pdma_setup_channel(struct ma35d1_chan *ch)
{
	u32 offset, shift;

	guard(spinlock_irqsave)(&ch->pdmadev->reg_lock);

	if ((readl(ch->base + PDMA_CH_OFFSET(ch->id)) & GENMASK(1, 0)) != 0) {
		u32 reg = readl(ch->base + PDMA_CHCTL);

		writel(0, ch->base + PDMA_CH_OFFSET(ch->id));

		/* Setting the channel bit in PDMA_CHCTL below clears the reset bit. */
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
}

static int ma35d1_slave_config(struct dma_chan *chan, struct dma_slave_config *cfg)
{
	struct ma35d1_chan *ch = to_ma35d1_pdma_chan(chan);

	/* A width may be left unset when only one direction is used. */
	if ((cfg->src_addr_width && !(BIT(cfg->src_addr_width) & PDMA_SLAVE_BUSWIDTHS)) ||
	    (cfg->dst_addr_width && !(BIT(cfg->dst_addr_width) & PDMA_SLAVE_BUSWIDTHS))) {
		dev_err(ch->dev, "invalid DMA width\n");
		return -EINVAL;
	}

	memcpy(&ch->cfg, cfg, sizeof(*cfg));

	return 0;
}

static struct ma35d1_desc *ma35d1_desc_alloc(struct ma35d1_chan *ch, u32 sg_len)
{
	struct ma35d1_desc *d;

	if (sg_len > PDMA_MAX_SG) {
		dev_err(ch->dev, "too many SG segments (%u > %zu)\n", sg_len, PDMA_MAX_SG);
		return NULL;
	}

	d = kzalloc_obj(*d, GFP_NOWAIT);
	if (!d)
		return NULL;

	d->sg_len = sg_len;
	d->sg = dma_pool_zalloc(ch->pdmadev->pool, GFP_NOWAIT, &d->dma_addr);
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
	struct ma35d1_chan *ch = to_ma35d1_pdma_chan(chan);
	u32 sg_len, width = 1;
	struct ma35d1_desc *d;
	size_t max_chunk;

	if (ch->request != 0) {
		dev_err(ch->dev, "%s: channel is bound to a peripheral request\n", __func__);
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

	for (int i = 0; i < sg_len; i++) {
		size_t tlen = min(len, max_chunk);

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
	struct ma35d1_chan *ch = to_ma35d1_pdma_chan(chan);
	struct scatterlist *sgent;
	struct ma35d1_desc *d;
	int i, width;

	if (dir == DMA_MEM_TO_DEV)
		width = ch->cfg.dst_addr_width;
	else
		width = ch->cfg.src_addr_width;

	if (!width) {
		dev_err(ch->dev, "DMA width is not configured\n");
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
	struct ma35d1_chan *ch = to_ma35d1_pdma_chan(chan);
	struct ma35d1_desc *d;
	int sg_len, width;

	if (dir == DMA_MEM_TO_DEV)
		width = ch->cfg.dst_addr_width;
	else
		width = ch->cfg.src_addr_width;

	if (!width) {
		dev_err(ch->dev, "DMA width is not configured\n");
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
	for (size_t offset = 0, i = 0; offset < buf_len; offset += period_len, i++) {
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
	unsigned int chan_id, reqsel;
	struct dma_chan *chan;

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

	guard(spinlock_irqsave)(&ch->pdmadev->irq_lock);
	guard(spinlock_irqsave)(&ch->vc.lock);

	if (vchan_issue_pending(&ch->vc) && !ch->desc)
		ma35d1_pdma_start_desc(chan);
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
	unsigned long irq_flags;
	int i;

	spin_lock_irqsave(&pdmadev->irq_lock, irq_flags);

	done = readl(pdmadev->channels[0].base + PDMA_TDSTS);
	abort = readl(pdmadev->channels[0].base + PDMA_ABTSTS);
	writel(done, pdmadev->channels[0].base + PDMA_TDSTS);
	writel(abort, pdmadev->channels[0].base + PDMA_ABTSTS);

	pending = done | abort;
	if (!pending) {
		spin_unlock_irqrestore(&pdmadev->irq_lock, irq_flags);
		return IRQ_NONE;
	}

	for_each_set_bit(i, &pending, PDMA_MAX_CHANS) {
		struct ma35d1_chan *ch = &pdmadev->channels[i];
		unsigned long flags;

		spin_lock_irqsave(&ch->vc.lock, flags);

		if (ch->desc) {
			if (test_bit(i, &abort) && ch->desc->cyclic) {
				spin_lock(&pdmadev->reg_lock);
				ma35d1_pdma_reg_clear(ch, PDMA_CHCTL, BIT(i));
				ma35d1_pdma_reg_clear(ch, PDMA_INTEN, BIT(i));
				spin_unlock(&pdmadev->reg_lock);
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

static void ma35d1_pdma_shutdown(void *data)
{
	struct ma35d1_pdmadev *pdmadev = data;
	void __iomem *base = pdmadev->channels[0].base;

	writel(0, base + PDMA_CHCTL);
	writel(0, base + PDMA_INTEN);

	for (int i = 0; i < PDMA_MAX_CHANS; i++)
		tasklet_kill(&pdmadev->channels[i].vc.task);
}

static int ma35d1_pdma_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *node = dev->of_node;
	struct ma35d1_pdmadev *pdmadev;
	struct reset_control *rst;
	void __iomem *reg_base;
	struct clk *pdma_clk;
	int ret;

	pdma_clk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(pdma_clk))
		return dev_err_probe(dev, PTR_ERR(pdma_clk), "Failed to get clk\n");

	rst = devm_reset_control_get_optional_exclusive_deasserted(dev, NULL);
	if (IS_ERR(rst))
		return dev_err_probe(dev, PTR_ERR(rst), "Failed to get reset\n");

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	pdmadev = devm_kzalloc_obj(dev, *pdmadev);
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
	for (int i = 0; i < PDMA_MAX_CHANS; i++) {
		struct ma35d1_chan *ch = &pdmadev->channels[i];

		ch->dev = dev;
		ch->pdmadev = pdmadev;
		ch->id = i;
		ch->base = reg_base;
		ch->vc.desc_free = ma35d1_pdma_desc_free;
		vchan_init(&ch->vc, &pdmadev->ddev);
	}

	pdmadev->pool = dmam_pool_create(dev_name(dev), dev, PDMA_POOL_SIZE,
					 sizeof(struct ma35d1_sg), 0);
	if (!pdmadev->pool)
		return -ENOMEM;

	ret = devm_add_action_or_reset(dev, ma35d1_pdma_shutdown, pdmadev);
	if (ret)
		return ret;

	ret = dmaenginem_async_device_register(&pdmadev->ddev);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to register DMA device\n");

	ret = devm_request_irq(dev, pdmadev->irq, ma35d1_pdma_interrupt, 0, pdev->name, pdmadev);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to request IRQ\n");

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
