// SPDX-License-Identifier: GPL-2.0
/*
 * MediaTek SoundWire master - top control
 *
 * Copyright (c) 2026 MediaTek Inc.
 * Author: Trevor Wu <trevor.wu@mediatek.com>
 */

#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/mutex.h>
#include <linux/regmap.h>
#include "mtk-sdw-common.h"
#include "mtk-sdw-top.h"

static const struct mtk_sdw_top_cfg mtk_sdw_top_cfgs[MTK_SDW_TOP_VER_MAX] = {
	[MTK_SDW_TOP_VER_0] = {
		.name     = "hw_8901",
		.reg = {
			.tzd_delay_reg = SDW_TOP_CON0,
			.tzd_delay_sel = GENMASK(5, 3),
			.tzd_inverse = BIT(2),
			.tzd_delay_en = BIT(1),
			.phy_delay_reg = SDW_TOP_CON1,
			.phy_delay_sel = GENMASK(3, 1),
			.phy_double_delay_sel = GENMASK(6, 4),
		},
	},
};

static void topcon_updatel(struct mtk_sdw_top *top, u32 off, u32 mask, u32 val)
{
	int ret;

	ret = regmap_write_bits(top->regmap, AFE_SDW_TOP_CON_REG_BASE + off,
				mask, val);
	if (ret)
		dev_err(top->dev, "failed to update top con reg 0x%x: %d\n",
			off, ret);
}

static void toppdi_updatel(struct mtk_sdw_top *top, u32 off, u32 mask, u32 val)
{
	int ret;

	ret = regmap_write_bits(top->regmap, AFE_SDW_TOP_PDI_REG_BASE + off,
				mask, val);
	if (ret)
		dev_err(top->dev, "failed to update top pdi reg 0x%x: %d\n",
			off, ret);
}

static inline u32 mtk_field_prep(u32 mask, u32 val)
{
	if (!mask)
		return 0;
	return (val << __bf_shf(mask)) & mask;
}

static int mtk_sdw_top_config_select(struct mtk_sdw_top *top, int hw_ver)
{
	int ver_id;

	switch (hw_ver) {
	case MTK_SDW_HW_VER_MT8901:
	case MTK_SDW_HW_VER_MT8971:
		ver_id = MTK_SDW_TOP_VER_0;
		break;
	default:
		dev_err(top->dev, "unsupported  hw-ver %d\n", hw_ver);
		return -EINVAL;
	}

	top->cfg = &mtk_sdw_top_cfgs[ver_id];
	dev_info(top->dev, "SoundWire top variant: %s (hw-ver %u)\n",
		 top->cfg->name, hw_ver);
	return 0;
}

static void mtk_sdw_top_init_settings(struct mtk_sdw_top *top)
{
	topcon_updatel(top, SDW_TOP_CON0, SDW_TOP_CON0_GSYNC_DIR_CTRL,
		       SDW_TOP_CON0_GSYNC_DIR_CTRL);
}

static void mtk_sdw_top_configure_delays(struct mtk_sdw_top *top)
{
	u32 val = 0;
	u32 mask;
	const struct mtk_sdw_top_reg *top_reg = &top->cfg->reg;

	mask = top_reg->tzd_delay_sel | top_reg->tzd_inverse |
		top_reg->tzd_delay_en;
	if (top->tzd_inverse)
		val |= top_reg->tzd_inverse;
	if (top->tzd_delay) {
		val |= mtk_field_prep(top_reg->tzd_delay_sel,
				      top->tzd_delay - 1);
		val |= top_reg->tzd_delay_en;
	}
	topcon_updatel(top, top_reg->tzd_delay_reg, mask, val);

	val = 0;
	mask = top_reg->phy_delay_sel | top_reg->phy_double_delay_sel;
	val |= mtk_field_prep(top_reg->phy_delay_sel, top->phy_delay);
	val |= mtk_field_prep(top_reg->phy_double_delay_sel,
			   top->phy_double_delay);

	topcon_updatel(top, top_reg->phy_delay_reg, mask, val);
}

