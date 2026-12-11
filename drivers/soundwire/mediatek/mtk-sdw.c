// SPDX-License-Identifier: GPL-2.0
/*
 * MediaTek SoundWire master driver
 *
 * Copyright (c) 2026 MediaTek Inc.
 * Author: Trevor Wu <trevor.wu@mediatek.com>
 */

#include <linux/bitops.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/soundwire/sdw.h>
#include <sound/soc.h>
#include <sound/soc-acpi.h>
#include "mtk-sdw.h"
#include "mtk-sdw-clk.h"
#include "mtk-sdw-mach.h"
#include "bus.h"

static int mtk_sdw_parse_dp_allocation(struct mtk_sdw *mst, int idx,
				       struct fwnode_handle *node)
{
	struct mtk_sdw_link *link = &mst->links[idx];
	u32 dp[4];
	int ret;

	ret = fwnode_property_read_u32_array(node, "acpi-scd-dp-allocation", dp,
					     ARRAY_SIZE(dp));
	if (ret)
		return dev_err_probe(mst->dev, ret,
				     "link %d: bad acpi-scd-dp-allocation\n",
				     idx);

	/* { source_base, source_num, sink_base, sink_num } */
	link->src_base = dp[0];
	link->src_num = dp[1];
	link->sink_base = dp[2];
	link->sink_num = dp[3];

	dev_dbg(mst->dev, "link %d DP alloc: src %u..%u, sink %u..%u\n", idx,
		link->src_base, link->src_base + link->src_num - 1,
		link->sink_base, link->sink_base + link->sink_num - 1);
	return 0;
}

static int mtk_sdw_parse_dev_list(struct mtk_sdw *mst, int idx,
				  struct fwnode_handle *node)
{
	struct mtk_sdw_link *link = &mst->links[idx];
	int count;

	count = fwnode_property_count_u32(node, "acpi-scd-dev-list");
	if (count <= 0) {
		link->dev_count = 0;
		return 0;
	}

	if (count % 2)
		return dev_err_probe(mst->dev, -EINVAL,
				     "link %d: acpi-scd-dev-list has odd u32 count %d\n",
				     idx, count);

	link->dev_count = count / 2;

	return 0;
}

static int mtk_sdw_parse_link_subprops(struct mtk_sdw *mst, int idx)
{
	struct fwnode_handle *node;
	char key[48];
	int ret;

	snprintf(key, sizeof(key), "acpi-scd-%d-subproperties", idx);
	node = device_get_named_child_node(mst->dev, key);
	if (!node)
		return dev_err_probe(mst->dev, -ENODEV,
				     "link %d: missing %s node\n", idx, key);

	ret = mtk_sdw_parse_dp_allocation(mst, idx, node);
	if (ret)
		goto out;

	ret = mtk_sdw_parse_dev_list(mst, idx, node);
out:
	fwnode_handle_put(node);
	return ret;
}

/* =======================================================================
 * Per-IP bring-up
 * =======================================================================
 */

static int mtk_sdw_link_init(struct mtk_sdw *mst, int idx)
{
	struct mtk_sdw_link *link = &mst->links[idx];
	struct mtk_sdw_core *core = &link->core;
	int ret;

	link->ip_idx = idx;

	core->dev = mst->dev;

	core->bus.link_id  = idx;
	core->bus.clk_stop_timeout = 20;
	core->bus.prop.mclk_freq = SDW_DEFAULT_MCLK_CLK_FREQ;

	ret = mtk_sdw_core_init(core);
	if (ret)
		return ret;

	ret = mtk_sdw_enable_top_clock(mst, idx);
	if (ret)
		return ret;

	ret = sdw_bus_master_add(&core->bus, mst->dev, mst->dev->fwnode);
	if (ret) {
		dev_err(mst->dev, "IP%d: bus_master_add failed: %d\n",
			idx, ret);
		goto err_bus;
	}

	mtk_sdw_enable_irq(core, true);

	ret = mtk_sdw_core_hw_init(core);
	if (ret) {
		mtk_sdw_enable_irq(core, false);
		sdw_bus_master_delete(&core->bus);
		goto err_bus;
	}

	dev_info(mst->dev, "IP%d: SoundWire bus ready\n", idx);
	return 0;

err_bus:
	mtk_sdw_disable_top_clock(mst, idx);

	return ret;
}

