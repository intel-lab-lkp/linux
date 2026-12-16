// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020 MediaTek Inc.
 * Copyright (c) 2026 Venkat Yadlapati <venkat.yadlapati@yahoo.com>
 */

#include <dt-bindings/clock/mediatek,mt6983-vdecsys.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/regmap.h>

#include "clk-gate.h"
#include "clk-mtk.h"

#define VDEC_LARB_CLK	BIT(0)

struct mt6983_vdec_clk {
	struct notifier_block notifier;
	struct regmap *regmap;
	bool larb_forced;
};

static const struct mtk_gate_regs vdec_main_regs = {
	.set_ofs = 0x0,
	.clr_ofs = 0x4,
	.sta_ofs = 0x0,
};

static const struct mtk_gate_regs vdec_larb_regs = {
	.set_ofs = 0x8,
	.clr_ofs = 0xc,
	.sta_ofs = 0x8,
};

static const struct mtk_gate_regs vdec_lat_regs = {
	.set_ofs = 0x200,
	.clr_ofs = 0x204,
	.sta_ofs = 0x200,
};

#define GATE_VDEC(_id, _name, _regs, _shift)				\
	GATE_MTK(_id, _name, "vdec_sel", _regs, _shift, &mtk_clk_gate_ops_setclr_inv)

static const struct mtk_gate vdec_soc_clks[] = {
	GATE_VDEC(CLK_VDEC_MAIN, "vdec_soc_main", &vdec_main_regs, 0),
	GATE_VDEC(CLK_VDEC_ACTIVE, "vdec_soc_active", &vdec_main_regs, 4),
	GATE_VDEC(CLK_VDEC_ENGINE, "vdec_soc_engine", &vdec_main_regs, 8),
	GATE_VDEC(CLK_VDEC_LAT, "vdec_soc_lat", &vdec_lat_regs, 0),
	GATE_VDEC(CLK_VDEC_LAT_ACTIVE, "vdec_soc_lat_active", &vdec_lat_regs, 4),
	GATE_VDEC(CLK_VDEC_LAT_ENGINE, "vdec_soc_lat_engine", &vdec_lat_regs, 8),
	GATE_VDEC(CLK_VDEC_LARB, "vdec_soc_larb", &vdec_larb_regs, 0),
};

static const struct mtk_gate vdec_core_clks[] = {
	GATE_VDEC(CLK_VDEC_MAIN, "vdec_core_main", &vdec_main_regs, 0),
	GATE_VDEC(CLK_VDEC_ACTIVE, "vdec_core_active", &vdec_main_regs, 4),
	GATE_VDEC(CLK_VDEC_ENGINE, "vdec_core_engine", &vdec_main_regs, 8),
	GATE_VDEC(CLK_VDEC_LAT, "vdec_core_lat", &vdec_lat_regs, 0),
	GATE_VDEC(CLK_VDEC_LAT_ACTIVE, "vdec_core_lat_active", &vdec_lat_regs, 4),
	GATE_VDEC(CLK_VDEC_LAT_ENGINE, "vdec_core_lat_engine", &vdec_lat_regs, 8),
	GATE_VDEC(CLK_VDEC_LARB, "vdec_core_larb", &vdec_larb_regs, 0),
};

static const struct mtk_clk_desc vdec_soc_desc = {
	.clks = vdec_soc_clks,
	.num_clks = ARRAY_SIZE(vdec_soc_clks),
	.need_runtime_pm = true,
};

static const struct mtk_clk_desc vdec_core_desc = {
	.clks = vdec_core_clks,
	.num_clks = ARRAY_SIZE(vdec_core_clks),
	.need_runtime_pm = true,
};

static const struct of_device_id of_match_clk_mt6983_vdec[] = {
	{ .compatible = "mediatek,mt6983-vdecsys", .data = &vdec_core_desc },
	{ .compatible = "mediatek,mt6983-vdecsys-soc", .data = &vdec_soc_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6983_vdec);

static int mt6983_vdec_clk_power(struct notifier_block *notifier, unsigned long event,
				 void *data)
{
	struct mt6983_vdec_clk *vdec = container_of(notifier, struct mt6983_vdec_clk, notifier);
	u32 status;
	int ret = 0;

	/*
	 * Bus isolation needs the LARB clock after the last consumer has
	 * suspended. A clock framework request here would resume this domain.
	 */
	if (event == GENPD_NOTIFY_PRE_OFF) {
		ret = regmap_read(vdec->regmap, vdec_larb_regs.sta_ofs, &status);
		if (ret || (status & VDEC_LARB_CLK))
			return notifier_from_errno(ret);

		ret = regmap_write(vdec->regmap, vdec_larb_regs.set_ofs, VDEC_LARB_CLK);
		if (!ret)
			vdec->larb_forced = true;
	} else if (event == GENPD_NOTIFY_ON && vdec->larb_forced) {
		ret = regmap_write(vdec->regmap, vdec_larb_regs.clr_ofs, VDEC_LARB_CLK);
		if (!ret)
			vdec->larb_forced = false;
	}

	return notifier_from_errno(ret);
}

static void mt6983_vdec_clk_remove_notifier(void *data)
{
	dev_pm_genpd_remove_notifier(data);
}

static int mt6983_vdec_clk_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6983_vdec_clk *vdec;
	int ret;

	vdec = devm_kzalloc_obj(dev, *vdec);
	if (!vdec)
		return -ENOMEM;
	vdec->regmap = device_node_to_regmap(dev->of_node);
	if (IS_ERR(vdec->regmap))
		return PTR_ERR(vdec->regmap);

	/*
	 * Before the clocks: the domain may be turned off as soon as
	 * mtk_clk_simple_probe() drops its runtime PM reference.
	 */
	vdec->notifier.notifier_call = mt6983_vdec_clk_power;
	ret = dev_pm_genpd_add_notifier(dev, &vdec->notifier);
	if (ret)
		return dev_err_probe(dev, ret, "registering power-domain notifier\n");
	ret = devm_add_action_or_reset(dev, mt6983_vdec_clk_remove_notifier, dev);
	if (ret)
		return ret;

	return mtk_clk_simple_probe(pdev);
}

static struct platform_driver clk_mt6983_vdec_driver = {
	.probe = mt6983_vdec_clk_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6983-vdec",
		.of_match_table = of_match_clk_mt6983_vdec,
	},
};
module_platform_driver(clk_mt6983_vdec_driver);

MODULE_DESCRIPTION("MediaTek MT6983 video decoder clocks");
MODULE_LICENSE("GPL");