int mtk_sdw_top_init(struct mtk_sdw_top *top, struct device *dev,
		     struct regmap *regmap, int hw_ver)
{
	int ret;

	top->dev = dev;
	top->regmap = regmap;
	mutex_init(&top->group_lock);

	ret = mtk_sdw_top_config_select(top, hw_ver);
	if (ret)
		return ret;

	mtk_sdw_top_init_settings(top);
	mtk_sdw_top_configure_delays(top);

	return 0;
}

void mtk_sdw_top_configure_pdi(struct mtk_sdw_top *top, u32 pdi,
			       struct mtk_sdw_top_pdi_params *param)
{
	u32 val = 0;
	u32 mask = 0;

	mask |= SDW_TOP_PDI_GROUP_SYNC;

	val |= FIELD_PREP(SDW_TOP_PDI_SLAVE_MODE, param->slave_mode);
	mask |= SDW_TOP_PDI_SLAVE_MODE;

	val |= FIELD_PREP(SDW_TOP_PDI_BRA_SLAVE, param->bra_slave);
	mask |= SDW_TOP_PDI_BRA_SLAVE;

	val |= FIELD_PREP(SDW_TOP_PDI_BRA_EOP, param->bra_eop);
	mask |= SDW_TOP_PDI_BRA_EOP;

	val |= FIELD_PREP(SDW_TOP_PDI_BRA_MODE, param->bra_mode);
	mask |= SDW_TOP_PDI_BRA_MODE;

	val |= FIELD_PREP(SDW_TOP_PDI_DMIC_1XEN, param->dmic_1xen);
	mask |= SDW_TOP_PDI_DMIC_1XEN;

	val |= FIELD_PREP(SDW_TOP_PDI_PDM_ONE_WIRE, param->pdm_one_wire);
	mask |= SDW_TOP_PDI_PDM_ONE_WIRE;

	val |= FIELD_PREP(SDW_TOP_PDI_PDM_MODE, param->pdm_mode);
	mask |= SDW_TOP_PDI_PDM_MODE;

	val |= FIELD_PREP(SDW_TOP_PDI_HD_SEL, param->hd_sel);
	mask |= SDW_TOP_PDI_HD_SEL;

	val |= FIELD_PREP(SDW_TOP_PDI_CLOCK, param->clock);
	mask |= SDW_TOP_PDI_CLOCK;

	val |= FIELD_PREP(SDW_TOP_PDI_PDM2PCM, param->pdm2pcm);
	mask |= SDW_TOP_PDI_PDM2PCM;

	val |= FIELD_PREP(SDW_TOP_PDI_IP_SEL, param->sdw_ip_sel);
	mask |= SDW_TOP_PDI_IP_SEL;

	val |= FIELD_PREP(SDW_TOP_PDI_DOMAIN, param->domain);
	mask |= SDW_TOP_PDI_DOMAIN;

	val |= FIELD_PREP(SDW_TOP_PDI_FS, param->fs);
	mask |= SDW_TOP_PDI_FS;

	toppdi_updatel(top, SDW_TOP_PDIN_CON0(pdi), mask, val);
}

static void mtk_sdw_top_enable_pdi_engen(struct mtk_sdw_top *top, u32 pdi,
					 bool enable)
{
	toppdi_updatel(top, SDW_TOP_PDIN_CON0(pdi), SDW_TOP_PDI_EN,
		       enable ? SDW_TOP_PDI_EN : 0);
}

static void mtk_sdw_top_enable_group_sync(struct mtk_sdw_top *top, u32 pdi,
					  bool enable)
{
	toppdi_updatel(top, SDW_TOP_PDIN_CON0(pdi), SDW_TOP_PDI_GROUP_SYNC_ON,
		       enable ? SDW_TOP_PDI_GROUP_SYNC_ON : 0);
}

