// SPDX-License-Identifier: GPL-2.0
// Copyright (C) 2024-2025 Arm Limited
// Arm DMA-350 driver

#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/bsearch.h>
#include <linux/byteorder/generic.h>
#include <linux/cache.h>
#include <linux/cleanup.h>
#include <linux/clk.h>
#include <linux/dma-mapping.h>
#include <linux/dmaengine.h>
#include <linux/dmapool.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/limits.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_dma.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/sort.h>

#include "dmaengine.h"
#include "virt-dma.h"

#define DMANSECCTRL		0x200

#define NSEC_CTRL		0x0c
#define INTREN_ANYCHINTR_EN	BIT(0)

#define DMAINFO			0x0f00

#define DMA_BUILDCFG0		0xb0
#define DMA_CFG_DATA_WIDTH	GENMASK(18, 16)
#define DMA_CFG_ADDR_WIDTH	GENMASK(15, 10)
#define DMA_CFG_NUM_CHANNELS	GENMASK(9, 4)

#define DMA_BUILDCFG1		0xb4
#define DMA_CFG_NUM_TRIGGER_IN	GENMASK(8, 0)

#define IIDR			0xc8
#define IIDR_PRODUCTID		GENMASK(31, 20)
#define IIDR_VARIANT		GENMASK(19, 16)
#define IIDR_REVISION		GENMASK(15, 12)
#define IIDR_IMPLEMENTER	GENMASK(11, 0)

#define PRODUCTID_DMA350	0x3a0
#define IMPLEMENTER_ARM		0x43b

#define DMACH(n)		(0x1000 + 0x0100 * (n))

#define CH_CMD			0x00
#define CH_CMD_RESUME		BIT(5)
#define CH_CMD_PAUSE		BIT(4)
#define CH_CMD_STOP		BIT(3)
#define CH_CMD_DISABLE		BIT(2)
#define CH_CMD_CLEAR		BIT(1)
#define CH_CMD_ENABLE		BIT(0)

/* Engineering wait budget, not a hardware response-time limit. */
#define D350_STOP_TIMEOUT_US	10000

/* Bound atomic preparation work and command metadata. */
#define D350_MAX_CMDS		256

#define CH_STATUS		0x04
#define CH_STAT_RESUMEWAIT	BIT(21)
#define CH_STAT_PAUSED		BIT(20)
#define CH_STAT_STOPPED		BIT(19)
#define CH_STAT_DISABLED	BIT(18)
#define CH_STAT_ERR		BIT(17)
#define CH_STAT_DONE		BIT(16)
#define CH_STAT_INTR_ERR	BIT(1)
#define CH_STAT_INTR_DONE	BIT(0)

#define CH_INTREN		0x08
#define CH_INTREN_ERR		BIT(1)
#define CH_INTREN_DONE		BIT(0)

#define CH_CTRL			0x0c
#define CH_CTRL_USEDESTRIGIN	BIT(26)
#define CH_CTRL_USESRCTRIGIN	BIT(25)
#define CH_CTRL_DONETYPE	GENMASK(23, 21)
#define CH_CTRL_REGRELOADTYPE	GENMASK(20, 18)
#define CH_CTRL_XTYPE		GENMASK(11, 9)
#define CH_CTRL_TRANSIZE	GENMASK(2, 0)

#define CH_SRCADDR		0x10
#define CH_SRCADDRHI		0x14
#define CH_DESADDR		0x18
#define CH_DESADDRHI		0x1c
#define CH_XSIZE		0x20
#define CH_XSIZEHI		0x24
#define CH_SRCTRANSCFG		0x28
#define CH_DESTRANSCFG		0x2c
#define CH_CFG_MAXBURSTLEN	GENMASK(19, 16)
#define CH_CFG_PRIVATTR		BIT(11)
#define CH_CFG_SHAREATTR	GENMASK(9, 8)
#define CH_CFG_MEMATTR		GENMASK(7, 0)

#define TRANSCFG_DEVICE					\
	FIELD_PREP(CH_CFG_MAXBURSTLEN, 0xf) |		\
	FIELD_PREP(CH_CFG_SHAREATTR, SHAREATTR_OSH) |	\
	FIELD_PREP(CH_CFG_MEMATTR, MEMATTR_DEVICE)
#define TRANSCFG_NC					\
	FIELD_PREP(CH_CFG_MAXBURSTLEN, 0xf) |		\
	FIELD_PREP(CH_CFG_SHAREATTR, SHAREATTR_OSH) |	\
	FIELD_PREP(CH_CFG_MEMATTR, MEMATTR_NC)
#define TRANSCFG_WB					\
	FIELD_PREP(CH_CFG_MAXBURSTLEN, 0xf) |		\
	FIELD_PREP(CH_CFG_SHAREATTR, SHAREATTR_ISH) |	\
	FIELD_PREP(CH_CFG_MEMATTR, MEMATTR_WB)

#define CH_XADDRINC		0x30
#define CH_XY_DES		GENMASK(31, 16)
#define CH_XY_SRC		GENMASK(15, 0)

#define CH_FILLVAL		0x38
#define CH_SRCTRIGINCFG		0x4c
#define CH_DESTRIGINCFG		0x50
#define CH_TRIGINCFG_BLKSIZE	GENMASK(23, 16)
#define CH_TRIGINCFG_MODE	GENMASK(11, 10)
#define CH_TRIGINCFG_TYPE	GENMASK(9, 8)
#define CH_TRIGINCFG_SEL	GENMASK(7, 0)
#define CH_LINKATTR		0x70
#define CH_LINK_SHAREATTR	GENMASK(9, 8)
#define CH_LINK_MEMATTR		GENMASK(7, 0)

#define CH_AUTOCFG		0x74
#define CH_LINKADDR		0x78
#define CH_LINKADDR_EN		BIT(0)

#define CH_LINKADDRHI		0x7c
#define CH_ERRINFO		0x90
#define CH_ERRINFO_AXIRDPOISERR BIT(18)
#define CH_ERRINFO_AXIWRRESPERR BIT(17)
#define CH_ERRINFO_AXIRDRESPERR BIT(16)

#define CH_BUILDCFG0		0xf8
#define CH_CFG_INC_WIDTH	GENMASK(29, 26)
#define CH_CFG_DATA_WIDTH	GENMASK(24, 22)
#define CH_CFG_DATA_BUF_SIZE	GENMASK(7, 0)

#define CH_BUILDCFG1		0xfc
#define CH_CFG_HAS_CMDLINK	BIT(8)
#define CH_CFG_HAS_TRIGSEL	BIT(7)
#define CH_CFG_HAS_TRIGIN	BIT(5)
#define CH_CFG_HAS_WRAP		BIT(1)


#define LINK_REGCLEAR		BIT(0)
#define LINK_INTREN		BIT(2)
#define LINK_CTRL		BIT(3)
#define LINK_SRCADDR		BIT(4)
#define LINK_SRCADDRHI		BIT(5)
#define LINK_DESADDR		BIT(6)
#define LINK_DESADDRHI		BIT(7)
#define LINK_XSIZE		BIT(8)
#define LINK_XSIZEHI		BIT(9)
#define LINK_SRCTRANSCFG	BIT(10)
#define LINK_DESTRANSCFG	BIT(11)
#define LINK_XADDRINC		BIT(12)
#define LINK_FILLVAL		BIT(14)
#define LINK_SRCTRIGINCFG	BIT(19)
#define LINK_DESTRIGINCFG	BIT(20)
#define LINK_AUTOCFG		BIT(29)
#define LINK_LINKADDR		BIT(30)
#define LINK_LINKADDRHI		BIT(31)


