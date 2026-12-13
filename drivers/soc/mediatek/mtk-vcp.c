// SPDX-License-Identifier: GPL-2.0-only

#include <linux/arm-smccc.h>
#include <linux/bitops.h>
#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iommu.h>
#include <linux/iopoll.h>
#include <linux/kfifo.h>
#include <linux/mailbox/mtk-vcp-mailbox.h>
#include <linux/mailbox_client.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/pm_runtime.h>
#include <linux/sizes.h>
#include <linux/soc/mediatek/mtk_sip_svc.h>
#include <linux/soc/mediatek/mtk-vcp.h>
#include <linux/string_choices.h>
#include <linux/unaligned.h>
#include <linux/videodev2.h>

#define VCP_TO_SPM_CLR		0x94
#define VCP_GIPC_SET		0x98
#define VCP_GIPC_HALT		BIT(17)
#define VCP_CORE_RESET		0x0
#define VCP_CORE_DRAM_ADDR	0x44
#define VCP_CORE_DRAM_SIZE	0x48
#define VCP_CORE_STATUS		0x70
#define VCP_CORE_HALTED		GENMASK(2, 0)
#define VCP_CORE_HART0_PC	0x80
#define VCP_CORE_HART0_LR	0x84
#define VCP_CORE_HART1_PC	0x160

#define VCP_RESET_ASSERT	2
#define VCP_RESET_RELEASE	3
#define VCP_READY_TIMEOUT_MS	4000
#define VCP_DRAM_WINDOW_SIZE	SZ_4M
#define VCP_DRAM_APERTURE_BASE	0x150000000ULL
#define VCP_DRAM_APERTURE_END	(VCP_DRAM_APERTURE_BASE + SZ_256M)
#define VCP_BOOT_APERTURE_BASE	0x106000000ULL
#define VCP_BOOT_APERTURE_END	(VCP_BOOT_APERTURE_BASE + SZ_32M)
#define VCP_BOOT_LOADER		0x4
#define VCP_BOOT_CODE		0xc
#define VCP_BOOT_DRAM		0x14

/* IPI 19 on VCP mailbox 3 reports READY from the codec firmware hart. */
#define VCP_READY_BIT		BIT(15)
#define VCP_READY_OFFSET	0x78

/* Firmware decoder messages occupy 18 words of mailbox 0 per direction. */
#define VCP_VDEC_REPLY_BIT	BIT(9)
#define VCP_VDEC_REPLY_OFFSET	0x48
#define VCP_VDEC_CHANNEL	1
#define VCP_VDEC_RESOURCE_CHANNEL	2
#define VCP_VDEC_INIT		0xa000
#define VCP_VDEC_START		0xa001
#define VCP_VDEC_DEINIT		0xa003
#define VCP_VDEC_RESET		0xa004
#define VCP_VDEC_SET_PARAM	0xa005
#define VCP_VDEC_FRAME_BUFFER	0xa007
#define VCP_VDEC_INIT_ACK	0xb000
#define VCP_VDEC_START_ACK	0xb001
#define VCP_VDEC_FRAME_BUFFER_ACK	0xb002
#define VCP_VDEC_DEINIT_ACK	0xb003
#define VCP_VDEC_RESET_ACK	0xb004
#define VCP_VDEC_SET_PARAM_ACK	0xb005
#define VCP_VDEC_PUT_FRAME	0xc000
#define VCP_VDEC_LOCK_CORE	0xc001
#define VCP_VDEC_UNLOCK_CORE	0xc002
#define VCP_VDEC_LOCK_LAT	0xc003
#define VCP_VDEC_UNLOCK_LAT	0xc004
#define VCP_VDEC_ALLOC		0xc005
#define VCP_VDEC_FREE		0xc006
#define VCP_VDEC_WAIT_IRQ	0xc007
#define VCP_VDEC_CHECK_CODEC	0xc009
#define VCP_VDEC_ALLOC_ACK	0xd005
#define VCP_VDEC_FREE_ACK	0xd006
#define VCP_VDEC_CHECK_CODEC_ACK	0xd008
#define VCP_VDEC_CODEC_H264	1
#define VCP_VDEC_CODEC_VP9	5
#define VCP_VDEC_MEM_SOFTWARE	0
#define VCP_VDEC_MEM_HARDWARE	1
#define VCP_VDEC_MEM_UBE	2
#define VCP_VDEC_MEM_SHARED	6
#define VCP_VDEC_SHM_SIZE	0x78000
#define VCP_VDEC_WORK_BUFFER_LIMIT	(SZ_128M + SZ_64M)
#define VCP_VDEC_PROP_OFFSET	0x200000
#define VCP_VDEC_LOG_OFFSET	0x200400
#define VCP_VDEC_FORMAT_COUNT	128
#define VCP_VDEC_RING_ENTRIES	64
#define VCP_VDEC_HW_CORE		0
#define VCP_VDEC_HW_LAT		1
#define VCP_VDEC_HW_COUNT	2
#define VCP_VDEC_IRQ_CFG	0xa4
#define VCP_VDEC_IRQ_SET	0x11
#define VCP_VDEC_IRQ_CLEAR	BIT(4)
#define VCP_VDEC_IRQ_SUCCESS	BIT(16)
#define VCP_VDEC_RACING_INFO	0x100
#define VCP_VDEC_RACING_WORDS	68
#define VCP_VDEC_CONTEXT_TOKEN	1
#define VCP_VDEC_SET_FRAME_SIZE	1
#define VCP_VDEC_SET_BUFFER_COUNT	10
#define VCP_VDEC_CODEC_CONFIG	BIT(21)
#define VCP_VDEC_INPUT_PUT_FRAME	2
#define VCP_VDEC_DRAIN		1
#define VCP_VDEC_UNSUPPORTED	BIT(2)

/* Encoder service on mailbox 2. The first 8 bytes are the transport header. */
#define VCP_VENC_REPLY_BIT	BIT(11)
#define VCP_VENC_REPLY_OFFSET	0x58
#define VCP_VENC_CHANNEL	3
#define VCP_VENC_SHM_OFFSET	0x78000
#define VCP_VENC_SHM_SIZE	SZ_32K
#define VCP_VENC_HEADER_OFFSET	(VCP_DRAM_WINDOW_SIZE - SZ_256K)
#define VCP_VENC_HEADER_SIZE	SZ_4K
#define VCP_VENC_PROP_OFFSET	0x200400
#define VCP_VENC_LOG_OFFSET	0x200c00
#define VCP_VENC_INIT		0x1000
#define VCP_VENC_SET_PARAM	0x1001
#define VCP_VENC_ENCODE		0x1002
#define VCP_VENC_DEINIT		0x1003
#define VCP_VENC_INIT_ACK	0x2000
#define VCP_VENC_SET_PARAM_ACK	0x2001
#define VCP_VENC_ENCODE_ACK	0x2002
#define VCP_VENC_DEINIT_ACK	0x2003
#define VCP_VENC_TRACE		0x2005
#define VCP_VENC_POWER_ON	0x3000
#define VCP_VENC_POWER_OFF	0x3001
#define VCP_VENC_PUT_BUFFER	0x3002
#define VCP_VENC_ALLOC		0x3003
#define VCP_VENC_FREE		0x3004
#define VCP_VENC_WAIT_IRQ	0x3005
#define VCP_VENC_POWER_ON_ACK	0x4000
#define VCP_VENC_PUT_BUFFER_ACK	0x4002
#define VCP_VENC_ALLOC_ACK	0x4003
#define VCP_VENC_FREE_ACK	0x4004
#define VCP_VENC_CHECK_CODEC	0x3006
#define VCP_VENC_CHECK_CODEC_ACK 0x4006
#define VCP_VENC_CODEC_H264	13
#define VCP_VENC_RING_ENTRIES	64
#define VCP_VENC_ENGINES	2
#define VCP_VENC_IRQ_STATUS	0x5c
#define VCP_VENC_IRQ_ACK	0x60
#define VCP_VENC_IRQ_MASK	GENMASK(5, 0)
#define VCP_VENC_MODE_HEADER	2
#define VCP_VENC_MODE_FRAME	3

struct mtk_vcp_vdec_packet {
	u32 channel;
	u32 length;
	u32 payload[16];
};

struct mtk_vcp_vdec_command {
	u32 command;
	u32 context;
	u32 address;
	u32 parameter;
};

struct mtk_vcp_vdec_start {
	u32 command;
	u32 context;
	u32 address;
	u32 stream_size;
	u32 buffer_size;
	u32 flags;
	u32 reserved;
};

struct mtk_vcp_vdec_param {
	struct mtk_vcp_vdec_command header;
	u32 data[12];
};

struct mtk_vcp_vdec_set_frame {
	struct mtk_vcp_vdec_command header;
	u64 token;
	u64 luma_dma;
	u64 chroma_dma;
	u64 metadata_dma;
	u32 metadata_size;
	u32 index;
	u32 reserved[2];
};

struct mtk_vcp_vdec_init {
	u32 command;
	u32 context;
	u32 reserved;
	u32 padding;
	u64 context_token;
};

struct mtk_vcp_vdec_ack {
	u32 command;
	u32 context;
	s32 status;
	u32 padding;
	u64 context_token;
	u32 address;
	u32 reserved;
};

struct mtk_vcp_vdec_mem {
	u32 command;
	u32 context;
	s32 status;
	u32 padding;
	u64 context_token;
	u32 type;
	u32 size;
	u64 iova;
	u64 pa;
	u64 token;
	u32 property_addr;
	u32 log_addr;
};

struct mtk_vcp_vdec_format {
	u32 fourcc;
	u32 type;
	u32 planes;
};

/* MT6983 factory firmware's shared video interface. */
struct mtk_vcp_vdec_frame_entry {
	u64 token;
	u64 timestamp;
	u32 flags;
};

struct mtk_vcp_vdec_frame_ring {
	struct mtk_vcp_vdec_frame_entry entries[VCP_VDEC_RING_ENTRIES];
	u32 read;
	u32 write;
	u32 count;
	u32 reserved;
};

struct mtk_vcp_vdec_vsi {
	struct {
		u64 tokens[VCP_VDEC_RING_ENTRIES];
		u32 read;
		u32 write;
		u32 count;
		u32 reserved;
	} free_bitstreams;
	struct mtk_vcp_vdec_frame_ring free_frames;
	struct mtk_vcp_vdec_frame_ring display;
	struct {
		u32 dpb_size;
		u32 changed;
		u64 bitstream_dma;
		u64 bitstream_fd;
		u64 frame_dma[VIDEO_MAX_PLANES];
		u64 frame_fd[VIDEO_MAX_PLANES];
		u64 bitstream_token;
		u64 frame_token;
		u32 planes;
		u32 index;
		u32 wait_key_frame;
		u32 error_map;
		u64 timestamp;
		u32 queued_frames;
	} dec;
	struct {
		u32 width;
		u32 height;
		u32 stride;
		u32 buffer_height;
		u32 plane_size[VIDEO_MAX_PLANES];
		u32 bitdepth;
		u32 layout;
		u32 fourcc;
	} pic;
	struct {
		u32 primaries;
		u32 transfer;
		u32 matrix;
		u32 display_x[3];
		u32 display_y[3];
		u32 white_x;
		u32 white_y;
		u32 max_luminance;
		u32 min_luminance;
		u32 max_content_light;
		u32 max_picture_light;
		u32 hdr;
		u32 full_range;
	} color_desc;
	struct v4l2_rect crop;
	struct mtk_vcp_vdec_format formats[VCP_VDEC_FORMAT_COUNT];
	struct {
		u32 fourcc;
		u32 profile;
		u32 level;
		struct v4l2_frmsize_stepwise stepwise;
	} frame_sizes[VCP_VDEC_FORMAT_COUNT];
	u32 aspect_ratio;
	u32 fix_buffers;
	u32 fix_buffers_svp;
	u32 interlacing;
	u32 codec_type;
	u8 crc_path[256];
	u8 golden_path[256];
	u8 input_driven;
	u8 ipi_blocked;
	s32 metadata_fd;
	u64 metadata_dma;
	u32 metadata_size;
};

struct mtk_vcp_vdec_engine {
	struct device *dev;
	struct clk_bulk_data *clocks;
	void __iomem *regs;
	void __iomem *racing;
	struct completion finished;
	atomic_t irq_armed;
	int clock_count;
	int irq;
	unsigned int completed;
	u32 irq_status;
};

struct mtk_vcp_vdec_buffer {
	struct list_head entry;
	struct device *dev;
	dma_addr_t dma;
	void *data;
	size_t size;
	u32 type;
};

struct mtk_vcp_vdec_session {
	struct mtk_vcp *vcp;
	struct mtk_vcp_vdec_vsi *vsi;
	const struct mtk_vcp_vdec_ops *ops;
	void *ops_data;
	struct mbox_client client;
	struct mbox_chan *channel;
	struct completion received;
	struct mtk_vcp_vdec_engine *engines[VCP_VDEC_HW_COUNT];
	struct dma_buf *streams[MTK_VCP_VDEC_MAX_BUFFERS];
	struct dma_buf *frames[MTK_VCP_VDEC_MAX_BUFFERS];
	struct list_head buffers;
	size_t buffer_bytes;
	dma_addr_t dma;
	u64 context_token;
	u32 address;
	u32 codec;
	u32 latency_jobs;
	bool overflow;
	bool instance_active;
	bool larb_powered;
	DECLARE_KFIFO(replies, struct mtk_vcp_vdec_packet, 8);
};

