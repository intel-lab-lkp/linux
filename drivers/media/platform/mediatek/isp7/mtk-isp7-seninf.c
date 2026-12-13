// SPDX-License-Identifier: GPL-2.0-only
/* MT6983 SENINF 3.0 receiver, based on MediaTek's ISP7.1 SENINF driver. */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/math64.h>
#include <linux/of.h>
#include <linux/of_graph.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <media/mipi-csi2.h>

#include "mtk-isp7.h"

#define SENINF_TOP_MUX			0x0010
#define SENINF_TOP_MUX_INPUT		GENMASK(4, 0)
#define SENINF_TOP_PHY(p)		(0x0040 + (p) * 4)
#define SENINF_TOP_DPHY_EN		BIT(0)
#define SENINF_TOP_CPHY_EN		BIT(1)
#define SENINF_TOP_SPLIT_MODE		GENMASK(9, 8)
#define SENINF_CTRL(i)			(0x0200 + (i) * 0x1000)
#define SENINF_EN			BIT(0)
#define SENINF_CSI2_CTRL(i)		(0x0210 + (i) * 0x1000)
#define SENINF_CSI2_ENABLE		BIT(0)
#define SENINF_CSI2_RESET		BIT(4)

#define SENINF_CSI2(i)			(0x0a00 + (i) * 0x1000)
#define CSI2_EN				0x0000
#define CSI2_OPT			0x0004
#define CSI2_OPT_ECC_ENABLE		BIT(1)
#define CSI2_OPT_BYTE_TO_PIXEL		BIT(2)
#define CSI2_OPT_IMAGE_ENABLE		BIT(4)
#define CSI2_OPT_FIFO_PUSH_ENABLE	GENMASK(21, 16)
#define CSI2_HDR			0x0008
#define CSI2_RESYNC			0x0010
#define CSI2_RESYNC_DMY_CNT		GENMASK(31, 28)
#define CSI2_RESYNC_DMY_CYCLE		GENMASK(27, 16)
#define CSI2_RESYNC_DMY_EN		GENMASK(15, 12)
#define CSI2_DI0			0x0020
#define CSI2_DI_DT			GENMASK(21, 16)
#define CSI2_DI_DT_INTERLEAVE		BIT(4)
#define CSI2_DI_VC_INTERLEAVE		BIT(0)
#define CSI2_CH0			0x0060
#define CSI2_DI0_ENABLE			BIT(8)
#define CSI2_IRQ_STATUS			0x00c8
#define CSI2_LINE_FRAME			0x00d0
#define CSI2_LAST_PACKET		0x00d4
#define CSI2_PACKET_COUNT		0x00dc
#define CSI2_DEBUG			0x00e0
#define CSI2_DEBUG_PACKET_COUNT		BIT(17)

#define SENINF_MUX1_CTRL		0x0d00
#define SENINF_MUX1_ENABLE		BIT(0)
#define SENINF_MUX1_RESET		GENMASK(2, 1)
#define SENINF_MUX1_SOURCE		0x0d04
#define SENINF_MUX_PIX_MODE		GENMASK(9, 8)
#define SENINF_MUX_FIFO_ENABLE		GENMASK(20, 16)
#define SENINF_MUX_CHAN0		8
#define SENINF_MUX1_IRQ_STATUS		0x0d18
#define SENINF_CAMMUX(i)		(0x0400 + (i) * 0x20)
#define CAMMUX_CTRL			0x00
#define CAMMUX_PIX_MODE			GENMASK(9, 8)
#define CAMMUX_ENABLE			BIT(7)
#define CAMMUX_CHECK			BIT(15)
#define CAMMUX_OPT			0x04
#define CAMMUX_DT			GENMASK(13, 8)
#define CAMMUX_DT_ENABLE		BIT(15)
#define CAMMUX_VC_ENABLE		BIT(7)
#define CAMMUX_IRQ_STATUS		0x0c
#define CAMMUX_EXPECTED			0x14
#define CAMMUX_MEASURED			0x18