enum ch_ctrl_donetype {
	CH_CTRL_DONETYPE_NONE = 0,
	CH_CTRL_DONETYPE_CMD = 1,
	CH_CTRL_DONETYPE_CYCLE = 3
};

enum ch_ctrl_xtype {
	CH_CTRL_XTYPE_DISABLE = 0,
	CH_CTRL_XTYPE_CONTINUE = 1,
	CH_CTRL_XTYPE_WRAP = 2,
	CH_CTRL_XTYPE_FILL = 3
};

enum ch_trigincfg_mode {
	CH_TRIGINCFG_MODE_COMMAND = 0,
	CH_TRIGINCFG_MODE_DMA_FC = 2,
	CH_TRIGINCFG_MODE_PERIPH_FC = 3
};

enum ch_trigincfg_type {
	CH_TRIGINCFG_TYPE_SW = 0,
	CH_TRIGINCFG_TYPE_HW = 2,
	CH_TRIGINCFG_TYPE_INTERNAL = 3
};

enum ch_cfg_shareattr {
	SHAREATTR_NSH = 0,
	SHAREATTR_OSH = 2,
	SHAREATTR_ISH = 3
};

enum ch_cfg_memattr {
	MEMATTR_DEVICE = 0x00,
	MEMATTR_NC = 0x44,
	MEMATTR_WB = 0xff
};

/* Register-update words in the order selected by the slave header. */
struct d350_slave_cmd {
	__le32 header;
	__le32 ctrl;
	__le64 src_addr;
	__le64 dst_addr;
	__le32 xsize;
	__le32 xsizehi;
	__le32 src_transcfg;
	__le32 dst_transcfg;
	__le32 xaddrinc;
	__le32 trigincfg;
	__le64 link_addr;
} __packed;

/* An empty command changes only CTRL and the next-command pointer. */
struct d350_bridge_cmd {
	__le32 header;
	__le32 ctrl;
	__le64 link_addr;
} __packed;

struct d350_phase {
	u32 tag;
	u16 step;
	u16 index;
};

struct d350_hw_cmd {
	struct d350_slave_cmd *cmd;
	dma_addr_t dma;
	struct d350_bridge_cmd *bridge;
	dma_addr_t bridge_dma;
	dma_addr_t mem;
	u32 len;
	u32 residue;
};

struct d350_desc {
	struct virt_dma_desc vd;
	union {
		u32 command[16];
		struct d350_slave_cmd slave;
	};
	enum dma_transfer_direction direction;
	struct dma_slave_config config;
	dma_addr_t dev_addr;
	bool mapped;
	struct d350_phase *phases;
	size_t nphases;
	size_t ncmds;
	size_t bytes;
	u8 tsz;
	dma_addr_t buf_addr;
	bool cyclic;
	struct d350_hw_cmd cmds[] __counted_by(ncmds);
};

struct d350_chan {
	struct virt_dma_chan vc;
	struct d350_desc *desc;
	void __iomem *base;
	int irq;
	enum dma_status status;
	dma_cookie_t cookie;
	u32 residue;
	u32 req;
	u8 tsz;
	bool has_trig;
	bool has_wrap;
	bool coherent;
	struct dma_pool *cmd_pool;
	struct dma_slave_config config;
	bool configured;
};

struct d350 {
	struct dma_device dma;
	int nchan;
	int nreq;
	struct d350_chan channels[] __counted_by(nchan);
};

static inline struct d350_chan *to_d350_chan(struct dma_chan *chan)
{
	return container_of(chan, struct d350_chan, vc.chan);
}

static inline struct d350 *d350_chan_to_dmac(struct d350_chan *dch)
{
	return container_of(dch->vc.chan.device, struct d350, dma);
}

static inline struct d350_desc *to_d350_desc(struct virt_dma_desc *vd)
{
	return container_of(vd, struct d350_desc, vd);
}

static void d350_free_cmds(struct d350_chan *dch, struct d350_desc *desc)
{
	size_t i;

	for (i = 0; i < desc->ncmds; i++) {
		if (desc->cmds[i].cmd)
			dma_pool_free(dch->cmd_pool, desc->cmds[i].cmd,
				      desc->cmds[i].dma);
		if (desc->cmds[i].bridge)
			dma_pool_free(dch->cmd_pool, desc->cmds[i].bridge,
				      desc->cmds[i].bridge_dma);
	}
}

static struct d350_desc *d350_alloc_desc(struct d350_chan *dch,
					 size_t ncmds, bool ring)
{
	struct d350_desc *desc;
	size_t i;

	if (ncmds > D350_MAX_CMDS)
		return NULL;

	desc = kzalloc_flex(*desc, cmds, ncmds, GFP_NOWAIT);
	if (!desc)
		return NULL;
	desc->ncmds = ncmds;
	for (i = 0; i < ncmds; i++) {
		struct d350_hw_cmd *hw = &desc->cmds[i];

		/* The first linear command is loaded directly from CPU memory. */
		if (ring || i) {
			hw->cmd = dma_pool_alloc(dch->cmd_pool, GFP_NOWAIT,
						 &hw->dma);
			if (!hw->cmd)
				goto err_free;
		}
		if (!ring && i + 1 < ncmds) {
			hw->bridge = dma_pool_alloc(dch->cmd_pool, GFP_NOWAIT,
						    &hw->bridge_dma);
			if (!hw->bridge)
				goto err_free;
		}
	}

	return desc;

err_free:
	d350_free_cmds(dch, desc);
	kfree(desc);
	return NULL;
}

static void d350_unmap_peripheral(struct d350_chan *dch,
				  struct d350_desc *desc)
{
	bool tx = desc->direction == DMA_MEM_TO_DEV;
	enum dma_slave_buswidth width;

	if (!desc->mapped)
		return;

	width = tx ? desc->config.dst_addr_width : desc->config.src_addr_width;
	dma_unmap_resource(dch->vc.chan.device->dev, desc->dev_addr, width,
			   tx ? DMA_FROM_DEVICE : DMA_TO_DEVICE, 0);
	desc->mapped = false;
}

static void d350_desc_free(struct virt_dma_desc *vd)
{
	struct d350_desc *desc = to_d350_desc(vd);
	struct d350_chan *dch = to_d350_chan(vd->tx.chan);

	d350_unmap_peripheral(dch, desc);
	d350_free_cmds(dch, desc);
	kfree(desc->phases);
	kfree(desc);
}

static bool d350_buswidth_supported(u32 widths, enum dma_slave_buswidth width)
{
	return width < BITS_PER_TYPE(widths) && (widths & BIT(width));
}

static bool d350_slave_supported(struct d350_chan *dch)
{
	return dch->has_trig && d350_chan_to_dmac(dch)->nreq > 0;
}