static_assert(sizeof(struct mtk_vcp_vdec_packet) == 72);
static_assert(sizeof(struct mtk_vcp_vdec_start) == 28);
static_assert(sizeof(struct mtk_vcp_vdec_param) == 64);
static_assert(sizeof(struct mtk_vcp_vdec_set_frame) == 64);
static_assert(sizeof(struct mtk_vcp_vdec_init) == 24);
static_assert(sizeof(struct mtk_vcp_vdec_ack) == 32);
static_assert(sizeof(struct mtk_vcp_vdec_mem) == 64);
static_assert(offsetof(struct mtk_vcp_vdec_vsi, dec) == 0xe30);
static_assert(offsetof(struct mtk_vcp_vdec_vsi, pic) == 0xef8);
static_assert(offsetof(struct mtk_vcp_vdec_vsi, input_driven) == 0x299c);
static_assert(offsetof(struct mtk_vcp_vdec_vsi, metadata_fd) == 0x29a0);

enum mtk_vcp_clk_id {
	VCP_CLK_MMUP,
	VCP_CLK_PLL,
	VCP_CLK_REF,
	VCP_NUM_CLOCKS,
};

struct mtk_vcp {
	struct device *dev;
	struct device *core_larb;
	struct clk_bulk_data clocks[VCP_NUM_CLOCKS];
	struct mbox_client ready_client;
	struct mbox_chan *ready_chan;
	struct completion ready;
	void __iomem *cfg;
	void __iomem *core;
	void __iomem *tcm;
	void *boot_tcm;
	void *dma_base;
	dma_addr_t dma;
	struct iommu_domain *boot_domain;
	struct mtk_vcp_vdec_session *quarantined;
	struct mtk_vcp_venc_session *quarantined_venc;
	atomic_t codec_active;
	u32 generation;
	dma_addr_t boot_iova;
	size_t boot_size;
	u32 tcm_size;
	bool dma_unsafe;
	bool clocks_enabled;
	bool awaiting_ready;
};

static int mtk_vcp_halt_and_reset(struct mtk_vcp *vcp);
static int mtk_vcp_restart(struct mtk_vcp *vcp);

static u32 mtk_vcp_pack_iova(dma_addr_t addr)
{
	return lower_32_bits(addr) | upper_32_bits(addr);
}

static irqreturn_t mtk_vcp_vdec_irq(int irq, void *data)
{
	struct mtk_vcp_vdec_engine *engine = data;
	void __iomem *irq_reg = engine->regs + VCP_VDEC_IRQ_CFG;
	u32 status = readl(irq_reg);

	/* VCP owns the decoder's interrupt latch in firmware mode. */
	if (atomic_xchg(&engine->irq_armed, 0))
		disable_irq_nosync(irq);
	WRITE_ONCE(engine->irq_status, status);
	if (status & VCP_VDEC_IRQ_SUCCESS)
		engine->completed++;
	complete(&engine->finished);

	return IRQ_HANDLED;
}

static void mtk_vcp_vdec_clear_irq(struct mtk_vcp_vdec_engine *engine)
{
	void __iomem *reg = engine->regs + VCP_VDEC_IRQ_CFG;
	u32 status = readl(reg);

	if (status & VCP_VDEC_IRQ_SUCCESS) {
		writel(status | VCP_VDEC_IRQ_SET, reg);
		writel(readl(reg) & ~VCP_VDEC_IRQ_CLEAR, reg);
	}
}

static int mtk_vcp_vdec_engine_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mtk_vcp_vdec_engine *engine;
	int ret;

	engine = devm_kzalloc_obj(dev, *engine);
	if (!engine)
		return -ENOMEM;

	if (!device_iommu_mapped(dev))
		return -EPROBE_DEFER;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	engine->dev = dev;
	engine->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(engine->regs))
		return PTR_ERR(engine->regs);

	if (of_device_is_compatible(dev->of_node, "mediatek,mt6983-vdec-lat")) {
		engine->racing = devm_platform_ioremap_resource_byname(pdev, "racing");
		if (IS_ERR(engine->racing))
			return PTR_ERR(engine->racing);
	}

	engine->clock_count = devm_clk_bulk_get_all(dev, &engine->clocks);
	if (engine->clock_count < 0)
		return engine->clock_count;

	engine->irq = platform_get_irq(pdev, 0);
	if (engine->irq < 0)
		return engine->irq;

	init_completion(&engine->finished);
	ret = devm_request_irq(dev, engine->irq, mtk_vcp_vdec_irq,
			       IRQF_NO_AUTOEN, dev_name(dev), engine);
	if (ret)
		return ret;

	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, engine);
	return 0;
}

static int mtk_vcp_vdec_engine_on(struct mtk_vcp_vdec_engine *engine)
{
	int ret;

	ret = pm_runtime_resume_and_get(engine->dev);
	if (ret)
		return ret;

	ret = clk_bulk_prepare_enable(engine->clock_count, engine->clocks);
	if (ret) {
		pm_runtime_put_sync_suspend(engine->dev);
		return ret;
	}

	reinit_completion(&engine->finished);
	WRITE_ONCE(engine->irq_status, 0);
	atomic_set(&engine->irq_armed, 1);
	enable_irq(engine->irq);
	return 0;
}

static void mtk_vcp_vdec_engine_off(struct mtk_vcp_vdec_engine *engine)
{
	if (atomic_xchg(&engine->irq_armed, 0))
		disable_irq(engine->irq);
	else
		synchronize_irq(engine->irq);
	clk_bulk_disable_unprepare(engine->clock_count, engine->clocks);
	pm_runtime_put_sync_suspend(engine->dev);
}

static int mtk_vcp_larb_get(struct mtk_vcp *vcp)
{
	if (!vcp->core_larb)
		return 0;
	return pm_runtime_resume_and_get(vcp->core_larb);
}

static void mtk_vcp_larb_put(struct mtk_vcp *vcp)
{
	if (vcp->core_larb)
		pm_runtime_put_sync_suspend(vcp->core_larb);
}

static void mtk_vcp_vdec_engines_off(struct mtk_vcp_vdec_session *probe)
{
	int i;

	for (i = VCP_VDEC_HW_CORE; i < VCP_VDEC_HW_COUNT; i++) {
		struct mtk_vcp_vdec_engine *engine = probe->engines[i];

		if (!engine)
			continue;
		mtk_vcp_vdec_engine_off(engine);
		put_device(engine->dev);
	}
	if (probe->larb_powered)
		mtk_vcp_larb_put(probe->vcp);
}

static struct platform_device *mtk_vcp_vdec_find_engine(struct device *dev, unsigned int index)
{
	struct device_node *node;
	struct platform_device *pdev;

	node = of_parse_phandle(dev->of_node, "mediatek,vdec-hw", index);
	if (!node || !of_device_is_available(node)) {
		of_node_put(node);
		return ERR_PTR(-ENODEV);
	}
	pdev = of_find_device_by_node(node);
	of_node_put(node);
	if (!pdev)
		return ERR_PTR(-EPROBE_DEFER);
	if (!platform_get_drvdata(pdev)) {
		platform_device_put(pdev);
		return ERR_PTR(-EPROBE_DEFER);
	}
	return pdev;
}

static int mtk_vcp_vdec_engines_on(struct mtk_vcp *vcp, struct mtk_vcp_vdec_session *probe)
{
	struct mtk_vcp_vdec_engine *core, *lat;
	int i, ret;

	/* Program the core SMI route before powering either decoder engine. */
	ret = mtk_vcp_larb_get(vcp);
	if (ret)
		return ret;
	probe->larb_powered = true;

	for (i = VCP_VDEC_HW_LAT; i >= VCP_VDEC_HW_CORE; i--) {
		struct mtk_vcp_vdec_engine *engine;
		struct platform_device *pdev;

		pdev = mtk_vcp_vdec_find_engine(vcp->dev, i);
		if (IS_ERR(pdev))
			return PTR_ERR(pdev);
		engine = platform_get_drvdata(pdev);
		ret = mtk_vcp_vdec_engine_on(engine);
		if (ret) {
			platform_device_put(pdev);
			return ret;
		}
		probe->engines[i] = engine;
	}

	core = probe->engines[VCP_VDEC_HW_CORE];
	lat = probe->engines[VCP_VDEC_HW_LAT];
	if (iommu_get_domain_for_dev(lat->dev) != iommu_get_domain_for_dev(core->dev))
		return -EINVAL;

	/* The first job starts with an empty latency-to-core queue. */
	for (i = 0; i < VCP_VDEC_RACING_WORDS; i++)
		writel(0, lat->racing + VCP_VDEC_RACING_INFO + i * sizeof(u32));

	dev_dbg(vcp->dev, "VDEC core and latency engine share a DMA domain, clocks %lu/%lu Hz\n",
		clk_get_rate(core->clocks[0].clk), clk_get_rate(lat->clocks[0].clk));
	return 0;
}

static void mtk_vcp_vdec_rx(struct mbox_client *client, void *msg)
{
	struct mtk_vcp_vdec_session *probe =
		container_of(client, struct mtk_vcp_vdec_session, client);
	struct mtk_vcp_vdec_packet packet;
	const struct mtk_ipi_info *info = msg;

	if (!(info->irq_status & VCP_VDEC_REPLY_BIT))
		return;

	memcpy(&packet, info->msg + VCP_VDEC_REPLY_OFFSET, sizeof(packet));
	if (packet.length < sizeof(u32) || packet.length > sizeof(packet.payload))
		return;
	if (kfifo_put(&probe->replies, packet))
		complete(&probe->received);
	else
		WRITE_ONCE(probe->overflow, true);
	if (probe->ops)
		probe->ops->wake(probe->ops_data);
}

static int mtk_vcp_vdec_send(struct mtk_vcp_vdec_session *probe, u32 channel,
			     const void *data, size_t length)
{
	struct mtk_vcp_vdec_packet packet = { .channel = channel, .length = length };
	struct mtk_ipi_info info = {
		.msg = &packet,
		.len = DIV_ROUND_UP(offsetof(struct mtk_vcp_vdec_packet, payload) +
				   length, sizeof(u32)),
	};
	int ret;

	if (length > sizeof(packet.payload))
		return -EMSGSIZE;

	memcpy(packet.payload, data, length);
	ret = mbox_send_message(probe->channel, &info);
	return min(ret, 0);
}

static void *mtk_vcp_vdec_map_shared(struct mtk_vcp *vcp, dma_addr_t dma,
				     u32 address, size_t size, size_t alignment)
{
	u32 base = dma & GENMASK(27, 0);
	u32 offset = address & GENMASK(27, 0);

	if (!IS_ALIGNED(offset, alignment) || offset < base ||
	    size > VCP_VDEC_SHM_SIZE || offset - base > VCP_VDEC_SHM_SIZE - size)
		return NULL;

	dma_rmb();
	return vcp->dma_base + (offset - base);
}

static struct mtk_vcp_vdec_buffer *
mtk_vcp_vdec_alloc_buffer(struct mtk_vcp_vdec_session *probe, struct device *dev, size_t size)
{
	struct mtk_vcp_vdec_buffer *buffer;

	if (!size || PAGE_ALIGN(size) > VCP_VDEC_WORK_BUFFER_LIMIT - probe->buffer_bytes)
		return NULL;

	buffer = kzalloc_obj(*buffer);
	if (!buffer)
		return NULL;

	buffer->dev = dev;
	buffer->type = U32_MAX;
	buffer->size = PAGE_ALIGN(size);
	buffer->data = dma_alloc_coherent(buffer->dev, buffer->size, &buffer->dma, GFP_KERNEL);
	if (!buffer->data) {
		kfree(buffer);
		return NULL;
	}
	probe->buffer_bytes += buffer->size;
	list_add_tail(&buffer->entry, &probe->buffers);
	return buffer;
}

static void mtk_vcp_vdec_free_buffer(struct mtk_vcp_vdec_session *session,
				     struct mtk_vcp_vdec_buffer *buffer)
{
	session->buffer_bytes -= buffer->size;
	dma_free_coherent(buffer->dev, buffer->size, buffer->data, buffer->dma);
	list_del(&buffer->entry);
	kfree(buffer);
}

static void mtk_vcp_vdec_free_buffers(struct mtk_vcp_vdec_session *probe)
{
	struct mtk_vcp_vdec_buffer *buffer, *next;

	list_for_each_entry_safe(buffer, next, &probe->buffers, entry)
		mtk_vcp_vdec_free_buffer(probe, buffer);
}

static int mtk_vcp_vdec_pin_buffer(struct mtk_vcp_vdec_session *session, bool capture, u32 index)
{
	struct dma_buf **buffers = capture ? session->frames : session->streams;
	struct dma_buf *buffer;

	if (index >= MTK_VCP_VDEC_MAX_BUFFERS)
		return -EINVAL;
	if (buffers[index])
		return 0;

	buffer = session->ops->pin_buffer(session->ops_data, capture, index);
	if (IS_ERR_OR_NULL(buffer))
		return buffer ? PTR_ERR(buffer) : -ENOMEM;

	buffers[index] = buffer;
	return 0;
}

static void mtk_vcp_vdec_unpin_buffers(struct mtk_vcp_vdec_session *session)
{
	unsigned int i;

	for (i = 0; i < MTK_VCP_VDEC_MAX_BUFFERS; i++) {
		if (session->streams[i]) {
			dma_buf_put(session->streams[i]);
			session->streams[i] = NULL;
		}
		if (session->frames[i]) {
			dma_buf_put(session->frames[i]);
			session->frames[i] = NULL;
		}
	}
}