#define RX_ANA0				0x0000
#define RX_BG_CORE_EN			BIT(0)
#define RX_BG_LPF_EN			BIT(1)
#define RX_HS_MODE			GENMASK(7, 6)
#define RX_CLOCK_SEL			GENMASK(10, 8)
#define RX_CLOCK_MODE			GENMASK(14, 12)
#define RX_CPHY_EN			BIT(20)
#define RX_THRESHOLD			0x0004
#define RX_THRESHOLD_MASK		0x00070f77
#define RX_THRESHOLD_DEFAULT		0x00020844
#define RX_TERM_MASK			0x00001f1f
#define RX_TERM_50_OHM			0x00001010
#define RX_TERM0			0x0008
#define RX_TERM0_ALP_MASK		0x77000000
#define RX_TERM0_ALP_DEFAULT		0x44000000
#define RX_TERM1			0x000c
#define RX_TERM2			0x0010
#define RX_EQUALIZER			0x0014
#define RX_EQ_MASK			GENMASK(10, 0)
#define RX_EQ_LOW_RATE			(BIT(6) | BIT(2))
#define RX_CALIBRATION			0x0020
#define RX_EQ_OFFSET_CAL_EN		GENMASK(21, 16)
#define RX_ASYNC_FIFO			0x00f4
#define RX_DUMMY_ENABLE			BIT(2)
#define RX_ASYNC_MODE			GENMASK(7, 4)
#define RX_DUMMY_PREPARE		GENMASK(19, 16)
#define RX_DUMMY_COUNT			GENMASK(23, 20)

#define DPHY_LANE_ENABLE		0x0000
#define DPHY_CLOCK0_ENABLE		BIT(0)
#define DPHY_DATA_ENABLE		GENMASK(11, 8)
#define DPHY_LANE_ROUTE			0x0004
#define DPHY_ROUTE_MUX_ENABLE		BIT(31)
#define DPHY_ROUTE_CLK0			GENMASK(2, 0)
#define DPHY_ROUTE_D0			GENMASK(10, 8)
#define DPHY_ROUTE_D1			GENMASK(14, 12)
#define DPHY_ROUTE_D2			GENMASK(18, 16)
#define DPHY_ROUTE_D3			GENMASK(22, 20)
#define DPHY_CLOCK0_HS			0x0010
#define DPHY_CLOCK1_HS			0x0014
#define DPHY_DATA_HS(lane)		(0x0020 + (lane) * 4)
#define DPHY_SETTLE			GENMASK(23, 16)
#define DPHY_TRAIL			GENMASK(15, 8)
#define DPHY_TRAIL_EN			BIT(29)
#define DPHY_RX_SPARE			0x00f0

struct mtk_seninf {
	struct device *dev;
	void __iomem *base;
	void __iomem *rx;
	struct clk *core;
	struct clk *timing;
	struct clk_bulk_data port_clks[SENINF_NUM_PORTS];
};

static const unsigned int rx_offsets[SENINF_NUM_PORTS] = {
	0, 0x10000, 0x4000, 0x14000, 0x8000, 0xc000,
};

static void seninf_update(void __iomem *reg, u32 mask, u32 value)
{
	writel((readl(reg) & ~mask) | value, reg);
}

static void seninf_rx_power(void __iomem *rx, bool on)
{
	seninf_update(rx + RX_CALIBRATION, RX_EQ_OFFSET_CAL_EN, 0);
	seninf_update(rx + RX_ANA0, RX_BG_LPF_EN | RX_BG_CORE_EN, 0);
	fsleep(200);
	if (!on)
		return;

	seninf_update(rx + RX_ANA0, RX_BG_CORE_EN, RX_BG_CORE_EN);
	fsleep(30);
	seninf_update(rx + RX_ANA0, RX_BG_LPF_EN, RX_BG_LPF_EN);
	udelay(1);
	seninf_update(rx + RX_CALIBRATION, RX_EQ_OFFSET_CAL_EN, RX_EQ_OFFSET_CAL_EN);
}