static u32 d350_chan_widths(struct d350_chan *dch)
{
	struct dma_device *dma = dch->vc.chan.device;
	u32 widths = dma->src_addr_widths | dma->dst_addr_widths;

	return widths & GENMASK(min_t(unsigned int, BIT(dch->tsz),
				     BITS_PER_TYPE(widths) - 1), 1);
}

static void d350_device_caps(struct dma_chan *chan, struct dma_slave_caps *caps)
{
	struct d350_chan *dch = to_d350_chan(chan);
	u32 widths = d350_chan_widths(dch);

	caps->src_addr_widths &= widths;
	caps->dst_addr_widths &= widths;
	caps->min_burst = 1;
	caps->max_burst = FIELD_MAX(CH_CFG_MAXBURSTLEN) + 1;
	caps->max_sg_burst = D350_MAX_CMDS;
	if (!d350_slave_supported(dch))
		caps->directions &= ~(BIT(DMA_MEM_TO_DEV) | BIT(DMA_DEV_TO_MEM));
}

static int d350_device_config(struct dma_chan *chan,
			      struct dma_slave_config *config)
{
	struct d350_chan *dch = to_d350_chan(chan);

	if (!d350_slave_supported(dch))
		return -EOPNOTSUPP;
	if (config->peripheral_size || config->device_fc)
		return -EOPNOTSUPP;

	guard(spinlock_irqsave)(&dch->vc.lock);

	/* The prep callback, not config.direction, selects the endpoint. */
	dch->config = *config;
	dch->configured = true;

	return 0;
}

static struct dma_chan *d350_of_xlate(struct of_phandle_args *dma_spec,
				      struct of_dma *ofdma)
{
	struct d350 *dmac = ofdma->of_dma_data;
	struct d350_chan *dch;
	struct dma_chan *chan;
	struct dma_chan *candidate;
	u32 req;

	if (dma_spec->args_count != 1) {
		dev_err(dmac->dma.dev, "dma phandle must have one argument\n");
		return NULL;
	}

	req = dma_spec->args[0];
	if (req >= dmac->nreq) {
		dev_err(dmac->dma.dev, "invalid DMA request %u, have %d\n",
			req, dmac->nreq);
		return NULL;
	}

	/* Only registered channels are eligible, including with a channel mask. */
	list_for_each_entry(candidate, &dmac->dma.channels, device_node) {
		dch = to_d350_chan(candidate);
		if (!dch->has_trig)
			continue;

		chan = dma_get_slave_channel(candidate);
		if (chan) {
			dch->req = req;
			return chan;
		}
	}

	dev_err(dmac->dma.dev, "no free channel with trigger support\n");

	return NULL;
}

static u32 d350_device_transcfg(u32 maxburst)
{
	return FIELD_PREP(CH_CFG_MAXBURSTLEN, maxburst - 1) |
	       FIELD_PREP(CH_CFG_SHAREATTR, SHAREATTR_OSH) |
	       FIELD_PREP(CH_CFG_MEMATTR, MEMATTR_DEVICE);
}

static int d350_slave_params(struct d350_chan *dch,
			     struct d350_desc *desc, dma_addr_t *dev_dma_addr,
			     enum dma_slave_buswidth *width, u32 *maxburst)
{
	struct dma_slave_config *config = &desc->config;
	struct device *dev = dch->vc.chan.device->dev;
	bool tx = desc->direction == DMA_MEM_TO_DEV;
	phys_addr_t addr;
	u32 window;

	scoped_guard(spinlock_irqsave, &dch->vc.lock) {
		if (!dch->configured)
			return -EINVAL;
		*config = dch->config;
	}

	if (dch->req >= d350_chan_to_dmac(dch)->nreq)
		return -EINVAL;

	*width = tx ? config->dst_addr_width : config->src_addr_width;
	*maxburst = tx ? config->dst_maxburst : config->src_maxburst;
	addr = tx ? config->dst_addr : config->src_addr;
	window = tx ? config->dst_port_window_size : config->src_port_window_size;
	if (!d350_buswidth_supported(d350_chan_widths(dch), *width) ||
	    !*maxburst || *maxburst > FIELD_MAX(CH_CFG_MAXBURSTLEN) + 1)
		return -EINVAL;
	if (window)
		return -EOPNOTSUPP;

	desc->dev_addr = dma_map_resource(dev, addr, *width,
					  tx ? DMA_FROM_DEVICE : DMA_TO_DEVICE, 0);
	if (dma_mapping_error(dev, desc->dev_addr))
		return -ENOMEM;

	desc->mapped = true;
	*dev_dma_addr = desc->dev_addr;

	return 0;
}

static void d350_fill_slave_cmd(struct d350_chan *dch, struct d350_desc *desc,
				struct d350_slave_cmd *cmd,
				dma_addr_t mem, dma_addr_t dev_dma_addr,
				size_t len, bool link, dma_addr_t link_addr,
				enum dma_transfer_direction direction,
				enum dma_slave_buswidth width, u32 maxburst,
				enum ch_ctrl_donetype donetype)
{
	bool mem_to_dev = direction == DMA_MEM_TO_DEV;
	dma_addr_t src_addr = mem_to_dev ? mem : dev_dma_addr;
	dma_addr_t dst_addr = mem_to_dev ? dev_dma_addr : mem;
	u16 xsize;
	u16 xsizehi;
	u32 devcfg;
	u32 memcfg;
	u32 trigcfg;
	u32 header;
	u32 ctrl;

	desc->tsz = __ffs(width);
	xsize = lower_16_bits(len >> desc->tsz);
	xsizehi = upper_16_bits(len >> desc->tsz);
	devcfg = d350_device_transcfg(maxburst);
	memcfg = dch->coherent ? TRANSCFG_WB : TRANSCFG_NC;

	trigcfg = FIELD_PREP(CH_TRIGINCFG_BLKSIZE, maxburst - 1) |
		  FIELD_PREP(CH_TRIGINCFG_MODE, CH_TRIGINCFG_MODE_DMA_FC) |
		  FIELD_PREP(CH_TRIGINCFG_TYPE, CH_TRIGINCFG_TYPE_HW) |
		  FIELD_PREP(CH_TRIGINCFG_SEL, dch->req);

	header = LINK_CTRL | LINK_SRCADDR | LINK_SRCADDRHI | LINK_DESADDR |
		 LINK_DESADDRHI | LINK_XSIZE | LINK_XSIZEHI | LINK_SRCTRANSCFG |
		 LINK_DESTRANSCFG | LINK_XADDRINC | LINK_LINKADDR |
		 LINK_LINKADDRHI |
		 (mem_to_dev ? LINK_DESTRIGINCFG : LINK_SRCTRIGINCFG);
	ctrl = (mem_to_dev ? CH_CTRL_USEDESTRIGIN : CH_CTRL_USESRCTRIGIN) |
	       FIELD_PREP(CH_CTRL_TRANSIZE, desc->tsz) |
	       FIELD_PREP(CH_CTRL_XTYPE, CH_CTRL_XTYPE_CONTINUE) |
	       FIELD_PREP(CH_CTRL_DONETYPE, donetype);