static void mtk_vcp_vdec_free_session(struct mtk_vcp_vdec_session *session)
{
	mtk_vcp_vdec_free_buffers(session);
	mtk_vcp_vdec_unpin_buffers(session);
	kfree(session);
}

static int mtk_vcp_vdec_memory(struct mtk_vcp *vcp, struct mtk_vcp_vdec_session *probe,
			       dma_addr_t dma, struct mtk_vcp_vdec_mem *mem)
{
	struct mtk_vcp_vdec_buffer *buffer;
	struct device *target;
	unsigned int hw;

	dev_dbg(vcp->dev, "VDEC memory request %#x type %u size %#x\n",
		mem->command, mem->type, mem->size);
	if (mem->command == VCP_VDEC_FREE) {
		mem->command = VCP_VDEC_FREE_ACK;
		list_for_each_entry(buffer, &probe->buffers, entry) {
			if (buffer->type == mem->type &&
			    buffer->dma == mem->iova &&
			    buffer->size == PAGE_ALIGN((size_t)mem->size)) {
				mtk_vcp_vdec_free_buffer(probe, buffer);
				return 0;
			}
		}
		return -EINVAL;
	}

	mem->command = VCP_VDEC_ALLOC_ACK;
	mem->iova = 0;
	mem->pa = 0;
	mem->token = 0;
	if (mem->type == VCP_VDEC_MEM_SHARED) {
		mem->size = VCP_VDEC_SHM_SIZE;
		mem->iova = dma;
		mem->property_addr = mtk_vcp_pack_iova(dma + VCP_VDEC_PROP_OFFSET);
		mem->log_addr = mtk_vcp_pack_iova(dma + VCP_VDEC_LOG_OFFSET);
		if (probe->ops) {
			/* Use the uncompressed layout for capture buffers shared with Linux. */
			strscpy(vcp->dma_base + VCP_VDEC_PROP_OFFSET,
				" vendor.mtk.vdec.frame.layout.mode 0", SZ_1K);
		}
	} else {
		switch (mem->type) {
		case VCP_VDEC_MEM_SOFTWARE:
			target = vcp->dev;
			break;
		case VCP_VDEC_MEM_HARDWARE:
		case VCP_VDEC_MEM_UBE:
			hw = mem->type == VCP_VDEC_MEM_HARDWARE ? VCP_VDEC_HW_CORE :
								  VCP_VDEC_HW_LAT;
			if (!probe->engines[hw])
				return -ENODEV;
			target = probe->engines[hw]->dev;
			break;
		default:
			return -EINVAL;
		}
		buffer = mtk_vcp_vdec_alloc_buffer(probe, target, mem->size);
		if (!buffer)
			return -ENOMEM;
		buffer->type = mem->type;
		mem->iova = buffer->dma;
	}
	mem->pa = mem->iova;
	mem->token = mem->iova;
	dma_wmb();
	return 0;
}

static int mtk_vcp_vdec_report_frames(struct mtk_vcp_vdec_session *session,
				      struct mtk_vcp_vdec_frame_ring *ring,
				      enum mtk_vcp_vdec_event_type type)
{
	u32 count = READ_ONCE(ring->count);
	u32 index = READ_ONCE(ring->read);
	unsigned int i;

	if (count > VCP_VDEC_RING_ENTRIES || index >= VCP_VDEC_RING_ENTRIES)
		return -EPROTO;
	dma_rmb();
	for (i = 0; i < count; i++) {
		const struct mtk_vcp_vdec_frame_entry *entry = &ring->entries[index];

		session->ops->buffer(session->ops_data, type, entry->token,
				     entry->timestamp, entry->flags);
		index = (index + 1) % VCP_VDEC_RING_ENTRIES;
	}
	if (count) {
		WRITE_ONCE(ring->read, index);
		WRITE_ONCE(ring->count, 0);
		dma_wmb();
	}
	return 0;
}

/* Firmware waits for PUT_FRAME's reply before reusing its frame rings. */
static int mtk_vcp_vdec_report_frame_buffers(struct mtk_vcp_vdec_session *session)
{
	struct mtk_vcp_vdec_vsi *vsi = session->vsi;
	int ret;

	if (!session->ops || !vsi)
		return 0;

	ret = mtk_vcp_vdec_report_frames(session, &vsi->display, MTK_VCP_VDEC_FRAME_DISPLAY);
	if (ret)
		return ret;
	return mtk_vcp_vdec_report_frames(session, &vsi->free_frames, MTK_VCP_VDEC_FRAME_FREE);
}

/* START and RESET replies hand ownership of the free bitstream ring to the AP. */
static int mtk_vcp_vdec_report_stream_buffers(struct mtk_vcp_vdec_session *session)
{
	struct mtk_vcp_vdec_vsi *vsi = session->vsi;
	u32 count, index;

	if (!session->ops || !vsi)
		return 0;

	count = READ_ONCE(vsi->free_bitstreams.count);
	index = READ_ONCE(vsi->free_bitstreams.read);
	if (count > VCP_VDEC_RING_ENTRIES || index >= VCP_VDEC_RING_ENTRIES)
		return -EPROTO;
	dma_rmb();
	if (count) {
		unsigned int i;

		for (i = 0; i < count; i++) {
			session->ops->buffer(session->ops_data, MTK_VCP_VDEC_STREAM_FREE,
					     vsi->free_bitstreams.tokens[index], 0, 0);
			index = (index + 1) % VCP_VDEC_RING_ENTRIES;
		}
		WRITE_ONCE(vsi->free_bitstreams.read, index);
		WRITE_ONCE(vsi->free_bitstreams.count, 0);
		dma_wmb();
	}
	return 0;
}

static int mtk_vcp_vdec_callback(struct mtk_vcp *vcp, struct mtk_vcp_vdec_session *probe,
				 dma_addr_t dma, const struct mtk_vcp_vdec_packet *packet)
{
	struct mtk_vcp_vdec_engine *engine;
	struct mtk_vcp_vdec_mem mem;
	struct mtk_vcp_vdec_ack ack;
	u32 command = packet->payload[0];
	unsigned int hw;
	int ret;

	if (command == VCP_VDEC_ALLOC || command == VCP_VDEC_FREE) {
		if (packet->length != sizeof(mem))
			return -EPROTO;
		memcpy(&mem, packet->payload, sizeof(mem));
		/* The service requests shared memory before an instance exists. */
		if (mem.type != VCP_VDEC_MEM_SHARED && mem.context_token != probe->context_token)
			return -EPROTO;
		mem.status = mtk_vcp_vdec_memory(vcp, probe, dma, &mem);
		if (mem.status)
			dev_warn(vcp->dev,
				 "VDEC memory reply %#x type %u size %#x with %#zx bytes allocated failed: %d\n",
				 mem.command, mem.type, mem.size, probe->buffer_bytes, mem.status);
		return mtk_vcp_vdec_send(probe, packet->channel, &mem, sizeof(mem));
	}

	if (packet->length != sizeof(ack))
		return -EPROTO;
	memcpy(&ack, packet->payload, sizeof(ack));
	if (ack.context_token != probe->context_token)
		return -EPROTO;

	switch (command) {
	case VCP_VDEC_CHECK_CODEC:
		ack.command = VCP_VDEC_CHECK_CODEC_ACK;
		ack.status = ack.address == probe->codec && !ack.status ? 0 : -1;
		break;
	case VCP_VDEC_LOCK_CORE:
	case VCP_VDEC_UNLOCK_CORE:
	case VCP_VDEC_LOCK_LAT:
	case VCP_VDEC_UNLOCK_LAT:
		/* Both engines are powered while the firmware instance is open. */
		hw = command >= VCP_VDEC_LOCK_LAT ? VCP_VDEC_HW_LAT : VCP_VDEC_HW_CORE;
		ack.command += 0x1000;
		ack.status = probe->engines[hw] ? 0 : -1;
		if (!ack.status && command == VCP_VDEC_LOCK_LAT)
			probe->latency_jobs++;
		if (probe->ops && command == VCP_VDEC_UNLOCK_CORE)
			probe->ops->picture_done(probe->ops_data);
		break;
	case VCP_VDEC_WAIT_IRQ:
		engine = (unsigned int)ack.status < VCP_VDEC_HW_COUNT ?
			 probe->engines[ack.status] : NULL;
		ack.command += 0x1000;
		ack.status = -1;
		if (engine && wait_for_completion_timeout(&engine->finished,
							  msecs_to_jiffies(500)) &&
		    (READ_ONCE(engine->irq_status) & VCP_VDEC_IRQ_SUCCESS)) {
			mtk_vcp_vdec_clear_irq(engine);
			ack.status = 0;
		}
		dev_dbg(vcp->dev, "VDEC interrupt wait for engine %d returned %d\n",
			(s32)packet->payload[2], ack.status);
		break;
	case VCP_VDEC_PUT_FRAME:
		if (!ack.reserved) {
			ret = mtk_vcp_vdec_report_frame_buffers(probe);
			if (ret)
				return ret;
		}
		ack.command += 0x1000;
		ack.status = 0;
		break;
	default:
		return -EPROTO;
	}

	return mtk_vcp_vdec_send(probe, packet->channel, &ack, sizeof(ack));
}

static int mtk_vcp_vdec_receive(struct mtk_vcp *vcp, struct mtk_vcp_vdec_session *probe,
				dma_addr_t dma, u32 expected, void *response,
				size_t response_size)
{
	struct mtk_vcp_vdec_packet packet;
	unsigned long deadline = jiffies + msecs_to_jiffies(4000);
	int ret;

	while (time_before(jiffies, deadline)) {
		long remaining = deadline - jiffies;

		if (READ_ONCE(probe->overflow))
			return -EOVERFLOW;
		if (remaining <= 0 ||
		    !wait_for_completion_timeout(&probe->received, remaining) ||
		    !kfifo_get(&probe->replies, &packet))
			return -ETIMEDOUT;
		dev_dbg(vcp->dev, "VDEC firmware message %#x (%u bytes)\n",
			packet.payload[0], packet.length);
		if (packet.payload[0] == expected && packet.length >= response_size) {
			memcpy(response, packet.payload, response_size);
			dma_rmb();
			return 0;
		}
		ret = mtk_vcp_vdec_callback(vcp, probe, dma, &packet);
		if (ret)
			return ret;
	}
	return -ETIMEDOUT;
}

static int mtk_vcp_vdec_exchange(struct mtk_vcp *vcp, struct mtk_vcp_vdec_session *probe,
				 dma_addr_t dma, u32 channel, const void *message,
				 size_t size, u32 expected, struct mtk_vcp_vdec_ack *ack)
{
	int ret;

	dma_wmb();
	ret = mtk_vcp_vdec_send(probe, channel, message, size);
	if (ret)
		return ret;

	ret = mtk_vcp_vdec_receive(vcp, probe, dma, expected, ack, sizeof(*ack));
	if (ret) {
		dev_warn(vcp->dev, "VDEC exchange for reply %#x failed: %d\n", expected, ret);
		return ret;
	}
	if (ack->context_token != probe->context_token)
		return -EPROTO;
	if (ack->status) {
		dev_err(vcp->dev, "VDEC reply %#x returned firmware status %d\n",
			expected, ack->status);
		return -EIO;
	}
	return 0;
}

struct mtk_vcp_venc_reply {
	u32 command;
	s32 status;
	u64 context;
};

struct mtk_vcp_venc_config {
	u32 input_format;
	u32 bitrate;
	u32 pic_width;
	u32 pic_height;
	u32 buf_width;
	u32 buf_height;
	u32 gop_size;
	u32 intra_period;
	u32 framerate;
	u32 profile;
	u32 level;
	u32 wfd;
	u32 operation_rate;
	u32 scenario;
	u32 prepend_header;
	u32 bitrate_mode;
	u32 roi_qp;
	u32 roi_enabled;
	u32 heif_grid;
	u32 color[17];
	u32 resolution_change;
	u32 max_width;
	u32 max_height;
	u32 b_frames;
	u32 slbc_ready;
	u32 i_qp;
	u32 p_qp;
	u32 b_qp;
	u32 secure_mode;
	u32 secure_handle;
	u32 temporal_layers;
	u32 max_qp;
	u32 min_qp;
	s32 ip_qp_delta;
	u32 qp_control_mode;
	u32 frame_qp;
	u32 high_quality;
	u32 dummy_nal;
	u32 slbc_address;
	s32 cb_qp_offset;
	s32 cr_qp_offset;
};

struct mtk_vcp_venc_ring {
	u64 bitstream[VCP_VENC_RING_ENTRIES];
	u64 frame[VCP_VENC_RING_ENTRIES];
	u32 size[VCP_VENC_RING_ENTRIES];
	u32 keyframe[VCP_VENC_RING_ENTRIES];
	u32 read;
	u32 write;
	u32 count;
	u32 reserved;
};

struct mtk_vcp_venc_vsi {
	struct mtk_vcp_venc_config config;
	u32 sizeimage[8];
	struct mtk_vcp_venc_ring free;
	struct {
		u64 bs_dma;
		u64 bs_fd;
		u64 fb_dma[8];
		u64 fb_fd[8];
		u64 bs_token;
		u64 fb_token;
		u32 planes;
		u32 index;
		u64 timestamp;
		u32 qpmap;
	} io;
	u32 sync_mode;
};

struct mtk_vcp_venc_param {
	u32 command;
	u32 session;
	u32 param;
	u32 count;
	u32 data[8];
};

