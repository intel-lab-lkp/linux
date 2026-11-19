// SPDX-License-Identifier: (GPL-2.0 OR BSD-3-Clause)
/*
 * Wave6 series multi-standard codec IP - wave6 backend interface
 *
 * Copyright (C) 2026 CHIPS&MEDIA INC
 */

#include <linux/iopoll.h>

#include "wave6-vpu-core.h"
#include "wave6-hw.h"
#include "wave6-regdefine.h"

#define wave6_print_reg_err(core, reason) \
	_wave6_print_reg_err((core), (reason), __func__)

void wave6_vpu_writel(struct vpu_core_device *core, u32 addr, u32 data)
{
	wave6_vdi_writel(core->reg_base, addr, data);
}

u32 wave6_vpu_readl(struct vpu_core_device *core, u32 addr)
{
	u32 data;

	data = wave6_vdi_readl(core->reg_base, addr);

	return data;
}

void wave6_vpu_writel_relaxed(struct vpu_core_device *core, u32 addr, u32 data)
{
	wave6_vdi_writel_relaxed(core->reg_base, addr, data);
}

u32 wave6_vpu_readl_relaxed(struct vpu_core_device *core, u32 addr)
{
	u32 data;

	data = wave6_vdi_readl_relaxed(core->reg_base, addr);

	return data;
}

static void _wave6_print_reg_err(struct vpu_core_device *core, u32 fail_reason,
				 const char *func)
{
	dev_err(core->dev, "%s: failure: 0x%x\n", func, fail_reason);
}

static int wave6_wait_vpu_busy(struct vpu_core_device *core, unsigned int addr)
{
	u32 data;

	lockdep_assert_held(&core->hw_lock);

	return read_poll_timeout(vpu_read_reg, data, !data,
				 W6_VPU_POLL_DELAY_US, W6_VPU_POLL_TIMEOUT,
				 false, core, addr);
}

void wave6_vpu_enable_interrupt(struct vpu_core_device *core)
{
	u32 data;

	lockdep_assert_held(&core->hw_lock);

	data = BIT(W6_INT_BIT_INIT_SEQ);
	data |= BIT(W6_INT_BIT_DEC_PIC);
	data |= BIT(W6_INT_BIT_BSBUF_ERROR);
	data |= BIT(W6_INT_BIT_REQ_WORK_BUF);
	vpu_write_reg(core, W6_VPU_VINT_ENABLE, data);
}

bool wave6_vpu_is_init(struct vpu_core_device *core)
{
	lockdep_assert_held(&core->hw_lock);

	return vpu_read_reg(core, W6_VPU_VCPU_CUR_PC) != 0;
}

static u32 wave6_vpu_get_product_id(struct vpu_core_device *core)
{
	u32 val;

	lockdep_assert_held(&core->hw_lock);

	val = vpu_read_reg_relaxed(core, W6_VPU_RET_PRODUCT_CODE);

	switch (val) {
	case WAVE617_CODE:
		return PRODUCT_ID_617;
	case WAVE627_CODE:
		return PRODUCT_ID_627;
	case WAVE633_CODE:
	case WAVE637_CODE:
	case WAVE663_CODE:
	case WAVE677_CODE:
		return PRODUCT_ID_637;
	default:
		dev_err(core->dev, "Invalid product (%x)\n", val);
		break;
	}

	return PRODUCT_ID_NONE;
}

static void wave6_send_command(struct vpu_core_device *core, u32 id, u32 std, u32 cmd)
{
	u32 reg_val;

	lockdep_assert_held(&core->hw_lock);

	reg_val = INSTANCE_INFO_CODEC_STD(std);
	if (cmd != W6_CMD_CREATE_INSTANCE)
		reg_val |= INSTANCE_INFO_ID(id);
	vpu_write_reg_relaxed(core, W6_CMD_INSTANCE_INFO, reg_val);

	vpu_write_reg_relaxed(core, W6_VPU_BUSY_STATUS, BUSY_STATUS_SET);
	vpu_write_reg_relaxed(core, W6_COMMAND, cmd);
	vpu_write_reg(core, W6_VPU_HOST_INT_REQ, HOST_INT_REQ_ON);
}

static int wave6_send_query(struct vpu_core_device *core, u32 id, u32 std,
			    enum wave6_query_option query_opt)
{
	u32 reg_val;
	int ret;

	lockdep_assert_held(&core->hw_lock);

	vpu_write_reg_relaxed(core, W6_QUERY_OPTION, query_opt);
	wave6_send_command(core, id, std, W6_CMD_QUERY);

	ret = wave6_wait_vpu_busy(core, W6_VPU_BUSY_STATUS);
	if (ret) {
		dev_err(core->dev, "query timed out opt=0x%x\n", query_opt);
		return ret;
	}

	if (!vpu_read_reg_relaxed(core, W6_RET_SUCCESS)) {
		reg_val = vpu_read_reg_relaxed(core, W6_RET_FAIL_REASON);
		wave6_print_reg_err(core, reg_val);
		return -EIO;
	}

	return 0;
}

int wave6_vpu_get_version(struct vpu_core_device *core)
{
	struct vpu_attr *attr = &core->attr;
	u32 std_def1, conf_feature;
	int ret;

	lockdep_assert_held(&core->hw_lock);

	ret = wave6_send_query(core, 0, 0, W6_QUERY_OPT_GET_VPU_INFO);
	if (ret)
		return ret;

	attr->product_id = wave6_vpu_get_product_id(core);
	attr->product_code = vpu_read_reg_relaxed(core, W6_VPU_RET_PRODUCT_CODE);
	attr->product_version = vpu_read_reg_relaxed(core, W6_RET_PRODUCT_VERSION);
	attr->fw_version = vpu_read_reg_relaxed(core, W6_RET_FW_API_VERSION);
	attr->fw_revision = vpu_read_reg_relaxed(core, W6_RET_FW_VERSION);
	attr->hw_version = vpu_read_reg_relaxed(core, W6_RET_CONF_HW_VERSION);
	std_def1 = vpu_read_reg_relaxed(core, W6_RET_STD_DEF1);
	conf_feature = vpu_read_reg_relaxed(core, W6_RET_CONF_FEATURE);

	attr->support_decoders = STD_DEF1_HEVC_DEC(std_def1) ? BIT(W_HEVC_DEC) : 0;
	attr->support_decoders |= STD_DEF1_AVC_DEC(std_def1) ? BIT(W_AVC_DEC) : 0;
	attr->support_encoders = STD_DEF1_HEVC_ENC(std_def1) ? BIT(W_HEVC_ENC) : 0;
	attr->support_encoders |= STD_DEF1_AVC_ENC(std_def1) ? BIT(W_AVC_ENC) : 0;
	attr->support_hevc10bit_dec = CONF_FEATURE_HEVC10BIT_DEC(conf_feature);
	attr->support_avc10bit_dec = CONF_FEATURE_AVC10BIT_DEC(conf_feature);
	attr->support_hevc10bit_enc = CONF_FEATURE_HEVC10BIT_ENC(conf_feature);
	attr->support_avc10bit_enc = CONF_FEATURE_AVC10BIT_ENC(conf_feature);

	return 0;
}