static void mtk_sdw_link_deinit(struct mtk_sdw *mst, int idx)
{
	struct mtk_sdw_core *core = &mst->links[idx].core;

	mtk_sdw_enable_irq(core, false);
	sdw_bus_master_delete(&core->bus);
	mtk_sdw_disable_top_clock(mst, idx);
}

static void mtk_init_sdw_master(struct mtk_sdw *mst)
{
	int i;

	mst->top.tzd_delay = 3;
	mst->top.tzd_inverse = 0;
	mst->top.phy_delay = 2;
	mst->top.phy_double_delay = 0;
	mst->num_links = MTK_SDW_CONTROLLER_NUM;

	for (i = 0; i < MTK_SDW_CONTROLLER_NUM; i++)
		mst->controller_en_list |= (1UL << i);
}

static int mtk_sdw_register_machine(struct mtk_sdw *mst)
{
	struct snd_soc_acpi_mach *mach;
	int ret;

	mach = mtk_sdw_machine_select(mst);
	if (!mach) {
		dev_info(mst->dev, "no card from this controller\n");
		return 0;   /* no card from this controller; not an error */
	}

	mst->mach_dev = platform_device_register_data(mst->dev, mach->drv_name,
						      PLATFORM_DEVID_NONE,
						      mach, sizeof(*mach));
	if (IS_ERR(mst->mach_dev)) {
		dev_err(mst->dev, "failed to register machine %s\n",
			mach->drv_name);
		ret = PTR_ERR(mst->mach_dev);
		mst->mach_dev = NULL;
		return ret;
	}

	dev_info(mst->dev, "registered SoundWire machine %s\n", mach->drv_name);
	return 0;
}

static int mtk_sdw_parse_acpi_scd_props(struct mtk_sdw *mst)
{
	struct device *dev = mst->dev;
	u32 hw_ver = MTK_SDW_HW_VER_MT8901;
	u32 controller_list;
	u32 controller_en_list;

	device_property_read_u32(dev, "acpi-scd-hw-ver", &hw_ver);
	if (hw_ver >= MTK_SDW_HW_VER_MAX)
		return dev_err_probe(dev, -EINVAL,
				     "unknown acpi-scd-hw-ver %u\n", hw_ver);

	mst->hw_ver = hw_ver;

	/* Timing delays from ACPI _DSD. */
	device_property_read_u32(dev, "acpi-scd-tzd-delay",
				 &mst->top.tzd_delay);
	device_property_read_u32(dev, "acpi-scd-phy-delay",
				 &mst->top.phy_delay);
	device_property_read_u32(dev, "acpi-scd-phy-double-delay",
				 &mst->top.phy_double_delay);

	if (mst->top.tzd_delay <= mst->top.phy_delay) {
		dev_err(dev, "invalid delay, tzd %u - phy %u",
			mst->top.tzd_delay, mst->top.phy_delay);
		return -EINVAL;
	}

	/*
	 * "acpi-scd-controller-list" is a bitmask of
	 * which ones (bit N = controller N) actually have an
	 * "acpi-scd-%d-subproperties" node to parse.
	 */
	mst->controller_list = GENMASK(MTK_SDW_CONTROLLER_NUM - 1, 0);
	if (!device_property_read_u32(dev, "acpi-scd-controller-list",
				      &controller_list)) {
		if (!controller_list ||
		    (controller_list & ~GENMASK(MTK_SDW_CONTROLLER_NUM - 1, 0)))
			return dev_err_probe(dev, -EINVAL,
					     "invalid acpi-scd-controller-list 0x%x\n",
					     controller_list);

		mst->controller_list = controller_list;
	}

	/*
	 * "acpi-scd-controller-enable-list" is a separate bitmask (bit N =
	 * controller N) of which of the described controllers above are
	 * actually enabled for use.
	 */
	if (!device_property_read_u32(dev, "acpi-scd-controller-enable-list",
				      &controller_en_list)) {
		if (controller_en_list & ~GENMASK(MTK_SDW_CONTROLLER_NUM - 1, 0))
			return dev_err_probe(dev, -EINVAL,
					     "invalid acpi-scd-controller-enable-list 0x%x\n",
					     controller_en_list);

		mst->controller_en_list = controller_en_list;
	}

	return 0;
}