struct mtk_vcp_venc_encode {
	u32 command;
	u32 session;
	u32 input[3];
	u32 input_size[3];
	u32 output;
	u32 output_size;
	u32 data_offset[3];
	u8 planes;
	u8 mode;
	u16 reserved;
	u32 meta_size;
	u32 secure_handle;
};

struct mtk_vcp_venc_engine {
	struct device *dev;
	void __iomem *base;
	struct clk_bulk_data clocks[3];
	struct completion done;
	atomic_t status;
	int irq;
	bool powered;
};

static_assert(sizeof(struct mtk_vcp_venc_encode) == 64);
static_assert(offsetof(struct mtk_vcp_venc_vsi, free) == 0x108);
static_assert(offsetof(struct mtk_vcp_venc_vsi, io) == 0x718);
static_assert(offsetof(struct mtk_vcp_venc_vsi, sync_mode) == 0x7d0);

static irqreturn_t mtk_vcp_venc_irq(int irq, void *data)
{
	struct mtk_vcp_venc_engine *engine = data;
	u32 status = readl(engine->base + VCP_VENC_IRQ_STATUS) & VCP_VENC_IRQ_MASK;

	if (!status)
		return IRQ_NONE;
	writel(status, engine->base + VCP_VENC_IRQ_ACK);
	atomic_or(status, &engine->status);
	complete(&engine->done);
	return IRQ_HANDLED;
}

static int mtk_vcp_venc_engine_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mtk_vcp_venc_engine *engine;
	int ret;

	engine = devm_kzalloc_obj(dev, *engine);
	if (!engine)
		return -ENOMEM;
	engine->dev = dev;
	engine->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(engine->base))
		return PTR_ERR(engine->base);
	engine->irq = platform_get_irq(pdev, 0);
	if (engine->irq < 0)
		return engine->irq;
	engine->clocks[0].id = "venc";
	engine->clocks[1].id = "gals";
	engine->clocks[2].id = "gals-sram";
	ret = devm_clk_bulk_get(dev, ARRAY_SIZE(engine->clocks), engine->clocks);
	if (ret)
		return ret;
	if (!device_iommu_mapped(dev))
		return -ENODEV;
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	dma_set_max_seg_size(dev, UINT_MAX);
	init_completion(&engine->done);
	ret = devm_request_irq(dev, engine->irq, mtk_vcp_venc_irq, IRQF_NO_AUTOEN,
			       dev_name(dev), engine);
	if (ret)
		return ret;
	platform_set_drvdata(pdev, engine);
	return devm_pm_runtime_enable(dev);
}

static int mtk_vcp_venc_engine_on(struct mtk_vcp_venc_engine *engine)
{
	int ret;

	if (engine->powered)
		return 0;
	ret = pm_runtime_resume_and_get(engine->dev);
	if (ret)
		return ret;
	ret = clk_bulk_prepare_enable(ARRAY_SIZE(engine->clocks), engine->clocks);
	if (ret) {
		pm_runtime_put_sync_suspend(engine->dev);
		return ret;
	}
	writel(VCP_VENC_IRQ_MASK, engine->base + VCP_VENC_IRQ_ACK);
	reinit_completion(&engine->done);
	atomic_set(&engine->status, 0);
	engine->powered = true;
	return 0;
}

static void mtk_vcp_venc_engine_off(struct mtk_vcp_venc_engine *engine)
{
	if (!engine || !engine->powered)
		return;
	clk_bulk_disable_unprepare(ARRAY_SIZE(engine->clocks), engine->clocks);
	pm_runtime_put_sync_suspend(engine->dev);
	engine->powered = false;
}

static struct device *mtk_vcp_venc_engine_dev(struct device *dev, unsigned int index)
{
	struct platform_device *pdev;
	struct device_node *node;

	node = of_parse_phandle(dev->of_node, "mediatek,venc-hw", index);
	if (!of_device_is_available(node)) {
		of_node_put(node);
		return ERR_PTR(-ENODEV);
	}
	pdev = of_find_device_by_node(node);
	of_node_put(node);
	if (!pdev)
		return ERR_PTR(-EPROBE_DEFER);
	if (!device_is_bound(&pdev->dev)) {
		platform_device_put(pdev);
		return ERR_PTR(-EPROBE_DEFER);
	}
	return &pdev->dev;
}

struct mtk_vcp_venc_mem {
	struct mtk_vcp_venc_reply header;
	u32 type;
	u32 len;
	u64 iova;
	u64 pa;
	u64 token;
	u32 property;
	u32 log;
};

struct mtk_vcp_venc_buffer {
	struct list_head list;
	struct device *dev;
	void *cpu;
	dma_addr_t dma;
	size_t size;
	u64 token;
};

struct mtk_vcp_venc_session {
	struct mtk_vcp *vcp;
	struct mbox_client client;
	struct mbox_chan *channel;
	wait_queue_head_t wait;
	struct list_head buffers;
	struct device *hw_dev;
	struct mtk_vcp_venc_engine *engines[VCP_VENC_ENGINES];
	struct mtk_vcp_venc_vsi *vsi;
	size_t allocated;
	u64 next_token;
	u32 address;
	u32 generation;
	DECLARE_KFIFO(replies, struct mtk_vcp_vdec_packet, 8);
	bool overflow;
	bool larb_powered;
};

static void mtk_vcp_venc_rx(struct mbox_client *client, void *msg)
{
	struct mtk_vcp_venc_session *probe =
		container_of(client, struct mtk_vcp_venc_session, client);
	const struct mtk_ipi_info *info = msg;
	struct mtk_vcp_vdec_packet packet;

	if (!(info->irq_status & VCP_VENC_REPLY_BIT))
		return;

	memcpy(&packet, info->msg + VCP_VENC_REPLY_OFFSET, sizeof(packet));
	if (packet.channel != VCP_VENC_CHANNEL ||
	    packet.length < sizeof(struct mtk_vcp_venc_reply) ||
	    packet.length > sizeof(packet.payload))
		return;
	if (!kfifo_put(&probe->replies, packet))
		WRITE_ONCE(probe->overflow, true);
	wake_up(&probe->wait);
}

static int mtk_vcp_venc_send(struct mtk_vcp_venc_session *probe, const void *msg, size_t len)
{
	struct mtk_vcp_vdec_packet packet = { .channel = VCP_VENC_CHANNEL, .length = len };
	struct mtk_ipi_info info = {
		.msg = &packet,
		.len = DIV_ROUND_UP(offsetof(struct mtk_vcp_vdec_packet, payload) +
				   len, sizeof(u32)),
		.id = 9,
	};

	if (len > sizeof(packet.payload))
		return -EMSGSIZE;

	memcpy(packet.payload, msg, len);
	dma_wmb();
	return min(mbox_send_message(probe->channel, &info), 0);
}

static void mtk_vcp_venc_free_buffer(struct mtk_vcp_venc_session *probe,
				     struct mtk_vcp_venc_buffer *buf)
{
	probe->allocated -= buf->size;
	list_del(&buf->list);
	dma_free_coherent(buf->dev, buf->size, buf->cpu, buf->dma);
	kfree(buf);
}

static void mtk_vcp_venc_free_buffers(struct mtk_vcp_venc_session *probe)
{
	struct mtk_vcp_venc_buffer *buf, *next;

	list_for_each_entry_safe(buf, next, &probe->buffers, list)
		mtk_vcp_venc_free_buffer(probe, buf);
}

static int mtk_vcp_venc_alloc(struct mtk_vcp *vcp, struct mtk_vcp_venc_session *probe,
			      struct mtk_vcp_venc_mem *mem)
{
	struct mtk_vcp_venc_buffer *buf;
	struct device *dev;
	size_t size;

	mem->iova = 0;
	mem->pa = 0;
	mem->token = 0;
	if (mem->type == VCP_VDEC_MEM_SHARED) {
		mem->len = VCP_VENC_SHM_SIZE;
		mem->iova = vcp->dma + VCP_VENC_SHM_OFFSET;
		mem->pa = mem->iova;
		mem->token = 1;
		mem->property = mtk_vcp_pack_iova(vcp->dma + VCP_VENC_PROP_OFFSET);
		mem->log = mtk_vcp_pack_iova(vcp->dma + VCP_VENC_LOG_OFFSET);
		return 0;
	}

	if (mem->type == VCP_VDEC_MEM_SOFTWARE)
		dev = vcp->dev;
	else if (mem->type == VCP_VDEC_MEM_HARDWARE && probe->hw_dev)
		dev = probe->hw_dev;
	else
		return -EOPNOTSUPP;
	if (!mem->len || mem->len > SZ_128M)
		return -EINVAL;
	size = mem->len;
	if (mem->type == VCP_VDEC_MEM_SOFTWARE)
		size = ALIGN(size, 128) + 128;
	size = PAGE_ALIGN(size);
	if (size > VCP_VDEC_WORK_BUFFER_LIMIT - probe->allocated)
		return -ENOMEM;
	buf = kzalloc_obj(*buf);
	if (!buf)
		return -ENOMEM;
	buf->dev = dev;
	buf->size = size;
	buf->cpu = dma_alloc_coherent(dev, size, &buf->dma, GFP_KERNEL);
	if (!buf->cpu) {
		kfree(buf);
		return -ENOMEM;
	}
	buf->token = ++probe->next_token;
	list_add_tail(&buf->list, &probe->buffers);
	probe->allocated += size;
	mem->iova = buf->dma;
	mem->pa = buf->dma;
	mem->token = buf->token;
	return 0;
}

static int mtk_vcp_venc_free(struct mtk_vcp_venc_session *probe, struct mtk_vcp_venc_mem *mem)
{
	struct mtk_vcp_venc_buffer *buf;

	list_for_each_entry(buf, &probe->buffers, list) {
		if (buf->token != mem->token || buf->dma != mem->iova)
			continue;
		mtk_vcp_venc_free_buffer(probe, buf);
		return 0;
	}

	return -ENOENT;
}

static int mtk_vcp_venc_hw_reply(struct mtk_vcp_venc_session *probe,
				 struct mtk_vcp_vdec_packet *packet)
{
	struct mtk_vcp_venc_engine *engine;
	u32 core = packet->payload[1];
	u32 command = packet->payload[0];
	int status = 0;

	if (packet->length != 6 * sizeof(u32))
		return -EPROTO;
	if (command == VCP_VENC_PUT_BUFFER) {
		packet->payload[0] = VCP_VENC_PUT_BUFFER_ACK;
		return mtk_vcp_venc_send(probe, packet->payload, packet->length);
	}
	if (core >= VCP_VENC_ENGINES || !probe->engines[core])
		return -EPROTO;
	engine = probe->engines[core];
	switch (command) {
	case VCP_VENC_POWER_ON:
		status = mtk_vcp_venc_engine_on(engine);
		if (status)
			dev_err(engine->dev, "VENC engine power-on failed: %d\n", status);
		break;
	case VCP_VENC_POWER_OFF:
		mtk_vcp_venc_engine_off(engine);
		break;
	case VCP_VENC_WAIT_IRQ:
		if (engine->powered) {
			/* VCP owns the IRQ unless it asks Linux to wait for it. */
			enable_irq(engine->irq);
			wait_for_completion_timeout(&engine->done, msecs_to_jiffies(500));
			disable_irq(engine->irq);
		}
		packet->payload[4] = atomic_xchg(&engine->status, 0);
		packet->payload[5] = !packet->payload[4];
		dev_dbg(engine->dev, "VENC IRQ status %#x\n", packet->payload[4]);
		break;
	}
	if (status)
		return status;
	packet->payload[0] = command + (VCP_VENC_POWER_ON_ACK - VCP_VENC_POWER_ON);
	return mtk_vcp_venc_send(probe, packet->payload, packet->length);
}

static int mtk_vcp_venc_receive(struct mtk_vcp *vcp, struct mtk_vcp_venc_session *probe,
				u32 command, struct mtk_vcp_vdec_packet *packet)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(4000);
	int ret;

	while (time_before(jiffies, deadline)) {
		struct mtk_vcp_venc_reply header;
		struct mtk_vcp_venc_mem mem;

		if (!wait_event_timeout(probe->wait, READ_ONCE(probe->overflow) ||
					!kfifo_is_empty(&probe->replies),
					max_t(long, 1, deadline - jiffies)))
			break;
		if (READ_ONCE(probe->overflow))
			return -EOVERFLOW;
		if (!kfifo_get(&probe->replies, packet))
			continue;
		memcpy(&header, packet->payload, sizeof(header));
		dev_dbg(vcp->dev, "VENC IPI %#x status %d token %#llx (%u bytes)\n",
			header.command, header.status, header.context, packet->length);
		if (header.command == command && command != VCP_VENC_PUT_BUFFER)
			return header.context != 1 ? -EPROTO : header.status ? -EIO : 0;
		if (header.context == 1 && header.command == VCP_VENC_TRACE)
			continue;
		if (header.context == 1 && (header.command == VCP_VENC_POWER_ON ||
					    header.command == VCP_VENC_POWER_OFF ||
					    header.command == VCP_VENC_WAIT_IRQ ||
					    header.command == VCP_VENC_PUT_BUFFER)) {
			ret = mtk_vcp_venc_hw_reply(probe, packet);
			if (ret)
				return ret;
			if (command == VCP_VENC_PUT_BUFFER && probe->vsi &&
			    READ_ONCE(probe->vsi->free.count))
				return 0;
			continue;
		}
		if (header.command == VCP_VENC_CHECK_CODEC && header.context == 1 &&
		    packet->length == 6 * sizeof(u32)) {
			packet->payload[0] = VCP_VENC_CHECK_CODEC_ACK;
			packet->payload[1] = packet->payload[4] == VCP_VENC_CODEC_H264 ? 0 : -1;
			ret = mtk_vcp_venc_send(probe, packet->payload, packet->length);
			if (ret)
				return ret;
			continue;
		}
		if ((header.command != VCP_VENC_ALLOC && header.command != VCP_VENC_FREE) ||
		    packet->length < sizeof(mem))
			return -EPROTO;

		memcpy(&mem, packet->payload, sizeof(mem));
		if (header.command == VCP_VENC_ALLOC) {
			if (mem.type != VCP_VDEC_MEM_SHARED && header.context != 1)
				return -EPROTO;
			mem.header.command = VCP_VENC_ALLOC_ACK;
			mem.header.status = mtk_vcp_venc_alloc(vcp, probe, &mem);
		} else {
			if (header.context != 1)
				return -EPROTO;
			mem.header.command = VCP_VENC_FREE_ACK;
			mem.header.status = mtk_vcp_venc_free(probe, &mem);
		}
		dev_dbg(vcp->dev, "VENC memory type %u len %#x DMA %#llx status %d\n",
			mem.type, mem.len, mem.iova, mem.header.status);
		ret = mtk_vcp_venc_send(probe, &mem, sizeof(mem));
		if (ret)
			return ret;
	}

	return -ETIMEDOUT;
}