	cmd->header = cpu_to_le32(header);
	cmd->ctrl = cpu_to_le32(ctrl);
	cmd->src_addr = cpu_to_le64(src_addr);
	cmd->dst_addr = cpu_to_le64(dst_addr);
	cmd->xsize = cpu_to_le32(FIELD_PREP(CH_XY_SRC, xsize) |
			       FIELD_PREP(CH_XY_DES, xsize));
	cmd->xsizehi = cpu_to_le32(FIELD_PREP(CH_XY_SRC, xsizehi) |
				 FIELD_PREP(CH_XY_DES, xsizehi));
	cmd->src_transcfg = cpu_to_le32(mem_to_dev ? memcfg : devcfg);
	cmd->dst_transcfg = cpu_to_le32(mem_to_dev ? devcfg : memcfg);
	cmd->xaddrinc = cpu_to_le32(mem_to_dev ?
		FIELD_PREP(CH_XY_SRC, 1) : FIELD_PREP(CH_XY_DES, 1));
	cmd->trigincfg = cpu_to_le32(trigcfg);
	cmd->link_addr = cpu_to_le64(link_addr | (link ? CH_LINKADDR_EN : 0));
}

static int d350_phase_cmp(const void *a, const void *b)
{
	const struct d350_phase *pa = a;
	const struct d350_phase *pb = b;

	return (pa->tag > pb->tag) - (pa->tag < pb->tag);
}

static int d350_build_phases(struct d350_desc *desc)
{
	size_t i;
	size_t n = 0;

	desc->nphases = 2 * desc->ncmds - 1;
	desc->phases = kmalloc_array(desc->nphases, sizeof(*desc->phases),
				     GFP_NOWAIT);
	if (!desc->phases)
		return -ENOMEM;

	for (i = 0; i < desc->ncmds; i++) {
		struct d350_hw_cmd *hw = &desc->cmds[i];

		if (i) {
			desc->phases[n++] = (struct d350_phase) {
				.tag = lower_32_bits(hw->dma) | CH_LINKADDR_EN,
				.step = 2 * i,
				.index = i,
			};
		}
		desc->phases[n++] = (struct d350_phase) {
			.tag = hw->bridge ?
				lower_32_bits(hw->bridge_dma) | CH_LINKADDR_EN : 0,
			.step = 2 * i + 1,
			.index = i,
		};
	}

	/* Use one atomic APB word and reject low-word aliases. */
	sort(desc->phases, desc->nphases, sizeof(*desc->phases),
	     d350_phase_cmp, NULL);
	for (i = 1; i < desc->nphases; i++) {
		if (desc->phases[i - 1].tag == desc->phases[i].tag)
			return -EINVAL;
	}

	return 0;
}

static struct dma_async_tx_descriptor *
d350_prep_slave_sg(struct dma_chan *dchan, struct scatterlist *sgl,
		   unsigned int sg_len,
		   enum dma_transfer_direction direction,
		   unsigned long flags, void *context)
{
	struct d350_chan *dch = to_d350_chan(dchan);
	struct d350_desc setup = { .direction = direction };
	enum dma_slave_buswidth width;
	struct d350_desc *desc;
	dma_addr_t dev_dma_addr;
	struct scatterlist *sg;
	size_t bytes = 0;
	u32 maxburst;
	unsigned int i;

	if (!is_slave_direction(direction) || !sg_len || sg_len > D350_MAX_CMDS)
		return NULL;
	if (d350_slave_params(dch, &setup, &dev_dma_addr, &width, &maxburst))
		return NULL;

	for_each_sg(sgl, sg, sg_len, i) {
		size_t len = sg_dma_len(sg);

		if (!len || (len >> __ffs(width)) > U32_MAX ||
		    !IS_ALIGNED(len | sg_dma_address(sg) | dev_dma_addr, width) ||
		    check_add_overflow(bytes, len, &bytes) || bytes > U32_MAX)
			goto err_unmap;
	}

	desc = d350_alloc_desc(dch, sg_len, false);
	if (!desc)
		goto err_unmap;
	desc->direction = direction;
	desc->config = setup.config;
	desc->dev_addr = setup.dev_addr;
	desc->mapped = true;
	desc->bytes = bytes;

	for_each_sg(sgl, sg, sg_len, i) {
		struct d350_hw_cmd *hw = &desc->cmds[i];
		struct d350_slave_cmd *cmd = i ? hw->cmd : &desc->slave;
		size_t len = sg_dma_len(sg);
		bool link = i + 1 < sg_len;

		bytes -= len;
		hw->mem = sg_dma_address(sg);
		hw->len = len;
		hw->residue = bytes;
		d350_fill_slave_cmd(dch, desc, cmd, hw->mem, dev_dma_addr,
				    len, link, link ? hw->bridge_dma : 0,
				    direction, width, maxburst, link ?
				    CH_CTRL_DONETYPE_NONE : CH_CTRL_DONETYPE_CMD);
		if (link) {
			dma_addr_t next = desc->cmds[i + 1].dma;

			/* No transfer, trigger, count update, or extra DONE event. */
			hw->bridge->header = cpu_to_le32(LINK_CTRL |
					LINK_LINKADDR | LINK_LINKADDRHI);
			hw->bridge->ctrl = 0;
			hw->bridge->link_addr = cpu_to_le64(next | CH_LINKADDR_EN);
		}
	}
	if (d350_build_phases(desc))
		goto err_free;

	return vchan_tx_prep(&dch->vc, &desc->vd, flags);

err_free:
	d350_free_cmds(dch, desc);
	kfree(desc->phases);
	kfree(desc);
err_unmap:
	d350_unmap_peripheral(dch, &setup);
	return NULL;
}

static struct dma_async_tx_descriptor *
d350_prep_dma_cyclic(struct dma_chan *dchan, dma_addr_t buf_addr,
		     size_t buf_len, size_t period_len,
		     enum dma_transfer_direction direction, unsigned long flags)
{
	struct d350_chan *dch = to_d350_chan(dchan);
	struct d350_desc setup = { .direction = direction };
	struct d350_desc *desc;
	enum dma_slave_buswidth width;
	enum ch_ctrl_donetype donetype;
	dma_addr_t dev_dma_addr;
	dma_addr_t end;
	size_t periods;
	size_t period;
	u32 maxburst;

	if (!buf_len || !period_len || buf_len % period_len ||
	    buf_len > U32_MAX || !is_slave_direction(direction))
		return NULL;
	periods = buf_len / period_len;
	if (periods > D350_MAX_CMDS ||
	    check_add_overflow(buf_addr, (dma_addr_t)buf_len, &end) ||
	    upper_32_bits(buf_addr) != upper_32_bits(end))
		return NULL;
	if (d350_slave_params(dch, &setup, &dev_dma_addr, &width, &maxburst))
		return NULL;
	if (!IS_ALIGNED(buf_addr | dev_dma_addr | period_len, width))
		goto err_unmap;

	desc = d350_alloc_desc(dch, periods, true);
	if (!desc)
		goto err_unmap;
	desc->direction = direction;
	desc->config = setup.config;
	desc->dev_addr = setup.dev_addr;
	desc->mapped = true;
	desc->bytes = buf_len;
	desc->cyclic = true;
	desc->buf_addr = buf_addr;
	donetype = flags & DMA_PREP_INTERRUPT ?
		CH_CTRL_DONETYPE_CMD : CH_CTRL_DONETYPE_NONE;