static void seninf_rx_config(void __iomem *rx, bool clock_lane)
{
	u32 conf = RX_CLOCK_SEL | RX_HS_MODE;

	if (clock_lane)
		conf |= BIT(14);
	seninf_update(rx + RX_ANA0, RX_CPHY_EN | RX_CLOCK_SEL | RX_CLOCK_MODE |
		      RX_HS_MODE, conf);
	seninf_update(rx + RX_THRESHOLD, RX_THRESHOLD_MASK, RX_THRESHOLD_DEFAULT);
	seninf_update(rx + RX_TERM0, RX_TERM_MASK | RX_TERM0_ALP_MASK,
		      RX_TERM_50_OHM | RX_TERM0_ALP_DEFAULT);
	seninf_update(rx + RX_TERM1, RX_TERM_MASK, RX_TERM_50_OHM);
	seninf_update(rx + RX_TERM2, RX_TERM_MASK, RX_TERM_50_OHM);
	seninf_update(rx + RX_EQUALIZER, RX_EQ_MASK, RX_EQ_LOW_RATE);
}

static void seninf_dphy_config(void __iomem *rx, unsigned long clock, u64 rate)
{
	void __iomem *dphy = rx + 0x2000;
	unsigned int settle, trail, lane;
	u64 max_trail_ns = div64_u64(224ULL * NSEC_PER_SEC, rate);
	u32 hs;

	/* Use a 100 ns settle time and the stock sensors' ~75 ns TX trail. */
	settle = DIV_ROUND_UP_ULL((u64)clock * 100, NSEC_PER_SEC);
	hs = FIELD_PREP(DPHY_SETTLE, settle);
	if (max_trail_ns > 75) {
		trail = DIV_ROUND_UP_ULL(clock * (max_trail_ns - 75), NSEC_PER_SEC);
		hs |= FIELD_PREP(DPHY_TRAIL, min(trail, 255U)) | DPHY_TRAIL_EN;
	}

	for (lane = 0; lane < 4; lane++)
		writel(hs, dphy + DPHY_DATA_HS(lane));
	writel(0, dphy + DPHY_CLOCK0_HS);
	writel(0, dphy + DPHY_CLOCK1_HS);
	writel(DPHY_ROUTE_MUX_ENABLE | FIELD_PREP(DPHY_ROUTE_CLK0, 2) |
	       FIELD_PREP(DPHY_ROUTE_D0, 1) | FIELD_PREP(DPHY_ROUTE_D1, 3) |
	       FIELD_PREP(DPHY_ROUTE_D2, 0) | FIELD_PREP(DPHY_ROUTE_D3, 4),
	       dphy + DPHY_LANE_ROUTE);
	writel(DPHY_CLOCK0_ENABLE | DPHY_DATA_ENABLE, dphy + DPHY_LANE_ENABLE);
	writel(0xf1, dphy + DPHY_RX_SPARE);

	seninf_rx_config(rx, true);
	seninf_rx_config(rx + 0x1000, false);
	writel(RX_DUMMY_ENABLE | FIELD_PREP(RX_ASYNC_MODE, 5) |
	       FIELD_PREP(RX_DUMMY_PREPARE, 4) | FIELD_PREP(RX_DUMMY_COUNT, 1),
	       rx + RX_ASYNC_FIFO);
	seninf_rx_power(rx, true);
	seninf_rx_power(rx + 0x1000, true);
}