static int mtk_vcp_venc_exchange(struct mtk_vcp *vcp, struct mtk_vcp_venc_session *probe,
				 const void *request, size_t size, u32 command,
				 struct mtk_vcp_vdec_packet *packet)
{
	int ret;

	ret = mtk_vcp_venc_send(probe, request, size);
	if (ret)
		return ret;

	return mtk_vcp_venc_receive(vcp, probe, command, packet);
}

static void *mtk_vcp_venc_map(struct mtk_vcp *vcp, u32 address, size_t size)
{
	u32 base = (vcp->dma + VCP_VENC_SHM_OFFSET) & GENMASK(27, 0);
	u32 offset = (address & GENMASK(27, 0)) - base;

	if (!IS_ALIGNED(offset, sizeof(u32)) || size > VCP_VENC_SHM_SIZE ||
	    offset > VCP_VENC_SHM_SIZE - size)
		return NULL;

	dma_rmb();
	return vcp->dma_base + VCP_VENC_SHM_OFFSET + offset;
}

static int mtk_vcp_venc_configure(struct mtk_vcp *vcp, struct mtk_vcp_venc_session *probe,
				  const struct mtk_vcp_venc_config *config)
{
	struct mtk_vcp_venc_param request = {
		.command = VCP_VENC_SET_PARAM,
		.session = probe->address,
	};
	struct mtk_vcp_vdec_packet reply;

	memcpy(&probe->vsi->config, config, sizeof(*config));
	return mtk_vcp_venc_exchange(vcp, probe, &request, sizeof(request), VCP_VENC_SET_PARAM_ACK,
				     &reply);
}

static int mtk_vcp_venc_run(struct mtk_vcp *vcp, struct mtk_vcp_venc_session *probe,
			    const dma_addr_t *input, const u32 *sizes, unsigned int planes,
			    dma_addr_t output, u32 capacity, u32 *bytes, bool *keyframe)
{
	struct mtk_vcp_venc_encode request = {
		.command = VCP_VENC_ENCODE,
		.session = probe->address,
		.planes = planes,
		.mode = planes ? VCP_VENC_MODE_FRAME : VCP_VENC_MODE_HEADER,
		.output = lower_32_bits(output),
		.output_size = capacity,
	};
	struct mtk_vcp_venc_vsi *vsi = probe->vsi;
	struct mtk_vcp_venc_ring *ring = &vsi->free;
	struct mtk_vcp_vdec_packet reply;
	u32 read, count;
	unsigned int i;
	int ret;

	if (planes > ARRAY_SIZE(request.input) || (planes && upper_32_bits(output)))
		return -EINVAL;
	for (i = 0; i < planes; i++) {
		if (upper_32_bits(input[i]))
			return -ERANGE;
		request.input[i] = lower_32_bits(input[i]);
		request.input_size[i] = sizes[i];
		vsi->io.fb_dma[i] = input[i];
	}
	vsi->io.planes = planes;
	vsi->io.bs_dma = output;
	vsi->io.bs_token = 2;
	vsi->io.fb_token = planes ? 3 : 0;

	ret = mtk_vcp_venc_exchange(vcp, probe, &request, sizeof(request), VCP_VENC_ENCODE_ACK,
				    &reply);
	if (ret)
		return ret;
	if (reply.length < 7 * sizeof(u32))
		return -EPROTO;
	dma_rmb();
	if (!READ_ONCE(vsi->sync_mode) && !READ_ONCE(ring->count)) {
		struct mtk_vcp_vdec_packet done;

		ret = mtk_vcp_venc_receive(vcp, probe, VCP_VENC_PUT_BUFFER, &done);
		if (ret)
			return ret;
		dma_rmb();
	}
	count = READ_ONCE(ring->count);
	read = READ_ONCE(ring->read);
	dev_dbg(vcp->dev, "VENC result %u bytes, ring %u/%u (%u), sync %u\n",
		reply.payload[6], read, READ_ONCE(ring->write), count,
		READ_ONCE(vsi->sync_mode));
	if (count) {
		if (count > VCP_VENC_RING_ENTRIES || read >= VCP_VENC_RING_ENTRIES ||
		    READ_ONCE(ring->bitstream[read]) != 2 ||
		    READ_ONCE(ring->frame[read]) != (planes ? 3 : 0))
			return -EPROTO;
		*bytes = READ_ONCE(ring->size[read]);
		*keyframe = READ_ONCE(ring->keyframe[read]);
		WRITE_ONCE(ring->read, (read + 1) % VCP_VENC_RING_ENTRIES);
		WRITE_ONCE(ring->count, count - 1);
	} else {
		*bytes = reply.payload[6];
		*keyframe = reply.payload[5];
	}
	if (*bytes > capacity)
		return -EOVERFLOW;
	return 0;
}

struct device *mtk_vcp_venc_get_dma_dev(struct device *dev)
{
	return mtk_vcp_venc_engine_dev(dev, 0);
}
EXPORT_SYMBOL_GPL(mtk_vcp_venc_get_dma_dev);

static void mtk_vcp_venc_free_session(struct mtk_vcp_venc_session *session)
{
	unsigned int i;

	mtk_vcp_venc_free_buffers(session);
	for (i = 0; i < ARRAY_SIZE(session->engines); i++)
		if (session->engines[i])
			put_device(session->engines[i]->dev);
	kfree(session);
}

static bool mtk_vcp_venc_live(struct mtk_vcp_venc_session *session)
{
	struct mtk_vcp *vcp = session->vcp;

	return READ_ONCE(vcp->tcm_size) == SZ_256K &&
	       READ_ONCE(vcp->generation) == session->generation;
}

struct mtk_vcp_venc_session *mtk_vcp_venc_open(struct device *dev)
{
	const struct {
		u32 command;
		u32 reserved;
		u64 context;
	} init = { VCP_VENC_INIT, 0, 1 };
	struct mtk_vcp *vcp = dev_get_drvdata(dev);
	struct mtk_vcp_venc_session *session;
	struct mtk_vcp_vdec_packet reply;
	unsigned int i;
	int ret;

	if (!vcp)
		return ERR_PTR(-ENODEV);
	if (atomic_cmpxchg(&vcp->codec_active, 0, 1))
		return ERR_PTR(-EBUSY);
	session = kzalloc_obj(*session);
	if (!session) {
		atomic_set_release(&vcp->codec_active, 0);
		return ERR_PTR(-ENOMEM);
	}
	session->vcp = vcp;
	session->client.dev = dev;
	session->client.tx_block = true;
	session->client.tx_tout = 300;
	session->client.rx_callback = mtk_vcp_venc_rx;
	INIT_KFIFO(session->replies);
	INIT_LIST_HEAD(&session->buffers);
	init_waitqueue_head(&session->wait);
	session->next_token = 1;

	for (i = 0; i < ARRAY_SIZE(session->engines); i++) {
		struct device *engine_dev = mtk_vcp_venc_engine_dev(dev, i);

		if (IS_ERR(engine_dev)) {
			ret = PTR_ERR(engine_dev);
			goto err_close;
		}
		session->engines[i] = dev_get_drvdata(engine_dev);
	}
	session->hw_dev = session->engines[0]->dev;
	if (iommu_get_domain_for_dev(session->hw_dev) !=
	    iommu_get_domain_for_dev(session->engines[1]->dev)) {
		ret = -EINVAL;
		goto err_close;
	}
	ret = mtk_vcp_larb_get(vcp);
	if (ret)
		goto err_close;
	session->larb_powered = true;
	session->channel = mbox_request_channel_byname(&session->client, "venc");
	if (IS_ERR(session->channel)) {
		ret = PTR_ERR(session->channel);
		session->channel = NULL;
		goto err_close;
	}
	if (READ_ONCE(vcp->tcm_size) != SZ_256K) {
		ret = mtk_vcp_restart(vcp);
		if (ret)
			goto err_close;
	}
	session->generation = vcp->generation;
	ret = mtk_vcp_venc_exchange(vcp, session, &init, sizeof(init), VCP_VENC_INIT_ACK, &reply);
	if (ret)
		goto err_close;
	if (reply.length < sizeof(init) + sizeof(u32)) {
		ret = -EPROTO;
		goto err_close;
	}
	session->address = reply.payload[sizeof(init) / sizeof(u32)];
	session->vsi = mtk_vcp_venc_map(vcp, session->address, sizeof(*session->vsi));
	if (!session->vsi) {
		ret = -ERANGE;
		goto err_close;
	}

	return session;

err_close:
	mtk_vcp_venc_close(session);
	return ERR_PTR(ret);
}
EXPORT_SYMBOL_GPL(mtk_vcp_venc_open);

void mtk_vcp_venc_close(struct mtk_vcp_venc_session *session)
{
	struct mtk_vcp *vcp = session->vcp;
	const u32 deinit[] = { VCP_VENC_DEINIT, session->address };
	struct mtk_vcp_vdec_packet reply;
	unsigned int i;
	int ret = 0;

	if (session->address && mtk_vcp_venc_live(session))
		mtk_vcp_venc_exchange(vcp, session, deinit, sizeof(deinit),
				      VCP_VENC_DEINIT_ACK, &reply);
	if (session->larb_powered && vcp->dma_unsafe)
		ret = mtk_vcp_halt_and_reset(vcp);
	if (session->channel)
		mbox_free_channel(session->channel);
	for (i = 0; i < ARRAY_SIZE(session->engines); i++)
		mtk_vcp_venc_engine_off(session->engines[i]);
	if (session->larb_powered)
		mtk_vcp_larb_put(vcp);
	if (ret)
		vcp->quarantined_venc = session;
	else
		mtk_vcp_venc_free_session(session);
	atomic_set_release(&vcp->codec_active, 0);
}
EXPORT_SYMBOL_GPL(mtk_vcp_venc_close);

int mtk_vcp_venc_setup(struct mtk_vcp_venc_session *session,
		       const struct mtk_vcp_venc_settings *settings)
{
	struct mtk_vcp_venc_config config = {
		.input_format = settings->format,
		.bitrate = settings->bitrate,
		.pic_width = settings->width,
		.pic_height = settings->height,
		.buf_width = settings->buffer_width,
		.buf_height = settings->buffer_height,
		.framerate = settings->framerate,
		.operation_rate = settings->framerate,
		.gop_size = settings->gop_size,
		.intra_period = settings->intra_period,
		.profile = settings->profile,
		.level = settings->level,
		.max_width = settings->width,
		.max_height = settings->height,
		.max_qp = 51,
	};

	if (!mtk_vcp_venc_live(session))
		return -EIO;

	return mtk_vcp_venc_configure(session->vcp, session, &config);
}
EXPORT_SYMBOL_GPL(mtk_vcp_venc_setup);

int mtk_vcp_venc_update(struct mtk_vcp_venc_session *session, u32 id, u32 value,
			bool has_value)
{
	const struct mtk_vcp_venc_param request = {
		.command = VCP_VENC_SET_PARAM,
		.session = session->address,
		.param = id,
		.count = has_value,
		.data = { value },
	};
	struct mtk_vcp_vdec_packet reply;

	if (!id || id > 7)
		return -EINVAL;
	if (!mtk_vcp_venc_live(session))
		return -EIO;

	return mtk_vcp_venc_exchange(session->vcp, session, &request, sizeof(request),
				     VCP_VENC_SET_PARAM_ACK, &reply);
}
EXPORT_SYMBOL_GPL(mtk_vcp_venc_update);

static int mtk_vcp_venc_submit(struct mtk_vcp_venc_session *session, const dma_addr_t *input,
			       const u32 *sizes, unsigned int planes, dma_addr_t output,
			       u32 capacity, u32 *bytes, bool *keyframe)
{
	struct mtk_vcp *vcp = session->vcp;
	unsigned int i;
	int ret;

	if (!mtk_vcp_venc_live(session))
		return -EIO;
	ret = mtk_vcp_venc_run(vcp, session, input, sizes, planes, output, capacity,
			       bytes, keyframe);
	if (!ret)
		return 0;

	mtk_vcp_halt_and_reset(vcp);
	for (i = 0; i < ARRAY_SIZE(session->engines); i++)
		mtk_vcp_venc_engine_off(session->engines[i]);

	return ret;
}