	for (period = 0; period < periods; period++) {
		dma_addr_t mem = buf_addr + period * period_len;
		dma_addr_t next = desc->cmds[(period + 1) % periods].dma;

		d350_fill_slave_cmd(dch, desc, desc->cmds[period].cmd, mem,
				    dev_dma_addr, period_len, true, next,
				    direction, width, maxburst, donetype);
	}
	desc->slave = *desc->cmds[0].cmd;

	return vchan_tx_prep(&dch->vc, &desc->vd, flags);

err_unmap:
	d350_unmap_peripheral(dch, &setup);
	return NULL;
}

static struct dma_async_tx_descriptor *d350_prep_memcpy(struct dma_chan *chan,
		dma_addr_t dest, dma_addr_t src, size_t len, unsigned long flags)
{
	struct d350_chan *dch = to_d350_chan(chan);
	struct d350_desc *desc;
	u16 xsize;
	u16 xsizehi;
	u32 *cmd;

	desc = d350_alloc_desc(dch, 0, false);
	if (!desc)
		return NULL;

	desc->bytes = len;
	desc->tsz = __ffs(len | dest | src | (1 << dch->tsz));
	xsize = lower_16_bits(len >> desc->tsz);
	xsizehi = upper_16_bits(len >> desc->tsz);

	cmd = desc->command;
	cmd[0] = LINK_CTRL | LINK_SRCADDR | LINK_SRCADDRHI | LINK_DESADDR |
		 LINK_DESADDRHI | LINK_XSIZE | LINK_XSIZEHI | LINK_SRCTRANSCFG |
		 LINK_DESTRANSCFG | LINK_XADDRINC | LINK_LINKADDR;

	cmd[1] = FIELD_PREP(CH_CTRL_TRANSIZE, desc->tsz) |
		 FIELD_PREP(CH_CTRL_XTYPE, CH_CTRL_XTYPE_CONTINUE) |
		 FIELD_PREP(CH_CTRL_DONETYPE, CH_CTRL_DONETYPE_CMD);

	cmd[2] = lower_32_bits(src);
	cmd[3] = upper_32_bits(src);
	cmd[4] = lower_32_bits(dest);
	cmd[5] = upper_32_bits(dest);
	cmd[6] = FIELD_PREP(CH_XY_SRC, xsize) | FIELD_PREP(CH_XY_DES, xsize);
	cmd[7] = FIELD_PREP(CH_XY_SRC, xsizehi) | FIELD_PREP(CH_XY_DES, xsizehi);
	cmd[8] = dch->coherent ? TRANSCFG_WB : TRANSCFG_NC;
	cmd[9] = dch->coherent ? TRANSCFG_WB : TRANSCFG_NC;
	cmd[10] = FIELD_PREP(CH_XY_SRC, 1) | FIELD_PREP(CH_XY_DES, 1);
	cmd[11] = 0;

	return vchan_tx_prep(&dch->vc, &desc->vd, flags);
}

static struct dma_async_tx_descriptor *d350_prep_memset(struct dma_chan *chan,
		dma_addr_t dest, int value, size_t len, unsigned long flags)
{
	struct d350_chan *dch = to_d350_chan(chan);
	struct d350_desc *desc;
	u16 xsize;
	u16 xsizehi;
	u32 *cmd;

	desc = d350_alloc_desc(dch, 0, false);
	if (!desc)
		return NULL;

	desc->bytes = len;
	desc->tsz = __ffs(len | dest | (1 << dch->tsz));
	xsize = lower_16_bits(len >> desc->tsz);
	xsizehi = upper_16_bits(len >> desc->tsz);

	cmd = desc->command;
	cmd[0] = LINK_CTRL | LINK_DESADDR | LINK_DESADDRHI |
		 LINK_XSIZE | LINK_XSIZEHI | LINK_DESTRANSCFG |
		 LINK_XADDRINC | LINK_FILLVAL | LINK_LINKADDR;

	cmd[1] = FIELD_PREP(CH_CTRL_TRANSIZE, desc->tsz) |
		 FIELD_PREP(CH_CTRL_XTYPE, CH_CTRL_XTYPE_FILL) |
		 FIELD_PREP(CH_CTRL_DONETYPE, CH_CTRL_DONETYPE_CMD);

	cmd[2] = lower_32_bits(dest);
	cmd[3] = upper_32_bits(dest);
	cmd[4] = FIELD_PREP(CH_XY_DES, xsize);
	cmd[5] = FIELD_PREP(CH_XY_DES, xsizehi);
	cmd[6] = dch->coherent ? TRANSCFG_WB : TRANSCFG_NC;
	cmd[7] = FIELD_PREP(CH_XY_DES, 1);
	cmd[8] = (u8)value * 0x01010101;
	cmd[9] = 0;

	return vchan_tx_prep(&dch->vc, &desc->vd, flags);
}

static int d350_pause(struct dma_chan *chan)
{
	struct d350_chan *dch = to_d350_chan(chan);

	guard(spinlock_irqsave)(&dch->vc.lock);

	if (dch->status == DMA_IN_PROGRESS) {
		writel_relaxed(CH_CMD_PAUSE, dch->base + CH_CMD);
		dch->status = DMA_PAUSED;
	}

	return 0;
}

static int d350_resume(struct dma_chan *chan)
{
	struct d350_chan *dch = to_d350_chan(chan);

	guard(spinlock_irqsave)(&dch->vc.lock);

	if (dch->status == DMA_PAUSED) {
		writel_relaxed(CH_CMD_RESUME, dch->base + CH_CMD);
		dch->status = DMA_IN_PROGRESS;
	}

	return 0;
}

static u32 d350_get_residue(struct d350_chan *dch)
{
	u32 res, xsize, xsizehi, hi_new;
	int retries = 3; /* 1st time unlucky, 2nd improbable, 3rd just broken */

	hi_new = readl_relaxed(dch->base + CH_XSIZEHI);
	do {
		xsizehi = hi_new;
		xsize = readl_relaxed(dch->base + CH_XSIZE);
		hi_new = readl_relaxed(dch->base + CH_XSIZEHI);
	} while (xsizehi != hi_new && --retries);

	res = FIELD_GET(CH_XY_DES, xsize);
	res |= FIELD_GET(CH_XY_DES, xsizehi) << 16;

	return res << dch->desc->tsz;
}

static const struct d350_phase *d350_read_phase(struct d350_chan *dch)
{
	struct d350_desc *desc = dch->desc;
	struct d350_phase key = { .tag = readl(dch->base + CH_LINKADDR) };

	return bsearch(&key, desc->phases, desc->nphases,
		       sizeof(*desc->phases), d350_phase_cmp);
}