static void mtk_sdw_top_config_group_sync(struct mtk_sdw_top *top, u32 pdi,
					  u32 group)
{
	toppdi_updatel(top, SDW_TOP_PDIN_CON0(pdi), SDW_TOP_PDI_GROUP_SYNC,
		       FIELD_PREP(SDW_TOP_PDI_GROUP_SYNC, group));
}

int mtk_sdw_top_group_sync_config_get(struct mtk_sdw_top *top, u8 id, u32 *cfg)
{
	if (id > MTK_SDW_MAX_GROUP_SYNC)
		return -EINVAL;
	else if (id == GROUP_SYNC_NONE)
		*cfg = 0;
	else
		*cfg = BIT(id - 1);

	return 0;
}

int mtk_sdw_top_group_sync_acquire(struct mtk_sdw_top *top, bool is_tx)
{
	u8 min_id = is_tx ? TOP_GROUP_SYNC_TX_MIN_ID : TOP_GROUP_SYNC_RX_MIN_ID;
	u8 max_id = is_tx ? TOP_GROUP_SYNC_TX_MAX_ID : TOP_GROUP_SYNC_RX_MAX_ID;
	int best = -1;
	int best_refcnt = INT_MAX;
	int i, idx;

	guard(mutex)(&top->group_lock);

	for (i = 0; i < MTK_SDW_MAX_GROUP_SYNC; i++) {
		idx = is_tx ? i : (MTK_SDW_MAX_GROUP_SYNC - 1 - i);

		if (idx < min_id - 1 || idx > max_id - 1)
			continue;
		if (top->group_refcnt[idx] < best_refcnt) {
			best = idx;
			best_refcnt = top->group_refcnt[idx];
		}
	}
	if (best < 0)
		return -EINVAL;

	top->group_refcnt[best]++;
	return best + 1;        /* 1-based id */
}

void mtk_sdw_top_group_sync_release(struct mtk_sdw_top *top, u8 id)
{
	if (id == 0 || id > MTK_SDW_MAX_GROUP_SYNC)
		return;

	guard(mutex)(&top->group_lock);

	if (top->group_refcnt[id - 1] <= 0) {
		dev_err(top->dev, "unexpected refcnt %d\n",
			top->group_refcnt[id - 1]);
		return;
	}
	top->group_refcnt[id - 1]--;
}

int mtk_sdw_top_enable_stream(struct mtk_sdw_top *top,
			      const struct mtk_sdw_top_stream *stream,
			      const struct mtk_sdw_top_pdi_params *params,
			      const struct mtk_sdw_pdi_params *pdi,
			      unsigned int pdi_count)
{
	unsigned int i;

	for (i = 0; i < pdi_count; i++)
		mtk_sdw_top_enable_pdi_engen(top, pdi[i].pdi_num, true);

	if (stream->need_enable_delay)
		usleep_range(1000, 1100);

	if (stream->use_group_sync) {
		for (i = 0; i < pdi_count; i++)
			mtk_sdw_top_config_group_sync(top, pdi[i].pdi_num,
						      params[i].group_sync);
		for (i = 0; i < pdi_count; i++)
			mtk_sdw_top_enable_group_sync(top, pdi[i].pdi_num,
						      true);
	}

	return 0;
}

int mtk_sdw_top_disable_stream(struct mtk_sdw_top *top,
			       const struct mtk_sdw_top_stream *stream,
			       const struct mtk_sdw_pdi_params *pdi,
			       unsigned int pdi_count)
{
	unsigned int i;

	for (i = 0; i < pdi_count; i++)
		mtk_sdw_top_enable_pdi_engen(top, pdi[i].pdi_num, false);

	if (stream->use_group_sync) {
		for (i = 0; i < pdi_count; i++)
			mtk_sdw_top_enable_group_sync(top, pdi[i].pdi_num,
						      false);

		for (i = 0; i < pdi_count; i++)
			mtk_sdw_top_config_group_sync(top, pdi[i].pdi_num, 0);
	}

	return 0;
}