int mtk_vcp_venc_encode_header(struct mtk_vcp_venc_session *session, const void **header,
			       u32 *bytes)
{
	struct mtk_vcp *vcp = session->vcp;
	bool keyframe;
	int ret;

	/* RV55 writes SPS/PPS itself using the VCP DMA aperture. */
	ret = mtk_vcp_venc_submit(session, NULL, NULL, 0, vcp->dma + VCP_VENC_HEADER_OFFSET,
				  VCP_VENC_HEADER_SIZE, bytes, &keyframe);
	if (ret)
		return ret;
	if (!*bytes)
		return -EPROTO;

	*header = vcp->dma_base + VCP_VENC_HEADER_OFFSET;
	return 0;
}
EXPORT_SYMBOL_GPL(mtk_vcp_venc_encode_header);

int mtk_vcp_venc_encode(struct mtk_vcp_venc_session *session, const dma_addr_t *input,
			const u32 *sizes, unsigned int planes, dma_addr_t output,
			u32 capacity, u32 *bytes, bool *keyframe)
{
	if (!planes)
		return -EINVAL;

	return mtk_vcp_venc_submit(session, input, sizes, planes, output, capacity, bytes,
				   keyframe);
}
EXPORT_SYMBOL_GPL(mtk_vcp_venc_encode);

static int mtk_vcp_vdec_set_param(struct mtk_vcp_vdec_session *session, u32 id, u32 a, u32 b)
{
	struct mtk_vcp_vdec_param param = {
		.header = { VCP_VDEC_SET_PARAM, 0, session->address, id },
		.data = { a, b },
	};
	struct mtk_vcp_vdec_ack ack;

	return mtk_vcp_vdec_exchange(session->vcp, session, session->dma, VCP_VDEC_CHANNEL,
				     &param, sizeof(param), VCP_VDEC_SET_PARAM_ACK, &ack);
}

struct mtk_vcp_vdec_session *
mtk_vcp_vdec_open(struct device *dev, u32 fourcc,
		  const struct mtk_vcp_vdec_ops *ops, void *data)
{
	static atomic64_t next_token = ATOMIC64_INIT(VCP_VDEC_CONTEXT_TOKEN);
	struct mtk_vcp *vcp = dev_get_drvdata(dev);
	struct mtk_vcp_vdec_session *session;
	struct mtk_vcp_vdec_init init = { .command = VCP_VDEC_INIT };
	struct mtk_vcp_vdec_ack ack;
	u32 codec;
	int ret;

	switch (fourcc) {
	case V4L2_PIX_FMT_H264:
		codec = VCP_VDEC_CODEC_H264;
		break;
	case V4L2_PIX_FMT_VP9:
		codec = VCP_VDEC_CODEC_VP9;
		break;
	default:
		return ERR_PTR(-EINVAL);
	}

	if (!vcp)
		return ERR_PTR(-ENODEV);
	session = kzalloc_obj(*session);
	if (!session)
		return ERR_PTR(-ENOMEM);
	if (atomic_cmpxchg(&vcp->codec_active, 0, 1)) {
		kfree(session);
		return ERR_PTR(-EBUSY);
	}
	session->vcp = vcp;
	session->dma = vcp->dma;
	session->codec = codec;
	session->ops = ops;
	session->ops_data = data;
	session->context_token = atomic64_inc_return(&next_token);
	session->client.dev = dev;
	session->client.tx_block = true;
	session->client.tx_tout = 300;
	session->client.rx_callback = mtk_vcp_vdec_rx;
	init_completion(&session->received);
	INIT_KFIFO(session->replies);
	INIT_LIST_HEAD(&session->buffers);
	session->channel = mbox_request_channel_byname(&session->client, "vdec");
	if (IS_ERR(session->channel)) {
		ret = PTR_ERR(session->channel);
		atomic_set_release(&vcp->codec_active, 0);
		kfree(session);
		return ERR_PTR(ret);
	}

	ret = mtk_vcp_vdec_engines_on(vcp, session);
	if (ret)
		goto err_close;
	if (READ_ONCE(vcp->tcm_size) != SZ_256K) {
		ret = mtk_vcp_restart(vcp);
		if (ret)
			goto err_close;
	}

	init.context_token = session->context_token;
	session->instance_active = true;
	ret = mtk_vcp_vdec_exchange(vcp, session, session->dma, VCP_VDEC_CHANNEL,
				    &init, sizeof(init), VCP_VDEC_INIT_ACK, &ack);
	if (ret)
		goto err_close;
	session->address = ack.address;
	session->vsi = mtk_vcp_vdec_map_shared(vcp, session->dma, ack.address,
					       sizeof(*session->vsi), __alignof__(*session->vsi));
	if (!session->vsi) {
		ret = -ERANGE;
		goto err_close;
	}
	session->vsi->ipi_blocked = 0;
	session->vsi->metadata_fd = -1;
	return session;

err_close:
	mtk_vcp_vdec_close(session);
	return ERR_PTR(ret);
}
EXPORT_SYMBOL_GPL(mtk_vcp_vdec_open);

void mtk_vcp_vdec_close(struct mtk_vcp_vdec_session *session)
{
	struct mtk_vcp *vcp = session->vcp;
	struct mtk_vcp_vdec_command deinit = { VCP_VDEC_DEINIT, 0, session->address };
	struct mtk_vcp_vdec_ack ack;

	if (session->instance_active && session->address &&
	    !mtk_vcp_vdec_exchange(vcp, session, session->dma, VCP_VDEC_CHANNEL,
				   &deinit, sizeof(deinit), VCP_VDEC_DEINIT_ACK, &ack)) {
		session->instance_active = false;
		dev_dbg(vcp->dev, "VDEC closed firmware context %llu\n", session->context_token);
	}
	/* The core SMI route must stay powered from firmware boot to halt. */
	if (session->instance_active || (session->larb_powered && vcp->dma_unsafe)) {
		if (!mtk_vcp_halt_and_reset(vcp))
			session->instance_active = false;
		else
			dev_err(vcp->dev, "VDEC DMA buffers retained after VCP reset failed\n");
	}
	mbox_free_channel(session->channel);
	mtk_vcp_vdec_engines_off(session);
	if (session->instance_active) {
		/* Failed reset leaves the addresses owned by firmware. */
		session->ops = NULL;
		session->ops_data = NULL;
		vcp->quarantined = session;
	} else {
		mtk_vcp_vdec_free_session(session);
	}
	atomic_set_release(&vcp->codec_active, 0);
}
EXPORT_SYMBOL_GPL(mtk_vcp_vdec_close);

int mtk_vcp_vdec_process(struct mtk_vcp_vdec_session *session)
{
	struct mtk_vcp_vdec_packet packet;
	int ret;

	if (READ_ONCE(session->overflow))
		return -EOVERFLOW;
	while (try_wait_for_completion(&session->received)) {
		if (!kfifo_get(&session->replies, &packet))
			return -EPROTO;
		ret = mtk_vcp_vdec_callback(session->vcp, session, session->dma, &packet);
		if (ret)
			return ret;
	}
	return 0;
}
EXPORT_SYMBOL_GPL(mtk_vcp_vdec_process);

int mtk_vcp_vdec_configure(struct mtk_vcp_vdec_session *session, u32 width, u32 height)
{
	return mtk_vcp_vdec_set_param(session, VCP_VDEC_SET_FRAME_SIZE, width, height);
}
EXPORT_SYMBOL_GPL(mtk_vcp_vdec_configure);

int mtk_vcp_vdec_frame_count(struct mtk_vcp_vdec_session *session, u32 count)
{
	return mtk_vcp_vdec_set_param(session, VCP_VDEC_SET_BUFFER_COUNT, count, 0);
}
EXPORT_SYMBOL_GPL(mtk_vcp_vdec_frame_count);

int mtk_vcp_vdec_push_stream(struct mtk_vcp_vdec_session *session,
			     const struct mtk_vcp_vdec_packet_info *packet,
			     struct mtk_vcp_vdec_result *result)
{
	struct mtk_vcp_vdec_start start = {
		.command = VCP_VDEC_START,
		.address = session->address,
		.stream_size = packet->length,
		.buffer_size = packet->capacity,
		.flags = packet->header ? VCP_VDEC_CODEC_CONFIG : packet->flags,
	};
	struct mtk_vcp_vdec_vsi *vsi = session->vsi;
	struct mtk_vcp_vdec_ack ack;
	u32 latency_jobs = session->latency_jobs;
	int ret;

	if (!packet->length || packet->length > packet->capacity ||
	    packet->capacity > VCP_DRAM_APERTURE_END - VCP_DRAM_APERTURE_BASE ||
	    packet->dma < VCP_DRAM_APERTURE_BASE ||
	    packet->dma > VCP_DRAM_APERTURE_END - packet->capacity)
		return -ERANGE;

	ret = mtk_vcp_vdec_pin_buffer(session, false, packet->index);
	if (ret)
		return ret;

	vsi->dec.bitstream_dma = packet->dma;
	vsi->dec.bitstream_token = packet->token;
	vsi->dec.bitstream_fd = 0;
	vsi->dec.index = 0xff;
	vsi->dec.planes = 1;
	vsi->dec.timestamp = packet->timestamp;
	vsi->dec.queued_frames = packet->queued_frames;
	ret = mtk_vcp_vdec_exchange(session->vcp, session, session->dma, VCP_VDEC_CHANNEL,
				    &start, sizeof(start), VCP_VDEC_START_ACK, &ack);
	result->changes = READ_ONCE(vsi->dec.changed);
	result->error_map = READ_ONCE(vsi->dec.error_map);
	result->latency_started = session->latency_jobs != latency_jobs;
	if (ret) {
		if (ret == -ETIMEDOUT)
			dev_warn(session->vcp->dev,
				 "VDEC START timeout: token %llu timestamp %llu bytes %u changed %#x, rings display %u frame %u stream %u, PCs %#x/%#x\n",
				 packet->token, packet->timestamp, packet->length, result->changes,
				 vsi->display.count, vsi->free_frames.count,
				 vsi->free_bitstreams.count,
				 readl(session->vcp->core + VCP_CORE_HART0_PC),
				 readl(session->vcp->core + VCP_CORE_HART1_PC));
		return ret;
	}
	if (result->changes & VCP_VDEC_UNSUPPORTED)
		return -EOPNOTSUPP;
	return mtk_vcp_vdec_report_stream_buffers(session);
}
EXPORT_SYMBOL_GPL(mtk_vcp_vdec_push_stream);

/* The firmware and H.264 VUI use H.273 colour description code points. */
void mtk_vcp_vdec_color(struct mtk_vcp_vdec_picture *picture, u32 primaries,
			u32 transfer, u32 matrix, bool full_range)
{
	picture->colorspace = V4L2_COLORSPACE_DEFAULT;
	picture->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	picture->xfer_func = V4L2_XFER_FUNC_DEFAULT;
	picture->quantization = V4L2_QUANTIZATION_DEFAULT;

	switch (primaries) {
	case 1:
		picture->colorspace = V4L2_COLORSPACE_REC709;
		break;
	case 4:
		picture->colorspace = V4L2_COLORSPACE_470_SYSTEM_M;
		break;
	case 5:
		picture->colorspace = V4L2_COLORSPACE_470_SYSTEM_BG;
		break;
	case 6:
		picture->colorspace = V4L2_COLORSPACE_SMPTE170M;
		break;
	case 7:
		picture->colorspace = V4L2_COLORSPACE_SMPTE240M;
		break;
	case 9:
		picture->colorspace = V4L2_COLORSPACE_BT2020;
		break;
	case 11:
		picture->colorspace = V4L2_COLORSPACE_DCI_P3;
		break;
	}

	switch (matrix) {
	case 1:
		picture->ycbcr_enc = V4L2_YCBCR_ENC_709;
		break;
	case 5:
	case 6:
		picture->ycbcr_enc = V4L2_YCBCR_ENC_601;
		break;
	case 7:
		picture->ycbcr_enc = V4L2_YCBCR_ENC_SMPTE240M;
		break;
	case 9:
		picture->ycbcr_enc = V4L2_YCBCR_ENC_BT2020;
		break;
	case 10:
		picture->ycbcr_enc = V4L2_YCBCR_ENC_BT2020_CONST_LUM;
		break;
	}

	switch (transfer) {
	case 1:
	case 6:
	case 14:
	case 15:
		picture->xfer_func = V4L2_XFER_FUNC_709;
		break;
	case 7:
		picture->xfer_func = V4L2_XFER_FUNC_SMPTE240M;
		break;
	case 8:
		picture->xfer_func = V4L2_XFER_FUNC_NONE;
		break;
	case 13:
		picture->xfer_func = V4L2_XFER_FUNC_SRGB;
		break;
	case 16:
		picture->xfer_func = V4L2_XFER_FUNC_SMPTE2084;
		break;
	case 17:
		picture->xfer_func = V4L2_XFER_FUNC_DCI_P3;
		break;
	}

	if (full_range)
		picture->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	else if (primaries || matrix || transfer)
		picture->quantization = V4L2_QUANTIZATION_LIM_RANGE;
}
EXPORT_SYMBOL_GPL(mtk_vcp_vdec_color);