static bool d350_get_sg_residue(struct d350_chan *dch, u32 *residue)
{
	struct d350_desc *desc = dch->desc;
	const struct d350_phase *before;
	const struct d350_phase *after;
	const struct d350_hw_cmd *hw;
	u32 reg = desc->direction == DMA_MEM_TO_DEV ? CH_SRCADDR : CH_DESADDR;
	u32 offset;

	before = d350_read_phase(dch);
	if (!before)
		return false;
	hw = &desc->cmds[before->index];
	/* PRE: the payload is still loading and cannot yet have transferred. */
	if (!(before->step & 1)) {
		*residue = hw->len + hw->residue;
		return true;
	}

	/* Ordered reads bracket a memory-side AR/AW address with phase tags. */
	offset = readl(dch->base + reg) - lower_32_bits(hw->mem);
	after = d350_read_phase(dch);
	if (!after || after->step < before->step)
		return false;
	if (after != before) {
		/* A later payload's start was crossed inside this read window. */
		hw = &desc->cmds[after->index];
		*residue = hw->len + hw->residue;
		return true;
	}

	/* Each segment is shorter than 4 GiB, even when its address crosses it. */
	if (offset > hw->len)
		return false;
	*residue = hw->len - offset + hw->residue;

	return true;
}

static int d350_terminate_all(struct dma_chan *chan)
{
	struct d350_chan *dch = to_d350_chan(chan);
	LIST_HEAD(list);

	guard(spinlock_irqsave)(&dch->vc.lock);

	writel_relaxed(CH_CMD_STOP, dch->base + CH_CMD);
	if (dch->desc) {
		if (dch->status != DMA_ERROR)
			vchan_terminate_vdesc(&dch->desc->vd);
		dch->desc = NULL;
	}
	dch->status = DMA_COMPLETE;
	vchan_get_all_descriptors(&dch->vc, &list);
	list_splice_tail(&list, &dch->vc.desc_terminated);
	return 0;
}

static void d350_wait_for_stop(struct d350_chan *dch)
{
	u32 cmd;
	int ret;

	/*
	 * STOPCMD can read as zero when a stop request is ignored. ENABLECMD
	 * must also be clear before old descriptors and mappings can be freed.
	 * The initial timeout only triggers a warning; keep waiting rather than
	 * returning while hardware may still access those resources.
	 */
	ret = readl_poll_timeout(dch->base + CH_CMD, cmd,
				 !(cmd & (CH_CMD_ENABLE | CH_CMD_STOP)),
				 10, D350_STOP_TIMEOUT_US);
	if (ret) {
		dev_warn(dch->vc.chan.device->dev,
			 "channel %d stop delayed (CMD=%#x); waiting for hardware\n",
			 dch->vc.chan.chan_id, cmd);
		readl_poll_timeout(dch->base + CH_CMD, cmd,
				   !(cmd & (CH_CMD_ENABLE | CH_CMD_STOP)),
				   1000, 0);
	}
}

static void d350_synchronize(struct dma_chan *chan)
{
	struct d350_chan *dch = to_d350_chan(chan);

	/* Wait for hardware before synchronizing IRQs and callbacks. */
	d350_wait_for_stop(dch);
	synchronize_irq(dch->irq);
	vchan_synchronize(&dch->vc);
}

static u32 d350_desc_bytes(struct d350_desc *desc)
{
	return desc->bytes;
}

static bool d350_get_cyclic_residue(struct d350_chan *dch, u32 *residue)
{
	struct d350_desc *desc = dch->desc;
	u32 reg = desc->direction == DMA_MEM_TO_DEV ? CH_SRCADDR : CH_DESADDR;
	u32 offset;

	/* Preparation keeps the whole buffer, including its end, in one window. */
	offset = readl(dch->base + reg) - lower_32_bits(desc->buf_addr);
	if (offset > desc->bytes)
		return false;
	*residue = desc->bytes - offset;
	return true;
}

static bool d350_get_active_residue(struct d350_chan *dch, u32 *residue)
{
	if (dch->desc->cyclic)
		return d350_get_cyclic_residue(dch, residue);
	if (dch->desc->ncmds)
		return d350_get_sg_residue(dch, residue);

	*residue = d350_get_residue(dch);
	return true;
}

static enum dma_status d350_tx_status(struct dma_chan *chan, dma_cookie_t cookie,
				      struct dma_tx_state *state)
{
	struct d350_chan *dch = to_d350_chan(chan);
	struct virt_dma_desc *vd;
	enum dma_status status;
	u32 residue = 0;

	status = dma_cookie_status(chan, cookie, state);

	scoped_guard(spinlock_irqsave, &dch->vc.lock) {
		if (cookie == dch->cookie) {
			status = dch->status;
			residue = dch->residue;
			if ((status == DMA_IN_PROGRESS || status == DMA_PAUSED) &&
			    !d350_get_active_residue(dch, &residue)) {
				/* Invalid samples violate the prepared-chain contract. */
				status = DMA_ERROR;
				residue = d350_desc_bytes(dch->desc);
			}
		} else {
			vd = vchan_find_queued_desc(&dch->vc, cookie);
			if (vd) {
				residue = d350_desc_bytes(to_d350_desc(vd));
			} else if (status == DMA_IN_PROGRESS) {
				/* Somebody else terminated it? */
				status = DMA_ERROR;
			}
		}
	}

	dma_set_residue(state, residue);
	return status;
}

static void d350_load_mem_cmd(struct d350_chan *dch)
{
	u32 *reg;
	u32 hdr;

	hdr = dch->desc->command[0];
	reg = &dch->desc->command[1];

	if (hdr & LINK_INTREN)
		writel_relaxed(*reg++, dch->base + CH_INTREN);
	if (hdr & LINK_CTRL)
		writel_relaxed(*reg++, dch->base + CH_CTRL);
	if (hdr & LINK_SRCADDR)
		writel_relaxed(*reg++, dch->base + CH_SRCADDR);
	if (hdr & LINK_SRCADDRHI)
		writel_relaxed(*reg++, dch->base + CH_SRCADDRHI);
	if (hdr & LINK_DESADDR)
		writel_relaxed(*reg++, dch->base + CH_DESADDR);
	if (hdr & LINK_DESADDRHI)
		writel_relaxed(*reg++, dch->base + CH_DESADDRHI);
	if (hdr & LINK_XSIZE)
		writel_relaxed(*reg++, dch->base + CH_XSIZE);
	if (hdr & LINK_XSIZEHI)
		writel_relaxed(*reg++, dch->base + CH_XSIZEHI);
	if (hdr & LINK_SRCTRANSCFG)
		writel_relaxed(*reg++, dch->base + CH_SRCTRANSCFG);
	if (hdr & LINK_DESTRANSCFG)
		writel_relaxed(*reg++, dch->base + CH_DESTRANSCFG);
	if (hdr & LINK_XADDRINC)
		writel_relaxed(*reg++, dch->base + CH_XADDRINC);
	if (hdr & LINK_FILLVAL)
		writel_relaxed(*reg++, dch->base + CH_FILLVAL);
	if (hdr & LINK_SRCTRIGINCFG)
		writel_relaxed(*reg++, dch->base + CH_SRCTRIGINCFG);
	if (hdr & LINK_DESTRIGINCFG)
		writel_relaxed(*reg++, dch->base + CH_DESTRIGINCFG);
	if (hdr & LINK_AUTOCFG)
		writel_relaxed(*reg++, dch->base + CH_AUTOCFG);
	if (hdr & LINK_LINKADDR)
		writel_relaxed(*reg++, dch->base + CH_LINKADDR);
	if (hdr & LINK_LINKADDRHI)
		writel_relaxed(*reg++, dch->base + CH_LINKADDRHI);
}