int mtk_seninf_start(struct mtk_seninf *seninf, unsigned int port,
		     unsigned int width, unsigned int height,
		     unsigned int pixel_mode, unsigned int cammux, u64 link_freq)
{
	void __iomem *base = seninf->base;
	void __iomem *mux = base + SENINF_CAMMUX(cammux);
	unsigned int input = port * 2;
	void __iomem *csi = base + SENINF_CSI2(input);
	u64 rate = link_freq * 2;
	unsigned long clock;
	u32 cycles;
	int ret;

	if (port >= SENINF_NUM_PORTS || !link_freq || rate >= 2500000000ULL)
		return -EINVAL;

	ret = pm_runtime_resume_and_get(seninf->dev);
	if (ret < 0)
		return ret;
	ret = clk_prepare_enable(seninf->core);
	if (ret)
		goto suspend;
	ret = clk_prepare_enable(seninf->timing);
	if (ret)
		goto disable_core;
	ret = clk_prepare_enable(seninf->port_clks[port].clk);
	if (ret)
		goto disable_timing;

	clock = clk_get_rate(seninf->port_clks[port].clk);
	cycles = div64_u64(64ULL * clock, rate) + 1;
	seninf_update(base + SENINF_CSI2_CTRL(input), SENINF_CSI2_RESET,
		      SENINF_CSI2_RESET);
	udelay(1);
	seninf_update(base + SENINF_CSI2_CTRL(input), SENINF_CSI2_RESET, 0);
	writel(0, csi + CSI2_EN);
	writel(CSI2_OPT_ECC_ENABLE | CSI2_OPT_BYTE_TO_PIXEL |
	       CSI2_OPT_IMAGE_ENABLE | CSI2_OPT_FIFO_PUSH_ENABLE, csi + CSI2_OPT);
	writel(0, csi + CSI2_HDR);
	writel(FIELD_PREP(CSI2_RESYNC_DMY_CNT, 3) |
	       FIELD_PREP(CSI2_RESYNC_DMY_CYCLE, cycles) |
	       FIELD_PREP(CSI2_RESYNC_DMY_EN, 15) | 0x106, csi + CSI2_RESYNC);
	writel(FIELD_PREP(CSI2_DI_DT, MIPI_CSI2_DT_RAW10) |
	       CSI2_DI_DT_INTERLEAVE | CSI2_DI_VC_INTERLEAVE, csi + CSI2_DI0);
	writel(CSI2_DI0_ENABLE, csi + CSI2_CH0);
	writel(CSI2_DEBUG_PACKET_COUNT, csi + CSI2_DEBUG);
	writel(U32_MAX, csi + CSI2_IRQ_STATUS);
	seninf_update(base + SENINF_TOP_PHY(port),
		      SENINF_TOP_DPHY_EN | SENINF_TOP_CPHY_EN | SENINF_TOP_SPLIT_MODE,
		      SENINF_TOP_DPHY_EN);
	seninf_dphy_config(seninf->rx + rx_offsets[port], clock, rate);
	writel(0xf, csi + CSI2_EN);
	seninf_update(base + SENINF_CSI2_CTRL(input), SENINF_CSI2_ENABLE,
		      SENINF_CSI2_ENABLE);
	writel(SENINF_EN, base + SENINF_CTRL(input));

	writel(SENINF_MUX1_ENABLE, base + SENINF_MUX1_CTRL);
	writel(SENINF_MUX_FIFO_ENABLE | FIELD_PREP(SENINF_MUX_PIX_MODE, pixel_mode) |
	       SENINF_MUX_CHAN0, base + SENINF_MUX1_SOURCE);
	writel(SENINF_MUX1_ENABLE | SENINF_MUX1_RESET, base + SENINF_MUX1_CTRL);
	udelay(1);
	writel(SENINF_MUX1_ENABLE, base + SENINF_MUX1_CTRL);
	seninf_update(base + SENINF_TOP_MUX, SENINF_TOP_MUX_INPUT,
		      FIELD_PREP(SENINF_TOP_MUX_INPUT, input));
	writel(FIELD_PREP(CAMMUX_DT, MIPI_CSI2_DT_RAW10) |
	       CAMMUX_DT_ENABLE | CAMMUX_VC_ENABLE, mux + CAMMUX_OPT);
	writel(height << 16 | width, mux + CAMMUX_EXPECTED);
	writel(CAMMUX_CHECK | CAMMUX_ENABLE |
	       FIELD_PREP(CAMMUX_PIX_MODE, pixel_mode), mux + CAMMUX_CTRL);
	return 0;

disable_timing:
	clk_disable_unprepare(seninf->timing);
disable_core:
	clk_disable_unprepare(seninf->core);
suspend:
	pm_runtime_put(seninf->dev);
	return ret;
}