int mtk_vcp_vdec_picture(struct mtk_vcp_vdec_session *session, struct mtk_vcp_vdec_picture *picture)
{
	struct mtk_vcp_vdec_vsi *vsi = session->vsi;

	if (!vsi->pic.width || !vsi->pic.height)
		return -EAGAIN;
	if (vsi->input_driven != VCP_VDEC_INPUT_PUT_FRAME ||
	    vsi->pic.fourcc != V4L2_PIX_FMT_MT21S || vsi->pic.bitdepth != 8 ||
	    !vsi->pic.plane_size[0] || vsi->pic.plane_size[1]) {
		dev_err(session->vcp->dev, "unsupported VDEC capture format %p4cc, depth %u, input mode %u, planes %#x/%#x\n",
			&vsi->pic.fourcc, vsi->pic.bitdepth, vsi->input_driven,
			vsi->pic.plane_size[0], vsi->pic.plane_size[1]);
		return -EOPNOTSUPP;
	}
	*picture = (struct mtk_vcp_vdec_picture) {
		.width = vsi->pic.width,
		.height = vsi->pic.height,
		.stride = vsi->pic.stride,
		.buffer_height = vsi->pic.buffer_height,
		.size = vsi->pic.plane_size[0],
		.min_buffers = vsi->dec.dpb_size,
		.crop = vsi->crop,
	};
	mtk_vcp_vdec_color(picture, vsi->color_desc.primaries, vsi->color_desc.transfer,
			   vsi->color_desc.matrix, vsi->color_desc.full_range);
	return 0;
}
EXPORT_SYMBOL_GPL(mtk_vcp_vdec_picture);

int mtk_vcp_vdec_push_frame(struct mtk_vcp_vdec_session *session, dma_addr_t dma,
			    u64 token, u32 index)
{
	struct mtk_vcp_vdec_set_frame frame = {
		.header = { .command = VCP_VDEC_FRAME_BUFFER, .address = session->address },
		.token = token,
		.luma_dma = dma,
		.metadata_dma = token ? U64_MAX : 0,
		.index = index,
	};
	struct mtk_vcp_vdec_ack ack;
	int ret;

	if (token) {
		ret = mtk_vcp_vdec_pin_buffer(session, true, index);
		if (ret)
			return ret;
	}

	return mtk_vcp_vdec_exchange(session->vcp, session, session->dma, VCP_VDEC_RESOURCE_CHANNEL,
				     &frame, sizeof(frame), VCP_VDEC_FRAME_BUFFER_ACK, &ack);
}
EXPORT_SYMBOL_GPL(mtk_vcp_vdec_push_frame);

int mtk_vcp_vdec_flush(struct mtk_vcp_vdec_session *session, bool drain)
{
	struct mtk_vcp_vdec_command cmd = { VCP_VDEC_RESET, 0, session->address,
					   drain ? VCP_VDEC_DRAIN : 0 };
	struct mtk_vcp_vdec_ack ack;
	int ret;

	ret = mtk_vcp_vdec_exchange(session->vcp, session, session->dma, VCP_VDEC_CHANNEL,
				    &cmd, sizeof(cmd), VCP_VDEC_RESET_ACK, &ack);
	if (ret)
		return ret;
	if (!drain)
		mtk_vcp_vdec_unpin_buffers(session);
	ret = mtk_vcp_vdec_report_frame_buffers(session);
	if (ret)
		return ret;
	return mtk_vcp_vdec_report_stream_buffers(session);
}
EXPORT_SYMBOL_GPL(mtk_vcp_vdec_flush);

struct device *mtk_vcp_vdec_get_core(struct device *dev)
{
	struct platform_device *pdev = mtk_vcp_vdec_find_engine(dev, VCP_VDEC_HW_CORE);

	if (IS_ERR(pdev))
		return ERR_CAST(pdev);
	return &pdev->dev;
}
EXPORT_SYMBOL_GPL(mtk_vcp_vdec_get_core);

static int mtk_vcp_smc(struct mtk_vcp *vcp, unsigned long service,
		       unsigned long command, unsigned long argument)
{
	struct arm_smccc_res res;

	arm_smccc_smc(service, command, argument, 0, 0, 0, 0, 0, &res);
	if (!res.a0)
		return 0;

	dev_err(vcp->dev, "VCP firmware call %#lx/%lu failed: %#lx\n",
		service, command, res.a0);

	return -EIO;
}

static void mtk_vcp_power_off(void *data)
{
	struct mtk_vcp *vcp = data;
	int ret;

	if (vcp->clocks_enabled)
		clk_bulk_disable_unprepare(VCP_NUM_CLOCKS, vcp->clocks);
	ret = pm_runtime_put_sync_suspend(vcp->dev);
	if (ret < 0)
		dev_err(vcp->dev, "failed to suspend VCP: %d\n", ret);
}

static int mtk_vcp_halt_and_reset(struct mtk_vcp *vcp)
{
	u32 status;
	int ret;

	if (vcp->tcm_size == SZ_256K) {
		writel(VCP_GIPC_HALT, vcp->cfg + VCP_GIPC_SET);
		if (readl_poll_timeout(vcp->core + VCP_CORE_STATUS, status,
				       (status & VCP_CORE_HALTED) == VCP_CORE_HALTED,
				       1000, 500000))
			dev_warn(vcp->dev, "VCP halt timed out, status %#x\n", status);
	}

	ret = mtk_vcp_smc(vcp, MTK_SIP_TINYSYS_VCP_CONTROL, VCP_RESET_ASSERT, 1);
	WRITE_ONCE(vcp->tcm_size, 0);
	vcp->dma_unsafe = ret != 0;
	if (!ret) {
		vcp->generation++;
		if (vcp->quarantined_venc) {
			mtk_vcp_venc_free_session(vcp->quarantined_venc);
			vcp->quarantined_venc = NULL;
		}
	}
	if (!ret && vcp->quarantined) {
		mtk_vcp_vdec_free_session(vcp->quarantined);
		vcp->quarantined = NULL;
	}
	return ret;
}

static void mtk_vcp_stop(void *data)
{
	struct mtk_vcp *vcp = data;

	if (vcp->clocks_enabled && vcp->dma_unsafe)
		mtk_vcp_halt_and_reset(vcp);
}

static void mtk_vcp_free_dma(void *data)
{
	struct mtk_vcp *vcp = data;

	if (!vcp->dma_unsafe)
		dma_free_coherent(vcp->dev, VCP_DRAM_WINDOW_SIZE, vcp->dma_base, vcp->dma);
}

static void mtk_vcp_disable_dapc(void *data)
{
	struct mtk_vcp *vcp = data;

	mtk_vcp_smc(vcp, MTK_SIP_KERNEL_DAPC_MMUP_CONTROL, 0, 0);
}

static void mtk_vcp_ready_rx(struct mbox_client *client, void *msg)
{
	struct mtk_vcp *vcp = container_of(client, struct mtk_vcp, ready_client);
	const struct mtk_ipi_info *info = msg;

	if ((info->irq_status & VCP_READY_BIT) && READ_ONCE(vcp->awaiting_ready)) {
		WRITE_ONCE(vcp->tcm_size, get_unaligned_le32(info->msg + VCP_READY_OFFSET));
		complete(&vcp->ready);
	}
}

static void mtk_vcp_release_ready(void *data)
{
	struct mtk_vcp *vcp = data;

	mbox_free_channel(vcp->ready_chan);
}

static dma_addr_t mtk_vcp_unpack_iova(u32 address)
{
	return (address & GENMASK(31, 4)) | ((u64)(address & 0xf) << 32);
}

static void mtk_vcp_unmap_boot_memory(void *data)
{
	struct mtk_vcp *vcp = data;

	iommu_unmap(vcp->boot_domain, vcp->boot_iova, vcp->boot_size);
}

static bool mtk_vcp_boot_range_valid(dma_addr_t base, size_t size,
				     dma_addr_t address, u32 length)
{
	return length && address >= base && length <= size &&
	       address - base <= size - length;
}

static int mtk_vcp_map_boot_memory(struct mtk_vcp *vcp)
{
	struct device *dev = vcp->dev;
	struct iommu_domain *domain = iommu_get_domain_for_dev(dev);
	dma_addr_t loader = mtk_vcp_unpack_iova(readl(vcp->tcm + VCP_BOOT_LOADER));
	dma_addr_t code = mtk_vcp_unpack_iova(readl(vcp->tcm + VCP_BOOT_CODE));
	dma_addr_t dram = mtk_vcp_unpack_iova(readl(vcp->tcm + VCP_BOOT_DRAM));
	struct device_node *node;
	struct reserved_mem *memory;
	u32 loader_len = readl(vcp->tcm + VCP_BOOT_LOADER + sizeof(u32));
	u32 code_len = readl(vcp->tcm + VCP_BOOT_CODE + sizeof(u32));
	u32 dram_len = readl(vcp->tcm + VCP_BOOT_DRAM + sizeof(u32));
	int ret;

	if (!domain)
		return dev_err_probe(dev, -ENODEV, "no VCP boot IOMMU domain\n");

	node = of_parse_phandle(dev->of_node, "memory-region", 0);
	if (!node)
		node = of_find_compatible_node(NULL, NULL, "mediatek,me_vcp_reserved");
	if (!node)
		node = of_find_node_by_path("/reserved-memory/mblock-33-me_vcp_reserved");
	if (!node)
		return dev_err_probe(dev, -ENODEV, "missing VCP boot memory reservation\n");
	memory = of_reserved_mem_lookup(node);
	of_node_put(node);
	if (!memory || !IS_ALIGNED(memory->base, PAGE_SIZE) ||
	    !IS_ALIGNED(memory->size, PAGE_SIZE) || memory->size > SZ_32M ||
	    !IS_ALIGNED(loader, PAGE_SIZE) || loader < VCP_BOOT_APERTURE_BASE ||
	    loader > VCP_BOOT_APERTURE_END - memory->size ||
	    !mtk_vcp_boot_range_valid(loader, memory->size, loader, loader_len) ||
	    !mtk_vcp_boot_range_valid(loader, memory->size, code, code_len) ||
	    !mtk_vcp_boot_range_valid(loader, memory->size, dram, dram_len))
		return dev_err_probe(dev, -EINVAL, "invalid VCP boot memory layout\n");

	/*
	 * LK supplies the remote addresses in TCM and reserves their physical
	 * backing together. The boot reservation is accessed by the VCP through
	 * the IOMMU and stays outside the host CPU address space.
	 */
	if (iommu_iova_to_phys(domain, loader) == memory->base &&
	    iommu_iova_to_phys(domain, code) == memory->base + code - loader &&
	    iommu_iova_to_phys(domain, dram) == memory->base + dram - loader)
		return 0;

	ret = iommu_map(domain, loader, memory->base, memory->size,
			IOMMU_READ | IOMMU_WRITE, GFP_KERNEL);
	if (ret)
		return dev_err_probe(dev, ret, "mapping VCP boot memory for the firmware\n");

	vcp->boot_domain = domain;
	vcp->boot_iova = loader;
	vcp->boot_size = memory->size;
	dev_dbg(dev, "VCP boot IOVA %pad maps %pa for %#zx bytes\n",
		&loader, &memory->base, vcp->boot_size);

	return devm_add_action_or_reset(dev, mtk_vcp_unmap_boot_memory, vcp);
}

static int mtk_vcp_boot(struct mtk_vcp *vcp)
{
	struct device *dev = vcp->dev;
	struct clk *mmup = vcp->clocks[VCP_CLK_MMUP].clk;
	dma_addr_t address = vcp->dma;
	unsigned long ready;
	int ret;

	/* The aligned IOVA's top bits occupy the low bits of the register. */
	writel(mtk_vcp_pack_iova(address), vcp->core + VCP_CORE_DRAM_ADDR);
	writel(VCP_DRAM_WINDOW_SIZE, vcp->core + VCP_CORE_DRAM_SIZE);

	ret = clk_set_parent(mmup, vcp->clocks[VCP_CLK_REF].clk);
	if (ret)
		return dev_err_probe(dev, ret, "selecting VCP reference clock\n");

	ret = clk_set_parent(mmup, vcp->clocks[VCP_CLK_PLL].clk);
	if (ret)
		return dev_err_probe(dev, ret, "selecting VCP PLL clock\n");

	WRITE_ONCE(vcp->tcm_size, 0);
	reinit_completion(&vcp->ready);
	WRITE_ONCE(vcp->awaiting_ready, true);
	vcp->dma_unsafe = true;
	/* Publish the initialized DMA window before starting the remote core. */
	dma_wmb();
	ret = mtk_vcp_smc(vcp, MTK_SIP_TINYSYS_VCP_CONTROL, VCP_RESET_RELEASE, 1);
	if (ret) {
		WRITE_ONCE(vcp->awaiting_ready, false);
		return ret;
	}

	ready = wait_for_completion_timeout(&vcp->ready, msecs_to_jiffies(VCP_READY_TIMEOUT_MS));
	WRITE_ONCE(vcp->awaiting_ready, false);
	if (!ready) {
		return dev_err_probe(dev, -ETIMEDOUT,
				     "VCP READY timed out, status %#x reset %#x PCs %#x/%#x LR %#x\n",
				     readl(vcp->core + VCP_CORE_STATUS),
				     readl(vcp->core + VCP_CORE_RESET),
				     readl(vcp->core + VCP_CORE_HART0_PC),
				     readl(vcp->core + VCP_CORE_HART1_PC),
				     readl(vcp->core + VCP_CORE_HART0_LR));
	}

	writel(0xff, vcp->cfg + VCP_TO_SPM_CLR);
	if (vcp->tcm_size != SZ_256K)
		return dev_err_probe(dev, -EIO, "unexpected VCP TCM size %#x\n",
				     vcp->tcm_size);

	return 0;
}