static void d350_write_addr(struct d350_chan *dch, u32 reg, u64 addr)
{
	writel_relaxed(lower_32_bits(addr), dch->base + reg);
	writel_relaxed(upper_32_bits(addr), dch->base + reg + sizeof(u32));
}

static void d350_load_slave_cmd(struct d350_chan *dch)
{
	struct d350_desc *desc = dch->desc;
	const struct d350_slave_cmd *cmd = &desc->slave;
	u32 trig_reg;

	trig_reg = desc->direction == DMA_MEM_TO_DEV ?
		   CH_DESTRIGINCFG : CH_SRCTRIGINCFG;

	writel_relaxed(le32_to_cpu(cmd->ctrl), dch->base + CH_CTRL);
	d350_write_addr(dch, CH_SRCADDR, le64_to_cpu(cmd->src_addr));
	d350_write_addr(dch, CH_DESADDR, le64_to_cpu(cmd->dst_addr));
	writel_relaxed(le32_to_cpu(cmd->xsize), dch->base + CH_XSIZE);
	writel_relaxed(le32_to_cpu(cmd->xsizehi), dch->base + CH_XSIZEHI);
	writel_relaxed(le32_to_cpu(cmd->src_transcfg), dch->base + CH_SRCTRANSCFG);
	writel_relaxed(le32_to_cpu(cmd->dst_transcfg), dch->base + CH_DESTRANSCFG);
	writel_relaxed(le32_to_cpu(cmd->xaddrinc), dch->base + CH_XADDRINC);
	writel_relaxed(le32_to_cpu(cmd->trigincfg), dch->base + trig_reg);
	d350_write_addr(dch, CH_LINKADDR, le64_to_cpu(cmd->link_addr));
}

static void d350_start_next(struct d350_chan *dch)
{
	/* Preserve the failed cookie's status until the channel is terminated. */
	if (dch->status == DMA_ERROR)
		return;

	dch->desc = to_d350_desc(vchan_next_desc(&dch->vc));
	if (!dch->desc)
		return;

	list_del(&dch->desc->vd.node);
	dch->status = DMA_IN_PROGRESS;
	dch->cookie = dch->desc->vd.tx.cookie;
	dch->residue = d350_desc_bytes(dch->desc);

	if (is_slave_direction(dch->desc->direction))
		d350_load_slave_cmd(dch);
	else
		d350_load_mem_cmd(dch);

	/* Publish the coherent chain before hardware can fetch its first link. */
	dma_wmb();
	/* ENABLE also clears the previous command's DONE and ERR flags. */
	writel(CH_CMD_ENABLE, dch->base + CH_CMD);
}

static void d350_issue_pending(struct dma_chan *chan)
{
	struct d350_chan *dch = to_d350_chan(chan);

	guard(spinlock_irqsave)(&dch->vc.lock);

	if (vchan_issue_pending(&dch->vc) && !dch->desc)
		d350_start_next(dch);
}

static irqreturn_t d350_irq(int irq, void *data)
{
	struct d350_chan *dch = data;
	struct virt_dma_desc *vd;
	struct d350_desc *desc;
	u32 residue = 0;
	u32 ch_status;
	u32 irq_status;
	u32 errinfo = 0;

	/* Avoid contending on channels which did not raise this shared IRQ. */
	if (!(readl(dch->base + CH_STATUS) &
	      (CH_STAT_INTR_DONE | CH_STAT_INTR_ERR)))
		return IRQ_NONE;

	/* Re-read status under the lock before associating a descriptor. */
	guard(spinlock)(&dch->vc.lock);

	ch_status = readl(dch->base + CH_STATUS);
	irq_status = ch_status & (CH_STAT_INTR_DONE | CH_STAT_INTR_ERR);
	if (!irq_status)
		return IRQ_NONE;

	/* INTR bits are read-only; clearing W1C STAT_ERR also clears ERRINFO. */
	if (irq_status & CH_STAT_INTR_ERR)
		errinfo = readl_relaxed(dch->base + CH_ERRINFO);

	writel_relaxed(ch_status & (CH_STAT_DONE | CH_STAT_ERR),
		       dch->base + CH_STATUS);

	desc = dch->desc;
	if (!desc)
		return IRQ_HANDLED;

	vd = &desc->vd;
	if (irq_status & CH_STAT_INTR_ERR) {
		/* Fault/forced-writeback state has no guaranteed precise residue. */
		residue = d350_desc_bytes(desc);
		if (!desc->cyclic) {
			if (errinfo & (CH_ERRINFO_AXIRDPOISERR | CH_ERRINFO_AXIRDRESPERR))
				vd->tx_result.result = DMA_TRANS_READ_FAILED;
			else if (errinfo & CH_ERRINFO_AXIWRRESPERR)
				vd->tx_result.result = DMA_TRANS_WRITE_FAILED;
			else
				vd->tx_result.result = DMA_TRANS_ABORTED;
			vd->tx_result.residue = residue;
		}
		dch->status = DMA_ERROR;
		dch->residue = residue;
		dch->desc = NULL;
		if (desc->cyclic)
			vchan_terminate_vdesc(vd);
		else
			vchan_cookie_complete(vd);
	} else {
		if (desc->cyclic) {
			vchan_cyclic_callback(vd);
		} else {
			dch->status = DMA_COMPLETE;
			dch->residue = 0;
			dch->desc = NULL;
			vchan_cookie_complete(vd);
			d350_start_next(dch);
		}
	}

	return IRQ_HANDLED;
}

static int d350_alloc_chan_resources(struct dma_chan *chan)
{
	struct d350_chan *dch = to_d350_chan(chan);
	int ret;

	writel(CH_STAT_DONE | CH_STAT_ERR, dch->base + CH_STATUS);
	ret = request_irq(dch->irq, d350_irq, IRQF_SHARED,
			  vchan_chan_name(&dch->vc), dch);
	if (!ret)
		writel_relaxed(CH_INTREN_DONE | CH_INTREN_ERR, dch->base + CH_INTREN);

	return ret;
}

static void d350_free_chan_resources(struct dma_chan *chan)
{
	struct d350_chan *dch = to_d350_chan(chan);

	writel_relaxed(0, dch->base + CH_INTREN);
	d350_terminate_all(chan);
	d350_wait_for_stop(dch);

	writel(CH_STAT_DONE | CH_STAT_ERR, dch->base + CH_STATUS);
	free_irq(dch->irq, dch);
	vchan_synchronize(&dch->vc);
	vchan_free_chan_resources(&dch->vc);

	scoped_guard(spinlock_irqsave, &dch->vc.lock) {
		dch->req = U32_MAX;
		dch->configured = false;
	}
}

