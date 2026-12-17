// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

/* AV1E wrapper and Wave6 VPU register programming */

#include <linux/bitfield.h>
#include <linux/io.h>

#include "av1e_core.h"
#include "av1e_resources.h"
#include "av1e_vpu_common.h"
#include "av1e_vpu_register_defines.h"

static void __iomem *av1e_reg(struct av1e_core *core, u32 offset)
{
	if (offset >= AV1E_WRAPPER_TOP_PS_AV1E_BASE)
		return core->ps_base + offset - AV1E_WRAPPER_TOP_PS_AV1E_BASE;
	if (offset >= AV1E_WRAPPER_TOP_AV1E_UBWC_RD_BASE)
		return core->ubwc_base + offset - AV1E_WRAPPER_TOP_AV1E_UBWC_RD_BASE;

	return core->reg_base + offset;
}

void av1e_vpu_init_top_regs(struct av1e_core *core)
{
	struct av1e_vpu_info *info = &core->vpu_info;
	u32 val;

	val = readl(av1e_reg(core, AV1E_TOP_AV1E_HW_VERSION));
	info->hw_version = val;
	dev_dbg(core->dev, "HW version %u.%u step %u\n",
		(u32)FIELD_GET(AV1E_TOP_AV1E_HW_VERSION_MAJOR_BMSK, val),
		(u32)FIELD_GET(AV1E_TOP_AV1E_HW_VERSION_MINOR_BMSK, val),
		(u32)FIELD_GET(AV1E_TOP_AV1E_HW_VERSION_STEP_BMSK, val));

	val = readl(av1e_reg(core, AV1E_TOP_WAVE6_VPU_STATUS));
	dev_dbg(core->dev, "WAVE6_VPU_STATUS 0x%x\n", val);

	val = readl(av1e_reg(core, AV1E_TOP_AV1E_ERR_INFO));
	dev_dbg(core->dev, "AV1E_ERR_INFO 0x%x\n", val);

	val = readl(av1e_reg(core, AV1E_TOP_AV1E_DEBUG_CTRL));
	val |= AV1E_TOP_AV1E_DEBUG_CTRL_DEBUG_EN_BMSK;
	writel(val, av1e_reg(core, AV1E_TOP_AV1E_DEBUG_CTRL));

	/* Only WAVE6VPU is serviced, av1e_vpu_int_unmask() turns it on */
	writel(0x3ff, av1e_reg(core, AV1E_TOP_AV1E_IRQ_CLR));
	writel(0, av1e_reg(core, AV1E_TOP_AV1E_IRQ_MASK));

	dev_dbg(core->dev, "IRQ_STATUS 0x%x BURST_BREAKUP 0x%x NOC_CFG 0x%x\n",
		readl(av1e_reg(core, AV1E_TOP_AV1E_IRQ_STATUS)),
		readl(av1e_reg(core, AV1E_TOP_AV1E_AXI_BURST_BREAKUP)),
		readl(av1e_reg(core, AV1E_TOP_AV1E_NOC_CFG)));
}

/*
 * Bus vote, MMCX/MXC rails, OPP, AV1ECC core GDSC, then clocks. The block
 * registers are only accessible once all of these are on.
 */
int av1e_vpu_power_on(struct av1e_core *core)
{
	int ret;

	/* icc_bulk_set_bw() does not undo the paths it already set */
	ret = av1e_set_icc_bw(core);
	if (ret)
		goto err_unvote_icc;

	ret = av1e_enable_power_domains(core);
	if (ret)
		goto err_unvote_icc;

	ret = av1e_prepare_enable_clocks(core);
	if (ret)
		goto err_disable_power_domains;

	return 0;

err_disable_power_domains:
	av1e_disable_power_domains(core);
err_unvote_icc:
	av1e_unset_icc_bw(core);

	return ret;
}

/*
 * The ARES resets are pulsed with the clocks off so the next cold boot starts
 * clean.
 */
void av1e_vpu_power_off(struct av1e_core *core)
{
	int ret;

	av1e_disable_unprepare_clocks(core);

	av1e_disable_power_domains(core);

	ret = av1e_reset_controller(core);
	if (ret)
		dev_err(core->dev, "reset on power off failed %d\n", ret);

	av1e_unset_icc_bw(core);
}