static int mtk_vcp_restart(struct mtk_vcp *vcp)
{
	int ret;

	if (!vcp->clocks_enabled || !vcp->boot_tcm)
		return -EIO;

	ret = mtk_vcp_smc(vcp, MTK_SIP_KERNEL_DAPC_MMUP_CONTROL, 1, 0);
	if (ret)
		return ret;
	if (vcp->dma_unsafe) {
		ret = mtk_vcp_halt_and_reset(vcp);
		if (ret)
			return ret;
	}

	/* The bootloader's SRAM image can be lost when the domain powers down. */
	memcpy_toio(vcp->tcm, vcp->boot_tcm, SZ_256K);
	memset(vcp->dma_base, 0, VCP_DRAM_WINDOW_SIZE);
	/* Complete the SRAM and DMA writes before releasing reset. */
	wmb();
	ret = mtk_vcp_boot(vcp);
	if (ret)
		mtk_vcp_halt_and_reset(vcp);
	return ret;
}

static int mtk_vcp_start(struct mtk_vcp *vcp)
{
	struct device *dev = vcp->dev;
	int ret;

	ret = mtk_vcp_smc(vcp, MTK_SIP_KERNEL_DAPC_MMUP_CONTROL, 1, 0);
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(dev, mtk_vcp_disable_dapc, vcp);
	if (ret)
		return ret;

	ret = mtk_vcp_map_boot_memory(vcp);
	if (ret)
		return ret;
	vcp->boot_tcm = devm_kmalloc(dev, SZ_256K, GFP_KERNEL);
	if (!vcp->boot_tcm)
		return -ENOMEM;
	memcpy_fromio(vcp->boot_tcm, vcp->tcm, SZ_256K);

	vcp->ready_chan = mbox_request_channel_byname(&vcp->ready_client, "ready");
	if (IS_ERR(vcp->ready_chan))
		return dev_err_probe(dev, PTR_ERR(vcp->ready_chan), "READY mailbox\n");

	ret = devm_add_action_or_reset(dev, mtk_vcp_release_ready, vcp);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, mtk_vcp_stop, vcp);
	if (ret)
		return ret;

	ret = mtk_vcp_boot(vcp);
	if (ret)
		return ret;
	return 0;
}

static void mtk_vcp_unregister_vdec(void *data)
{
	platform_device_unregister(data);
}

static bool mtk_vcp_has_vdec(struct device *dev)
{
	unsigned int i;

	for (i = 0; i < VCP_VDEC_HW_COUNT; i++) {
		struct device_node *node;
		bool available;

		node = of_parse_phandle(dev->of_node, "mediatek,vdec-hw", i);
		available = of_device_is_available(node);
		of_node_put(node);
		if (!available)
			return false;
	}
	return true;
}

static int mtk_vcp_link_larb(struct mtk_vcp *vcp, struct device *core)
{
	struct device_node *node;
	struct platform_device *pdev;
	struct device_link *link;
	int ret = 0;

	node = of_parse_phandle(core->of_node, "mediatek,larb", 0);
	if (!node)
		return -EINVAL;
	pdev = of_find_device_by_node(node);
	of_node_put(node);
	if (!pdev)
		return -EPROBE_DEFER;

	link = device_link_add(vcp->dev, &pdev->dev, DL_FLAG_AUTOREMOVE_CONSUMER);
	if (!link)
		ret = -EINVAL;
	else if (!device_is_bound(&pdev->dev))
		ret = -EPROBE_DEFER;
	else
		vcp->core_larb = &pdev->dev;
	platform_device_put(pdev);
	return ret;
}

static int mtk_vcp_link_vdec_engines(struct mtk_vcp *vcp)
{
	struct device *dev = vcp->dev;
	unsigned int i;

	if (!IS_ENABLED(CONFIG_VIDEO_MEDIATEK_VCP) || !mtk_vcp_has_vdec(dev))
		return 0;

	for (i = 0; i < VCP_VDEC_HW_COUNT; i++) {
		struct platform_device *pdev = mtk_vcp_vdec_find_engine(dev, i);
		struct device_link *link;
		int ret = 0;

		if (IS_ERR(pdev))
			return PTR_ERR(pdev);
		link = device_link_add(dev, &pdev->dev, DL_FLAG_AUTOREMOVE_CONSUMER);
		if (!link)
			ret = -EINVAL;
		else if (!device_is_bound(&pdev->dev))
			ret = -EPROBE_DEFER;
		else if (i == VCP_VDEC_HW_CORE)
			ret = mtk_vcp_link_larb(vcp, &pdev->dev);
		platform_device_put(pdev);
		if (ret)
			return ret;
	}
	return 0;
}

static int mtk_vcp_register_vdec(struct mtk_vcp *vcp)
{
	struct platform_device *child;

	if (!IS_ENABLED(CONFIG_VIDEO_MEDIATEK_VCP) || !mtk_vcp_has_vdec(vcp->dev))
		return 0;

	child = platform_device_register_data(vcp->dev, MTK_VCP_VDEC_DEVICE_NAME,
					      PLATFORM_DEVID_AUTO, NULL, 0);
	if (IS_ERR(child))
		return dev_err_probe(vcp->dev, PTR_ERR(child), "registering VDEC device\n");
	return devm_add_action_or_reset(vcp->dev, mtk_vcp_unregister_vdec, child);
}

static int mtk_vcp_register_venc(struct mtk_vcp *vcp)
{
	struct device *dev = vcp->dev;
	struct platform_device *child;
	struct device_node *node;
	bool available;

	if (!IS_ENABLED(CONFIG_VIDEO_MEDIATEK_VCODEC))
		return 0;
	node = of_parse_phandle(dev->of_node, "mediatek,venc-hw", 0);
	available = of_device_is_available(node);
	of_node_put(node);
	if (!available)
		return 0;
	child = platform_device_register_data(dev, MTK_VCP_VENC_DEVICE_NAME,
					      PLATFORM_DEVID_AUTO, NULL, 0);
	if (IS_ERR(child))
		return PTR_ERR(child);
	return devm_add_action_or_reset(dev, mtk_vcp_unregister_vdec, child);
}

static int mtk_vcp_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mtk_vcp *vcp;
	struct resource *tcm;
	dma_addr_t address;
	int ret;

	vcp = devm_kzalloc_obj(dev, *vcp);
	if (!vcp)
		return -ENOMEM;

	vcp->dev = dev;
	vcp->ready_client.dev = dev;
	vcp->ready_client.tx_block = true;
	vcp->ready_client.tx_tout = 300;
	vcp->ready_client.rx_callback = mtk_vcp_ready_rx;
	init_completion(&vcp->ready);

	ret = mtk_vcp_link_vdec_engines(vcp);
	if (ret)
		return dev_err_probe(dev, ret, "linking VDEC engines\n");

	vcp->cfg = devm_platform_ioremap_resource_byname(pdev, "cfg");
	if (IS_ERR(vcp->cfg))
		return PTR_ERR(vcp->cfg);
	vcp->core = devm_platform_ioremap_resource_byname(pdev, "core");
	if (IS_ERR(vcp->core))
		return PTR_ERR(vcp->core);
	tcm = platform_get_resource_byname(pdev, IORESOURCE_MEM, "tcm");
	if (!tcm || resource_size(tcm) < SZ_256K)
		return dev_err_probe(dev, -EINVAL, "invalid VCP TCM resource\n");
	vcp->tcm = devm_ioremap_resource(dev, tcm);
	if (IS_ERR(vcp->tcm))
		return PTR_ERR(vcp->tcm);

	vcp->clocks[VCP_CLK_MMUP].id = "mmup";
	vcp->clocks[VCP_CLK_PLL].id = "pll";
	vcp->clocks[VCP_CLK_REF].id = "ref";
	ret = devm_clk_bulk_get(dev, VCP_NUM_CLOCKS, vcp->clocks);
	if (ret)
		return dev_err_probe(dev, ret, "getting VCP clocks\n");

	if (!device_iommu_mapped(dev))
		return dev_err_probe(dev, -ENODEV, "VCP needs an IOMMU DMA window\n");

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(34));
	if (ret)
		return dev_err_probe(dev, ret, "setting VCP DMA mask\n");

	vcp->dma_base = dma_alloc_coherent(dev, VCP_DRAM_WINDOW_SIZE, &address, GFP_KERNEL);
	if (!vcp->dma_base)
		return dev_err_probe(dev, -ENOMEM, "allocating VCP DMA window\n");
	vcp->dma = address;
	ret = devm_add_action_or_reset(dev, mtk_vcp_free_dma, vcp);
	if (ret)
		return ret;
	if (!IS_ALIGNED(address, 16) || address < VCP_DRAM_APERTURE_BASE ||
	    address > VCP_DRAM_APERTURE_END - VCP_DRAM_WINDOW_SIZE)
		return dev_err_probe(dev, -EIO, "invalid VCP DMA address %pad\n", &address);

	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	ret = pm_runtime_resume_and_get(dev);
	if (ret)
		return dev_err_probe(dev, ret, "powering VCP\n");

	ret = clk_bulk_prepare_enable(VCP_NUM_CLOCKS, vcp->clocks);
	if (ret) {
		pm_runtime_put_sync_suspend(dev);
		return dev_err_probe(dev, ret, "enabling VCP clocks\n");
	}
	vcp->clocks_enabled = true;

	ret = devm_add_action_or_reset(dev, mtk_vcp_power_off, vcp);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, vcp);
	ret = mtk_vcp_larb_get(vcp);
	if (ret)
		return dev_err_probe(dev, ret == -EAGAIN ? -EPROBE_DEFER : ret,
				     "powering the VDEC SMI route\n");
	ret = mtk_vcp_start(vcp);
	if (vcp->core_larb && vcp->dma_unsafe) {
		int reset_ret = mtk_vcp_halt_and_reset(vcp);

		ret = ret ?: reset_ret;
	}
	mtk_vcp_larb_put(vcp);
	if (ret)
		return ret;
	ret = mtk_vcp_register_vdec(vcp);
	if (ret)
		return ret;
	return mtk_vcp_register_venc(vcp);
}

static int mtk_vcp_suspend(struct device *dev)
{
	struct mtk_vcp *vcp = dev_get_drvdata(dev);
	int ret;

	if (!vcp->clocks_enabled)
		return 0;
	if (vcp->dma_unsafe) {
		ret = mtk_vcp_halt_and_reset(vcp);
		if (ret)
			return ret;
	}

	clk_bulk_disable_unprepare(VCP_NUM_CLOCKS, vcp->clocks);
	vcp->clocks_enabled = false;
	return 0;
}

static int mtk_vcp_resume(struct device *dev)
{
	struct mtk_vcp *vcp = dev_get_drvdata(dev);
	int ret;

	if (vcp->clocks_enabled)
		return 0;
	ret = clk_bulk_prepare_enable(VCP_NUM_CLOCKS, vcp->clocks);
	if (ret)
		return ret;
	vcp->clocks_enabled = true;

	/* Reboot the firmware when the first decoder session is opened. */
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(mtk_vcp_pm_ops, mtk_vcp_suspend, mtk_vcp_resume);

static const struct of_device_id mtk_vcp_of_match[] = {
	{ .compatible = "mediatek,mt6983-vcp" },
	{}
};
MODULE_DEVICE_TABLE(of, mtk_vcp_of_match);

static struct platform_driver mtk_vcp_driver = {
	.probe = mtk_vcp_probe,
	.driver = {
		.name = "mtk-vcp",
		.of_match_table = mtk_vcp_of_match,
		.pm = pm_sleep_ptr(&mtk_vcp_pm_ops),
	},
};

static const struct of_device_id mtk_vcp_vdec_engine_of_match[] = {
	{ .compatible = "mediatek,mt6983-vdec-core" },
	{ .compatible = "mediatek,mt6983-vdec-lat" },
	{}
};
MODULE_DEVICE_TABLE(of, mtk_vcp_vdec_engine_of_match);

static struct platform_driver mtk_vcp_vdec_engine_driver = {
	.probe = mtk_vcp_vdec_engine_probe,
	.driver = {
		.name = "mtk-vcp-vdec-engine",
		.of_match_table = mtk_vcp_vdec_engine_of_match,
	},
};

static const struct of_device_id mtk_vcp_venc_engine_of_match[] = {
	{ .compatible = "mediatek,mt6983-venc-engine" },
	{}
};
MODULE_DEVICE_TABLE(of, mtk_vcp_venc_engine_of_match);

static struct platform_driver mtk_vcp_venc_engine_driver = {
	.probe = mtk_vcp_venc_engine_probe,
	.driver = {
		.name = "mtk-vcp-venc-engine",
		.of_match_table = mtk_vcp_venc_engine_of_match,
	},
};

static struct platform_driver * const mtk_vcp_drivers[] = {
	&mtk_vcp_vdec_engine_driver,
	&mtk_vcp_venc_engine_driver,
	&mtk_vcp_driver,
};

static int __init mtk_vcp_init(void)
{
	return platform_register_drivers(mtk_vcp_drivers, ARRAY_SIZE(mtk_vcp_drivers));
}
module_init(mtk_vcp_init);

static void __exit mtk_vcp_exit(void)
{
	platform_unregister_drivers(mtk_vcp_drivers, ARRAY_SIZE(mtk_vcp_drivers));
}
module_exit(mtk_vcp_exit);

MODULE_DESCRIPTION("MediaTek MT6983 Video Control Processor");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