static int d350_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct reset_control *reset;
	struct clk *clk;
	struct d350 *dmac;
	void __iomem *base;
	u32 reg;
	int ret, nchan, dw, aw, r, p;
	bool coherent, memset;

	clk = devm_clk_get_optional_enabled(dev, NULL);
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk),
				     "failed to enable clock\n");

	reset = devm_reset_control_get_optional_exclusive_deasserted(dev, NULL);
	if (IS_ERR(reset))
		return dev_err_probe(dev, PTR_ERR(reset),
				     "failed to deassert reset\n");

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	reg = readl_relaxed(base + DMAINFO + IIDR);
	r = FIELD_GET(IIDR_VARIANT, reg);
	p = FIELD_GET(IIDR_REVISION, reg);
	if (FIELD_GET(IIDR_IMPLEMENTER, reg) != IMPLEMENTER_ARM ||
	    FIELD_GET(IIDR_PRODUCTID, reg) != PRODUCTID_DMA350)
		return dev_err_probe(dev, -ENODEV, "Not a DMA-350!");

	reg = readl_relaxed(base + DMAINFO + DMA_BUILDCFG0);
	nchan = FIELD_GET(DMA_CFG_NUM_CHANNELS, reg) + 1;
	dw = 1 << FIELD_GET(DMA_CFG_DATA_WIDTH, reg);
	aw = FIELD_GET(DMA_CFG_ADDR_WIDTH, reg) + 1;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(aw));
	if (ret)
		return dev_err_probe(dev, ret, "failed to set DMA mask\n");
	coherent = device_get_dma_attr(dev) == DEV_DMA_COHERENT;

	dmac = devm_kzalloc(dev, struct_size(dmac, channels, nchan), GFP_KERNEL);
	if (!dmac)
		return -ENOMEM;

	dmac->nchan = nchan;

	reg = readl_relaxed(base + DMAINFO + DMA_BUILDCFG1);
	dmac->nreq = min_t(u32, FIELD_GET(DMA_CFG_NUM_TRIGGER_IN, reg),
			   FIELD_MAX(CH_TRIGINCFG_SEL) + 1);

	dev_dbg(dev, "DMA-350 r%dp%d with %d channels, %d requests\n", r, p, dmac->nchan, dmac->nreq);

	dmac->dma.dev = dev;
	for (int i = min(dw, 16); i > 0; i /= 2) {
		dmac->dma.src_addr_widths |= BIT(i);
		dmac->dma.dst_addr_widths |= BIT(i);
	}
	dmac->dma.directions = BIT(DMA_MEM_TO_MEM);
	dmac->dma.descriptor_reuse = true;
	dmac->dma.residue_granularity = DMA_RESIDUE_GRANULARITY_BURST;
	dmac->dma.device_alloc_chan_resources = d350_alloc_chan_resources;
	dmac->dma.device_free_chan_resources = d350_free_chan_resources;
	dma_cap_set(DMA_MEMCPY, dmac->dma.cap_mask);
	dmac->dma.device_prep_dma_memcpy = d350_prep_memcpy;
	dmac->dma.device_prep_slave_sg = d350_prep_slave_sg;
	dmac->dma.device_prep_dma_cyclic = d350_prep_dma_cyclic;
	dmac->dma.device_pause = d350_pause;
	dmac->dma.device_resume = d350_resume;
	dmac->dma.device_terminate_all = d350_terminate_all;
	dmac->dma.device_synchronize = d350_synchronize;
	dmac->dma.device_tx_status = d350_tx_status;
	dmac->dma.device_issue_pending = d350_issue_pending;
	dmac->dma.device_config = d350_device_config;
	dmac->dma.device_caps = d350_device_caps;
	INIT_LIST_HEAD(&dmac->dma.channels);

	reg = readl_relaxed(base + DMANSECCTRL + NSEC_CTRL);
	writel_relaxed(reg | INTREN_ANYCHINTR_EN,
		       base + DMANSECCTRL + NSEC_CTRL);

	/* Advertise memset only if every usable channel supports wrap. */
	memset = true;
	for (int i = 0; i < nchan; i++) {
		struct d350_chan *dch = &dmac->channels[i];

		dch->base = base + DMACH(i);
		writel_relaxed(CH_CMD_CLEAR, dch->base + CH_CMD);

		reg = readl_relaxed(dch->base + CH_BUILDCFG1);
		if (!(FIELD_GET(CH_CFG_HAS_CMDLINK, reg))) {
			dev_warn(dev, "No command link support on channel %d\n", i);
			continue;
		}
		dch->irq = platform_get_irq(pdev, i);
		if (dch->irq < 0)
			return dev_err_probe(dev, dch->irq,
					     "Failed to get IRQ for channel %d\n", i);

		dch->has_wrap = FIELD_GET(CH_CFG_HAS_WRAP, reg);
		dch->has_trig = FIELD_GET(CH_CFG_HAS_TRIGIN, reg) &
				FIELD_GET(CH_CFG_HAS_TRIGSEL, reg);

		/* Fill is a special case of Wrap */
		memset &= dch->has_wrap;

		reg = readl_relaxed(dch->base + CH_BUILDCFG0);
		dch->tsz = FIELD_GET(CH_CFG_DATA_WIDTH, reg);

		reg = FIELD_PREP(CH_LINK_SHAREATTR, coherent ? SHAREATTR_ISH : SHAREATTR_OSH);
		reg |= FIELD_PREP(CH_LINK_MEMATTR, coherent ? MEMATTR_WB : MEMATTR_NC);
		writel_relaxed(reg, dch->base + CH_LINKATTR);

		dch->coherent = coherent;
		/* Request line 0 is valid, so it cannot mean unconfigured. */
		dch->req = U32_MAX;
		dch->cmd_pool = dmam_pool_create("dma350-cmd", dev,
						 sizeof(struct d350_slave_cmd),
						 SMP_CACHE_BYTES, 0);
		if (!dch->cmd_pool)
			return -ENOMEM;

		dch->vc.desc_free = d350_desc_free;
		vchan_init(&dch->vc, &dmac->dma);

		if (d350_slave_supported(dch)) {
			dma_cap_set(DMA_SLAVE, dmac->dma.cap_mask);
			dma_cap_set(DMA_CYCLIC, dmac->dma.cap_mask);
			dmac->dma.directions |= BIT(DMA_MEM_TO_DEV) |
						BIT(DMA_DEV_TO_MEM);
		}
	}

	if (memset) {
		dma_cap_set(DMA_MEMSET, dmac->dma.cap_mask);
		dmac->dma.device_prep_dma_memset = d350_prep_memset;
	}

	platform_set_drvdata(pdev, dmac);

	ret = dmaenginem_async_device_register(&dmac->dma);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to register DMA device\n");

	if (dev->of_node) {
		ret = devm_of_dma_controller_register(dev, dev->of_node,
						      d350_of_xlate, dmac);
		if (ret)
			return dev_err_probe(dev, ret,
					     "Failed to register OF DMA controller\n");
	}

	return 0;
}

static const struct of_device_id d350_of_match[] __maybe_unused = {
	{ .compatible = "arm,dma-350" },
	{}
};
MODULE_DEVICE_TABLE(of, d350_of_match);

static struct platform_driver d350_driver = {
	.driver = {
		.name = "arm-dma350",
		.of_match_table = of_match_ptr(d350_of_match),
	},
	.probe = d350_probe,
};
module_platform_driver(d350_driver);

MODULE_AUTHOR("Robin Murphy <robin.murphy@arm.com>");
MODULE_DESCRIPTION("Arm DMA-350 driver");
MODULE_LICENSE("GPL v2");