void mtk_seninf_stop(struct mtk_seninf *seninf, unsigned int port,
		     unsigned int cammux)
{
	void __iomem *base = seninf->base;
	void __iomem *rx = seninf->rx + rx_offsets[port];
	void __iomem *csi = base + SENINF_CSI2(port * 2);
	void __iomem *mux = base + SENINF_CAMMUX(cammux);

	dev_dbg(seninf->dev,
		"CSI%u packets %08x status %08x opt %08x last %08x line/frame %08x, cammux %08x size %08x\n",
		port, readl(csi + CSI2_PACKET_COUNT), readl(csi + CSI2_IRQ_STATUS),
		readl(csi + CSI2_OPT), readl(csi + CSI2_LAST_PACKET),
		readl(csi + CSI2_LINE_FRAME),
		readl(mux + CAMMUX_IRQ_STATUS), readl(mux + CAMMUX_MEASURED));
	dev_dbg(seninf->dev, "mux top %08x, control %08x, source %08x, status %08x, cammux control %08x option %08x\n",
		readl(base + SENINF_TOP_MUX), readl(base + SENINF_MUX1_CTRL),
		readl(base + SENINF_MUX1_SOURCE), readl(base + SENINF_MUX1_IRQ_STATUS),
		readl(mux + CAMMUX_CTRL), readl(mux + CAMMUX_OPT));
	writel(0, mux + CAMMUX_CTRL);
	writel(0, base + SENINF_MUX1_CTRL);
	writel(0, base + SENINF_CTRL(port * 2));
	seninf_update(base + SENINF_CSI2_CTRL(port * 2), SENINF_CSI2_ENABLE, 0);
	writel(0, csi + CSI2_EN);
	writel(0, rx + 0x2000 + DPHY_LANE_ENABLE);
	seninf_rx_power(rx, false);
	seninf_rx_power(rx + 0x1000, false);
	clk_disable_unprepare(seninf->port_clks[port].clk);
	clk_disable_unprepare(seninf->timing);
	clk_disable_unprepare(seninf->core);
	pm_runtime_put(seninf->dev);
}

struct mtk_seninf *mtk_seninf_get(struct device *consumer)
{
	struct device_node *of_node;
	struct platform_device *pdev;
	struct mtk_seninf *seninf;

	of_node = of_graph_get_remote_node(consumer->of_node, 0, 0);
	if (!of_node)
		return ERR_PTR(-ENODEV);
	pdev = of_find_device_by_node(of_node);
	of_node_put(of_node);
	if (!pdev)
		return ERR_PTR(-EPROBE_DEFER);

	seninf = platform_get_drvdata(pdev);
	if (!seninf || !device_link_add(consumer, &pdev->dev, DL_FLAG_AUTOREMOVE_CONSUMER))
		seninf = ERR_PTR(-EPROBE_DEFER);
	put_device(&pdev->dev);
	return seninf;
}

struct device *mtk_seninf_dev(struct mtk_seninf *seninf)
{
	return seninf->dev;
}

static int mtk_seninf_probe(struct platform_device *pdev)
{
	static const char * const port_names[SENINF_NUM_PORTS] = {
		"csi0", "csi1", "csi2", "csi3", "csi4", "csi5",
	};
	struct device *dev = &pdev->dev;
	struct mtk_seninf *seninf;
	unsigned int i;
	int ret;

	seninf = devm_kzalloc(dev, sizeof(*seninf), GFP_KERNEL);
	if (!seninf)
		return -ENOMEM;
	seninf->dev = dev;
	seninf->base = devm_platform_ioremap_resource_byname(pdev, "seninf");
	if (IS_ERR(seninf->base))
		return PTR_ERR(seninf->base);
	seninf->rx = devm_platform_ioremap_resource_byname(pdev, "rx");
	if (IS_ERR(seninf->rx))
		return PTR_ERR(seninf->rx);
	seninf->core = devm_clk_get(dev, "seninf");
	if (IS_ERR(seninf->core))
		return dev_err_probe(dev, PTR_ERR(seninf->core), "failed to get core clock\n");
	seninf->timing = devm_clk_get(dev, "camtm");
	if (IS_ERR(seninf->timing))
		return dev_err_probe(dev, PTR_ERR(seninf->timing), "failed to get timing clock\n");
	for (i = 0; i < SENINF_NUM_PORTS; i++)
		seninf->port_clks[i].id = port_names[i];
	ret = devm_clk_bulk_get(dev, SENINF_NUM_PORTS, seninf->port_clks);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get CSI clocks\n");
	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;
	platform_set_drvdata(pdev, seninf);
	return 0;
}

static const struct of_device_id mtk_seninf_of_match[] = {
	{ .compatible = "mediatek,mt6983-seninf" },
	{ }
};
MODULE_DEVICE_TABLE(of, mtk_seninf_of_match);

struct platform_driver mtk_seninf_driver = {
	.probe = mtk_seninf_probe,
	.driver = {
		.name = "mtk-isp7-seninf",
		.of_match_table = mtk_seninf_of_match,
	},
};
