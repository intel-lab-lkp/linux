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

static void wave6_dec_set_display_buffer(struct vpu_instance *inst, struct frame_buffer fb)
{
	struct dec_info *p_dec_info = &inst->codec_info->dec_info;

	for (int i = 0; i < WAVE6_MAX_FBS; i++) {
		if (!p_dec_info->disp_buf[i].buf_y) {
			p_dec_info->disp_buf[i] = fb;
			break;
		}
	}
}

static int wave6_dec_get_display_buffer(struct vpu_instance *inst, dma_addr_t addr)
{
	struct dec_info *p_dec_info = &inst->codec_info->dec_info;

	for (int i = 0; i < WAVE6_MAX_FBS; i++) {
		if (p_dec_info->disp_buf[i].buf_y == addr)
			return i;
	}

	return -1;
}

static void wave6_dec_remove_display_buffer(struct vpu_instance *inst,
					    dma_addr_t addr)
{
	struct dec_info *p_dec_info = &inst->codec_info->dec_info;

	for (int i = 0; i < WAVE6_MAX_FBS; i++) {
		if (p_dec_info->disp_buf[i].buf_y == addr) {
			p_dec_info->disp_buf[i].buf_y = 0;
			break;
		}
	}
}

static enum chroma_format_idc get_chroma_format_idc(enum frame_buffer_format fmt)
{
	switch (fmt) {
	case FORMAT_420:
	case FORMAT_420_P10_16BIT_MSB:
	case FORMAT_420_P10_16BIT_LSB:
	case FORMAT_420_P10_32BIT_MSB:
	case FORMAT_420_P10_32BIT_LSB:
		return C_FMT_IDC_YUV420;
	case FORMAT_422:
	case FORMAT_422_P10_16BIT_MSB:
	case FORMAT_422_P10_16BIT_LSB:
	case FORMAT_422_P10_32BIT_MSB:
	case FORMAT_422_P10_32BIT_LSB:
	case FORMAT_YUYV:
	case FORMAT_YVYU:
	case FORMAT_UYVY:
	case FORMAT_VYUY:
	case FORMAT_YUYV_P10_16BIT_MSB:
	case FORMAT_YVYU_P10_16BIT_MSB:
	case FORMAT_UYVY_P10_16BIT_MSB:
	case FORMAT_VYUY_P10_16BIT_MSB:
	case FORMAT_YUYV_P10_16BIT_LSB:
	case FORMAT_YVYU_P10_16BIT_LSB:
	case FORMAT_UYVY_P10_16BIT_LSB:
	case FORMAT_VYUY_P10_16BIT_LSB:
	case FORMAT_YUYV_P10_32BIT_MSB:
	case FORMAT_YVYU_P10_32BIT_MSB:
	case FORMAT_UYVY_P10_32BIT_MSB:
	case FORMAT_VYUY_P10_32BIT_MSB:
	case FORMAT_YUYV_P10_32BIT_LSB:
	case FORMAT_YVYU_P10_32BIT_LSB:
	case FORMAT_UYVY_P10_32BIT_LSB:
	case FORMAT_VYUY_P10_32BIT_LSB:
		return C_FMT_IDC_YUV422;
	case FORMAT_444:
	case FORMAT_444_P10_16BIT_MSB:
	case FORMAT_444_P10_16BIT_LSB:
	case FORMAT_444_P10_32BIT_MSB:
	case FORMAT_444_P10_32BIT_LSB:
		return C_FMT_IDC_YUV444;
	case FORMAT_400:
	case FORMAT_400_P10_16BIT_MSB:
	case FORMAT_400_P10_16BIT_LSB:
	case FORMAT_400_P10_32BIT_MSB:
	case FORMAT_400_P10_32BIT_LSB:
	case FORMAT_YUV444_24BIT:
		return C_FMT_IDC_YUV400;
	case FORMAT_RGB_24BIT_PACKED:
	case FORMAT_YUV444_24BIT_PACKED:
	case FORMAT_RGB_32BIT_PACKED:
	case FORMAT_RGB_P10_32BIT_PACKED:
	case FORMAT_YUV444_32BIT_PACKED:
	case FORMAT_YUV444_P10_32BIT_PACKED:
		return C_FMT_IDC_RGB;
	default:
		return C_FMT_IDC_YUV400;
	}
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

int wave6_vpu_build_up_dec_param(struct vpu_instance *inst,
				 struct dec_open_param *param)
{
	struct dec_info *p_dec_info = &inst->codec_info->dec_info;
	u32 reg_val;
	int ret;

	lockdep_assert_held(&inst->dev->hw_lock);

	p_dec_info->sec_axi.use_dec_ip = true;
	p_dec_info->sec_axi.use_dec_lf_row = true;
	switch (inst->std) {
	case W_HEVC_DEC:
		p_dec_info->seq_change_mask = SEQ_CHANGE_ENABLE_ALL_HEVC;
		break;
	case W_AVC_DEC:
		p_dec_info->seq_change_mask = SEQ_CHANGE_ENABLE_ALL_AVC;
		break;
	default:
		return -EINVAL;
	}

	vpu_write_reg_relaxed(inst->dev, W6_CMD_CREATE_INST_TEMP_BASE,
			      param->inst_buffer.temp_base);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_CREATE_INST_TEMP_SIZE,
			      param->inst_buffer.temp_size);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_CREATE_INST_BS_PARAM, VPU_STREAM_ENDIAN);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_CREATE_INST_ADDR_EXT, param->ext_addr_vcpu);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_CREATE_INST_DISP_MODE, param->disp_mode);

	reg_val = CREATE_INST_CORE_INFO_CQ_DEPTH(COMMAND_QUEUE_DEPTH) |
		  CREATE_INST_CORE_INFO_CORE_IDC(SINGLE_CORE_IDC) |
		  CREATE_INST_CORE_INFO_CORE_NUM(SINGLE_CORE);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_CREATE_INST_CORE_INFO, reg_val);

	reg_val = CREATE_INST_PRIORITY_SECURITY_FLAG(param->is_secure_inst) |
		  CREATE_INST_PRIORITY_VALUE(param->inst_priority);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_CREATE_INST_PRIORITY, reg_val);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_CREATE_INST_TIMEOUT_CYCLE_COUNT,
			      W6_VPU_TIMEOUT_CYCLE_COUNT);

	wave6_send_command(inst->dev, 0, inst->std, W6_CMD_CREATE_INSTANCE);
	ret = wave6_wait_vpu_busy(inst->dev, W6_VPU_BUSY_STATUS);
	if (ret) {
		dev_err(inst->dev->dev, "%s: timeout\n", __func__);
		return ret;
	}

	if (!vpu_read_reg_relaxed(inst->dev, W6_RET_SUCCESS)) {
		u32 reason_code = vpu_read_reg_relaxed(inst->dev, W6_RET_FAIL_REASON);

		wave6_print_reg_err(inst->dev, reason_code);
		return -EIO;
	}

	inst->id = vpu_read_reg_relaxed(inst->dev, W6_RET_INSTANCE_ID);

	return 0;
}

int wave6_vpu_dec_issue_seq_init(struct vpu_instance *inst)
{
	struct dec_info *p_dec_info;
	u32 reg_val;
	int ret;

	guard(mutex)(&inst->dev->hw_lock);

	p_dec_info = &inst->codec_info->dec_info;

	vpu_write_reg_relaxed(inst->dev, W6_CMD_DEC_INIT_SEQ_BS_RD_PTR, p_dec_info->stream_rd_ptr);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_DEC_INIT_SEQ_BS_WR_PTR, p_dec_info->stream_wr_ptr);

	reg_val = DEC_PIC_BS_OPTION_STREAM_END(p_dec_info->stream_end) |
		  DEC_PIC_BS_OPTION_EXPLICIT_END_ON;
	vpu_write_reg_relaxed(inst->dev, W6_CMD_DEC_INIT_SEQ_BS_OPTION, reg_val);
	reg_val = INIT_SEQ_OPTION_MODE(W6_INIT_SEQ_OPT_NORMAL);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_DEC_INIT_SEQ_OPTION, reg_val);

	wave6_send_command(inst->dev, inst->id, inst->std, W6_CMD_INIT_SEQ);
	ret = wave6_wait_vpu_busy(inst->dev, W6_VPU_BUSY_STATUS);
	if (ret) {
		dev_err(inst->dev->dev, "%s: timeout\n", __func__);
		return ret;
	}

	if (!vpu_read_reg_relaxed(inst->dev, W6_RET_SUCCESS)) {
		u32 reason_code = vpu_read_reg_relaxed(inst->dev, W6_RET_FAIL_REASON);

		wave6_print_reg_err(inst->dev, reason_code);
		return -EIO;
	}

	return 0;
}

static u32 wave6_dec_hevc_profile(u32 profile, u32 profile_comp)
{
	if (profile)
		return profile;

	if ((profile_comp & PROFILE_COMPATIBILITY_MAIN) &&
	    (profile_comp & PROFILE_COMPATIBILITY_MAIN10))
		return HEVC_PROFILE_MAIN;
	if (profile_comp & PROFILE_COMPATIBILITY_MAIN10)
		return HEVC_PROFILE_MAIN10;
	if (profile_comp & PROFILE_COMPATIBILITY_STILL_PICTURE)
		return HEVC_PROFILE_STILLPICTURE;

	return HEVC_PROFILE_MAIN;
}

static u32 wave6_dec_avc_profile(u32 profile)
{
	switch (profile) {
	case PROFILE_H264_BP:
		return H264_PROFILE_BP;
	case PROFILE_H264_HP:
		return H264_PROFILE_HP;
	case PROFILE_H264_MP:
		return H264_PROFILE_MP;
	case PROFILE_H264_HIGH10:
		return H264_PROFILE_HIGH10;
	case PROFILE_H264_EXTENDED:
		return H264_PROFILE_EXTENDED;
	default:
		return H264_PROFILE_BP;
	}
}

static void wave6_get_dec_seq_result(struct vpu_instance *inst, struct dec_seq_info *info)
{
	u32 profile, profile_comp;
	u32 reg_val;

	lockdep_assert_held(&inst->dev->hw_lock);

	info->rd_ptr = wave6_vpu_dec_get_rd_ptr(inst);

	reg_val = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_PIC_SIZE);
	info->pic_width = DEC_PIC_SIZE_WIDTH(reg_val);
	info->pic_height = DEC_PIC_SIZE_HEIGHT(reg_val);

	info->min_frame_buffer_count = vpu_read_reg_relaxed(inst->dev,
							    W6_RET_DEC_NUM_REQUIRED_FBC_FB);
	info->frame_buf_delay = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_NUM_REORDER_DELAY);
	info->req_mv_buffer_count = vpu_read_reg_relaxed(inst->dev,
							 W6_RET_DEC_NUM_REQUIRED_COL_BUF);

	reg_val = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_CROP_TOP_BOTTOM);
	info->pic_crop_rect.top = DEC_CROP_TOP(reg_val);
	info->pic_crop_rect.bottom = info->pic_height - DEC_CROP_BOTTOM(reg_val);

	reg_val = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_CROP_LEFT_RIGHT);
	info->pic_crop_rect.left = DEC_CROP_LEFT(reg_val);
	info->pic_crop_rect.right = info->pic_width - DEC_CROP_RIGHT(reg_val);

	info->f_rate_numerator = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_FRAME_RATE_NR);
	info->f_rate_denominator = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_FRAME_RATE_DR);

	reg_val = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_COLOR_SAMPLE);
	info->luma_bit_depth = DEC_COLOR_SAMPLE_L_BIT_DEPTH(reg_val);
	info->chroma_bit_depth = DEC_COLOR_SAMPLE_C_BIT_DEPTH(reg_val);
	info->c_fmt_idc = DEC_COLOR_SAMPLE_C_FMT_IDC(reg_val);
	info->aspect_rate_info = DEC_COLOR_SAMPLE_ASPECT_RATIO_IDC(reg_val);
	info->is_ext_sar = info->aspect_rate_info == H264_VUI_SAR_IDC_EXTENDED;
	if (info->is_ext_sar)
		info->aspect_rate_info = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_ASPECT_RATIO);
	info->bitrate = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_BIT_RATE);

	reg_val = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_SEQ_PARAM);
	info->level = DEC_SEQ_PARAM_LEVEL(reg_val);
	info->tier = DEC_SEQ_PARAM_TIER(reg_val);

	profile = DEC_SEQ_PARAM_PROFILE(reg_val);
	profile_comp = DEC_SEQ_PARAM_PROFILE_COMPATIBILITY(reg_val);
	if (inst->std == W_HEVC_DEC)
		info->profile = wave6_dec_hevc_profile(profile, profile_comp);
	else if (inst->std == W_AVC_DEC)
		info->profile = wave6_dec_avc_profile(profile);

	reg_val = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_COLOR_CONFIG);
	if (reg_val) {
		info->color.video_signal_type_present = true;
		info->color.color_description_present = DEC_COLOR_CONFIG_COLOR_PRESENT(reg_val);
		info->color.color_primaries = DEC_COLOR_CONFIG_COLOR_PRIMARIES(reg_val);
		info->color.transfer_characteristics = DEC_COLOR_CONFIG_TRANS_CHAR(reg_val);
		info->color.matrix_coefficients = DEC_COLOR_CONFIG_MATRIX_COEFF(reg_val);
		info->color.color_range = DEC_COLOR_CONFIG_COLOR_RANGE(reg_val);
	} else {
		info->color.video_signal_type_present = false;
	}
}

int wave6_vpu_dec_get_seq_info(struct vpu_instance *inst, struct dec_seq_info *info)
{
	int ret;

	lockdep_assert_held(&inst->dev->hw_lock);

	ret = wave6_send_query(inst->dev, inst->id, inst->std, W6_QUERY_OPT_GET_RESULT);
	if (ret)
		return ret;

	if (vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_DECODING_SUCCESS) != 1) {
		info->err_reason = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_ERR_INFO);
		ret = -EIO;
	} else {
		info->warn_info = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_WARN_INFO);
	}

	wave6_get_dec_seq_result(inst, info);

	return ret;
}

static bool wave6_check_aux_vbuf(struct vpu_instance *inst,
				 enum aux_buffer_type type, size_t count)
{
	for (size_t i = 0; i < count; i++) {
		if (!inst->aux_vbuf[type][i].daddr)
			return false;
	}

	return true;
}

int wave6_vpu_dec_register_frame_buffer(struct vpu_instance *inst)
{
	size_t fbc_remain, mv_remain, fbc_idx = 0, mv_idx = 0;
	size_t k, group_num, fbc_count, mv_count;
	struct dec_info *p_dec_info;
	struct frame_buffer *fb_arr;
	dma_addr_t fbc_cr_tbl_addr;
	u32 reg_val;
	int ret;

	guard(mutex)(&inst->dev->hw_lock);

	p_dec_info = &inst->codec_info->dec_info;

	fb_arr = &inst->frame_buf[0];
	fbc_count = p_dec_info->seq_info.min_frame_buffer_count;
	mv_count = p_dec_info->seq_info.req_mv_buffer_count;
	if (!fbc_count || !mv_count)
		return -EINVAL;

	if (!wave6_check_aux_vbuf(inst, AUX_BUF_FBC_Y_TBL, fbc_count) ||
	    !wave6_check_aux_vbuf(inst, AUX_BUF_FBC_C_TBL, fbc_count) ||
	    !wave6_check_aux_vbuf(inst, AUX_BUF_MV_COL, mv_count))
		return -EINVAL;

	reg_val = SET_FB_PIC_SIZE_WIDTH(p_dec_info->seq_info.pic_width) |
		  SET_FB_PIC_SIZE_HEIGHT(p_dec_info->seq_info.pic_height);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_SET_FB_PIC_SIZE, reg_val);
	reg_val = SET_FB_PIC_INFO_C_FMT_IDC(p_dec_info->seq_info.c_fmt_idc) |
		  SET_FB_PIC_INFO_L_BIT_DEPTH(p_dec_info->seq_info.luma_bit_depth) |
		  SET_FB_PIC_INFO_C_BIT_DEPTH(p_dec_info->seq_info.chroma_bit_depth);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_SET_FB_PIC_INFO, reg_val);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_SET_FB_DEFAULT_CDF, 0);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_SET_FB_SEGMAP, 0);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_SET_FB_MV_COL_PRE_ENT, 0);

	fbc_remain = fbc_count;
	mv_remain = mv_count;
	group_num = DIV_ROUND_UP(max(fbc_count, mv_count), MAX_SET_FB_GROUP_SIZE);

	for (size_t i = 0; i < group_num; i++) {
		u32 set_fbc_num = min(fbc_remain, MAX_SET_FB_GROUP_SIZE);
		u32 set_mv_num = min(mv_remain, MAX_SET_FB_GROUP_SIZE);
		u32 fbc_start_no = i * MAX_SET_FB_GROUP_SIZE;
		u32 mv_start_no = i * MAX_SET_FB_GROUP_SIZE;
		bool last_group = i == group_num - 1;
		bool first_group = i == 0;
		u32 fbc_end_no, mv_end_no;

		fbc_end_no = fbc_start_no + set_fbc_num - 1;
		mv_end_no = mv_start_no + set_mv_num - 1;

		reg_val = SET_FB_OPTION_ENDIAN(VDI_128BIT_BIG_ENDIAN);
		if (first_group)
			reg_val |= SET_FB_OPTION_START;
		if (last_group)
			reg_val |= SET_FB_OPTION_END;
		vpu_write_reg_relaxed(inst->dev, W6_CMD_SET_FB_OPTION, reg_val);

		reg_val = SET_FB_NUM_FBC_START_IDX(fbc_start_no) |
			  SET_FB_NUM_FBC_END_IDX(fbc_end_no) |
			  SET_FB_NUM_MV_COL_START_IDX(mv_start_no) |
			  SET_FB_NUM_MV_COL_END_IDX(mv_end_no);
		vpu_write_reg_relaxed(inst->dev, W6_CMD_SET_FB_NUM, reg_val);

		for (k = 0; k < set_fbc_num; k++) {
			vpu_write_reg_relaxed(inst->dev, W6_CMD_SET_FB_FBC_Y(k),
					      fb_arr[fbc_idx].buf_y);
			vpu_write_reg_relaxed(inst->dev, W6_CMD_SET_FB_FBC_C(k),
					      fb_arr[fbc_idx].buf_cb);
			vpu_write_reg_relaxed(inst->dev, W6_CMD_SET_FB_FBC_CR(k),
					      fb_arr[fbc_idx].buf_cr);
			vpu_write_reg_relaxed(inst->dev, W6_CMD_SET_FB_FBC_Y_OFFSET(k),
					      inst->aux_vbuf[AUX_BUF_FBC_Y_TBL][fbc_idx].daddr);
			vpu_write_reg_relaxed(inst->dev, W6_CMD_SET_FB_FBC_C_OFFSET(k),
					      inst->aux_vbuf[AUX_BUF_FBC_C_TBL][fbc_idx].daddr);
			fbc_cr_tbl_addr = inst->aux_vbuf[AUX_BUF_FBC_C_TBL][fbc_idx].daddr +
					  (inst->aux_vbuf[AUX_BUF_FBC_C_TBL][fbc_idx].size >> 1);
			vpu_write_reg_relaxed(inst->dev, W6_CMD_SET_FB_FBC_CR_OFFSET(k),
					      fbc_cr_tbl_addr);
			fbc_idx++;
		}
		fbc_remain -= k;

		for (k = 0; k < set_mv_num; k++) {
			vpu_write_reg_relaxed(inst->dev, W6_CMD_SET_FB_MV_COL(k),
					      inst->aux_vbuf[AUX_BUF_MV_COL][mv_idx].daddr);
			mv_idx++;
		}
		mv_remain -= k;

		wave6_send_command(inst->dev, inst->id, inst->std, W6_CMD_SET_FB);
		ret = wave6_wait_vpu_busy(inst->dev, W6_VPU_BUSY_STATUS);
		if (ret) {
			dev_err(inst->dev->dev, "%s: timeout\n", __func__);
			return ret;
		}

		if (!vpu_read_reg_relaxed(inst->dev, W6_RET_SUCCESS))
			return -EIO;
	}

	return 0;
}

static u32 wave6_dec_out_fmt(enum frame_buffer_format fmt)
{
	return SET_DISP_COMMON_PIC_INFO_C_FMT_IDC(get_chroma_format_idc(fmt)) |
	       SET_DISP_COMMON_PIC_INFO_OUT_JUSTIFY(WTL_RIGHT_JUSTIFIED) |
	       SET_DISP_COMMON_PIC_INFO_OUT_PIXEL(WTL_PIXEL_8BIT);
}

int wave6_vpu_dec_register_display_buffer(struct vpu_instance *inst, struct frame_buffer fb)
{
	struct dec_info *p_dec_info;
	u32 reg_val;
	int ret;

	guard(mutex)(&inst->dev->hw_lock);

	p_dec_info = &inst->codec_info->dec_info;

	vpu_write_reg_relaxed(inst->dev, W6_CMD_DEC_SET_DISP_SCL_PARAM,
			      inst->scaler_info.enable);
	reg_val = SET_DISP_SCL_PIC_SIZE_WIDTH(inst->scaler_info.width) |
		  SET_DISP_SCL_PIC_SIZE_HEIGHT(inst->scaler_info.height);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_DEC_SET_DISP_SCL_PIC_SIZE, reg_val);
	reg_val = SET_DISP_PIC_SIZE_WIDTH(p_dec_info->seq_info.pic_width) |
		  SET_DISP_PIC_SIZE_HEIGHT(p_dec_info->seq_info.pic_height);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_DEC_SET_DISP_PIC_SIZE, reg_val);

	reg_val = SET_DISP_COMMON_PIC_INFO_BWB_ON |
		  wave6_dec_out_fmt(p_dec_info->out_fmt) |
		  SET_DISP_COMMON_PIC_INFO_PIXEL_ORDER(PIXEL_ORDER_INCREASING) |
		  SET_DISP_COMMON_PIC_INFO_CBCR_ORDER(inst->nv21) |
		  SET_DISP_COMMON_PIC_INFO_2PLANE(inst->cbcr_interleave) |
		  SET_DISP_COMMON_PIC_INFO_STRIDE(fb.stride);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_DEC_SET_DISP_COMMON_PIC_INFO, reg_val);
	reg_val = SET_DISP_OPTION_ENDIAN(VDI_128BIT_BIG_ENDIAN);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_DEC_SET_DISP_OPTION, reg_val);
	reg_val = SET_DISP_PIC_INFO_L_BIT_DEPTH(fb.luma_bit_depth) |
		  SET_DISP_PIC_INFO_C_BIT_DEPTH(fb.chroma_bit_depth) |
		  SET_DISP_PIC_INFO_C_FMT_IDC(fb.c_fmt_idc);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_DEC_SET_DISP_PIC_INFO, reg_val);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_DEC_SET_DISP_Y_BASE, fb.buf_y);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_DEC_SET_DISP_CB_BASE, fb.buf_cb);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_DEC_SET_DISP_CR_BASE, fb.buf_cr);

	wave6_send_command(inst->dev, inst->id, inst->std, W6_CMD_DEC_SET_DISP);
	ret = wave6_wait_vpu_busy(inst->dev, W6_VPU_BUSY_STATUS);
	if (ret) {
		dev_err(inst->dev->dev, "%s: timeout\n", __func__);
		return ret;
	}

	if (!vpu_read_reg_relaxed(inst->dev, W6_RET_SUCCESS))
		return -EIO;

	wave6_dec_set_display_buffer(inst, fb);

	return 0;
}

int wave6_vpu_dec_start_one_frame(struct vpu_instance *inst, struct dec_param *param,
				  u32 *fail_res)
{
	struct dec_info *p_dec_info;
	u32 reg_val;
	int ret;

	guard(mutex)(&inst->dev->hw_lock);

	p_dec_info = &inst->codec_info->dec_info;

	vpu_write_reg_relaxed(inst->dev, W6_CMD_DEC_PIC_BS_RD_PTR, p_dec_info->stream_rd_ptr);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_DEC_PIC_BS_WR_PTR, p_dec_info->stream_wr_ptr);

	reg_val = DEC_PIC_BS_OPTION_STREAM_END(p_dec_info->stream_end) |
		  DEC_PIC_BS_OPTION_EXPLICIT_END_ON;
	vpu_write_reg_relaxed(inst->dev, W6_CMD_DEC_PIC_BS_OPTION, reg_val);

	reg_val = DEC_PIC_SEC_AXI_IP_ENABLE(p_dec_info->sec_axi.use_dec_ip) |
		  DEC_PIC_SEC_AXI_LF_ENABLE(p_dec_info->sec_axi.use_dec_lf_row);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_DEC_PIC_SEC_AXI, reg_val);

	reg_val = DEC_PIC_OPTION_MODE(W6_DEC_PIC_OPT_NORMAL);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_DEC_PIC_OPTION, reg_val);

	reg_val = DEC_PIC_TEMPORAL_ID_PLUS1_SPATIAL(DECODE_ALL_SPATIAL_LAYERS) |
		  DEC_PIC_TEMPORAL_ID_PLUS1(DECODE_ALL_TEMPORAL_LAYERS);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_DEC_PIC_TEMPORAL_ID_PLUS1, reg_val);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_DEC_PIC_SEQ_CHANGE_ENABLE_FLAG,
			      p_dec_info->seq_change_mask);
	reg_val = lower_32_bits(param->timestamp);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_DEC_PIC_TIMESTAMP_LOW, reg_val);
	reg_val = upper_32_bits(param->timestamp);
	vpu_write_reg_relaxed(inst->dev, W6_CMD_DEC_PIC_TIMESTAMP_HIGH, reg_val);

	wave6_send_command(inst->dev, inst->id, inst->std, W6_CMD_DEC_PIC);
	ret = wave6_wait_vpu_busy(inst->dev, W6_VPU_BUSY_STATUS);
	if (ret) {
		dev_err(inst->dev->dev, "%s: timeout\n", __func__);
		return ret;
	}

	if (!vpu_read_reg_relaxed(inst->dev, W6_RET_SUCCESS)) {
		*fail_res = vpu_read_reg_relaxed(inst->dev, W6_RET_FAIL_REASON);
		wave6_print_reg_err(inst->dev, *fail_res);
		return -EIO;
	}

	return 0;
}

int wave6_vpu_dec_get_output_info(struct vpu_instance *inst, struct dec_output_info *info)
{
	int decoded_idx = -1, disp_idx = -1;
	struct dec_info *p_dec_info;
	unsigned long idc;
	u32 reg_val, i;
	int ret;

	if (WARN_ON(!info))
		return -EINVAL;

	guard(mutex)(&inst->dev->hw_lock);

	p_dec_info = &inst->codec_info->dec_info;

	ret = wave6_send_query(inst->dev, inst->id, inst->std, W6_QUERY_OPT_GET_RESULT);
	if (ret) {
		info->rd_ptr = p_dec_info->stream_rd_ptr;
		info->wr_ptr = p_dec_info->stream_wr_ptr;
		return ret;
	}

	info->decoding_success = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_DECODING_SUCCESS);
	if (!info->decoding_success)
		info->error_reason = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_ERR_INFO);
	else
		info->warn_info = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_WARN_INFO);

	reg_val = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_PIC_TYPE);
	info->ctu_size = DEC_PIC_TYPE_CTU_SIZE(reg_val);
	info->nal_type = DEC_PIC_TYPE_NAL_UNIT_TYPE(reg_val);

	if (reg_val & DEC_PIC_TYPE_B)
		info->pic_type = PIC_TYPE_B;
	else if (reg_val & DEC_PIC_TYPE_P)
		info->pic_type = PIC_TYPE_P;
	else if (reg_val & DEC_PIC_TYPE_I)
		info->pic_type = PIC_TYPE_I;
	else
		info->pic_type = PIC_TYPE_MAX;
	if (inst->std == W_HEVC_DEC) {
		if (info->pic_type == PIC_TYPE_I &&
		    (info->nal_type == H265_NAL_UNIT_TYPE_IDR_W_RADL ||
		     info->nal_type == H265_NAL_UNIT_TYPE_IDR_N_LP))
			info->pic_type = PIC_TYPE_IDR;
	} else if (inst->std == W_AVC_DEC) {
		if (info->pic_type == PIC_TYPE_I &&
		    info->nal_type == H264_NAL_UNIT_TYPE_IDR_PICTURE)
			info->pic_type = PIC_TYPE_IDR;
	}

	reg_val = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_DECODED_FLAG);
	if (reg_val) {
		dma_addr_t addr = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_DECODED_ADDR);

		decoded_idx = wave6_dec_get_display_buffer(inst, addr);
		info->frame_decoded_addr = addr;
		info->frame_decoded = true;
	}

	reg_val = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_DISPLAY_FLAG);
	if (reg_val) {
		dma_addr_t addr = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_DISPLAY_ADDR);

		disp_idx = wave6_dec_get_display_buffer(inst, addr);
		info->frame_display_addr = addr;
		info->frame_display = true;
	}

	idc = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_DISP_IDC);
	for_each_set_bit(i, &idc, WAVE6_MAX_FBS) {
		dma_addr_t addr;

		addr = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_DISP_LINEAR_ADDR(i));

		info->disp_frame_addr[info->disp_frame_num] = addr;
		info->disp_frame_num++;
	}

	idc = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_RELEASE_IDC);
	for_each_set_bit(i, &idc, WAVE6_MAX_FBS) {
		dma_addr_t addr;

		addr = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_DISP_LINEAR_ADDR(i));

		wave6_dec_remove_display_buffer(inst, addr);
		info->release_disp_frame_addr[info->release_disp_frame_num] = addr;
		info->release_disp_frame_num++;
	}

	if (inst->std == W_HEVC_DEC) {
		info->decoded_poc = -1;
		info->display_poc = -1;
		if (decoded_idx >= 0)
			info->decoded_poc = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_PIC_POC);
	} else if (inst->std == W_AVC_DEC) {
		info->decoded_poc = -1;
		info->display_poc = -1;
		if (decoded_idx >= 0)
			info->decoded_poc = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_PIC_POC);
	}

	reg_val = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_PIC_SIZE);
	info->dec_pic_width = DEC_PIC_SIZE_WIDTH(reg_val);
	info->dec_pic_height = DEC_PIC_SIZE_HEIGHT(reg_val);

	info->rd_ptr = wave6_vpu_dec_get_rd_ptr(inst);
	info->wr_ptr = p_dec_info->stream_wr_ptr;
	info->byte_pos_frame_start = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_AU_START_POS);
	info->byte_pos_frame_end = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_AU_END_POS);
	info->stream_end = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_STREAM_END);
	info->notification_flags = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_NOTIFICATION);
	info->last_frame_in_au = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_LAST_FRAME_FLAG);

	reg_val = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_TIMESTAMP_LOW);
	info->timestamp = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_TIMESTAMP_HIGH);
	info->timestamp = (info->timestamp << 32) | reg_val;

	if (decoded_idx >= 0 && decoded_idx < WAVE6_MAX_FBS)
		p_dec_info->dec_out_info[decoded_idx].decoded_poc = info->decoded_poc;

	if (disp_idx >= 0 && disp_idx < WAVE6_MAX_FBS) {
		info->display_poc = p_dec_info->dec_out_info[disp_idx].decoded_poc;
		info->disp_pic_width = p_dec_info->dec_out_info[disp_idx].dec_pic_width;
		info->disp_pic_height = p_dec_info->dec_out_info[disp_idx].dec_pic_height;
	}

	info->sequence_no = p_dec_info->seq_info.sequence_no;
	if (decoded_idx >= 0 && decoded_idx < WAVE6_MAX_FBS)
		p_dec_info->dec_out_info[decoded_idx] = *info;

	if (info->notification_flags & DEC_NOTI_FLAG_SEQ_CHANGE) {
		wave6_get_dec_seq_result(inst, &p_dec_info->seq_info);
		p_dec_info->seq_info.sequence_no++;
	}

	return 0;
}

int wave6_vpu_dec_fini_seq(struct vpu_instance *inst, u32 *fail_res)
{
	int ret;

	lockdep_assert_held(&inst->dev->hw_lock);

	wave6_send_command(inst->dev, inst->id, inst->std, W6_CMD_DESTROY_INSTANCE);
	ret = wave6_wait_vpu_busy(inst->dev, W6_VPU_BUSY_STATUS);
	if (ret)
		return -ETIMEDOUT;

	if (!vpu_read_reg_relaxed(inst->dev, W6_RET_SUCCESS)) {
		*fail_res = vpu_read_reg_relaxed(inst->dev, W6_RET_FAIL_REASON);
		wave6_print_reg_err(inst->dev, *fail_res);
		return -EIO;
	}

	return 0;
}

dma_addr_t wave6_vpu_dec_get_rd_ptr(struct vpu_instance *inst)
{
	lockdep_assert_held(&inst->dev->hw_lock);

	return vpu_read_reg(inst->dev, W6_RET_DEC_BS_RD_PTR);
}

int wave6_vpu_dec_flush_instance(struct vpu_instance *inst)
{
	struct dec_info *p_dec_info;
	unsigned long remove_idc;
	int ret, index;
	u32 using_idc;

	guard(mutex)(&inst->dev->hw_lock);

	p_dec_info = &inst->codec_info->dec_info;
	if (!p_dec_info->seq_info_obtained)
		return -EINVAL;

	wave6_send_command(inst->dev, inst->id, inst->std, W6_CMD_FLUSH_INSTANCE);
	ret = wave6_wait_vpu_busy(inst->dev, W6_VPU_BUSY_STATUS);
	if (ret)
		return -ETIMEDOUT;

	if (!vpu_read_reg_relaxed(inst->dev, W6_RET_SUCCESS)) {
		u32 reg_val;

		reg_val = vpu_read_reg_relaxed(inst->dev, W6_RET_FAIL_REASON);
		wave6_print_reg_err(inst->dev, reg_val);
		return -EIO;
	}

	ret = wave6_send_query(inst->dev, inst->id, inst->std, W6_QUERY_OPT_GET_FLUSH_CMD_INFO);
	if (ret)
		return ret;

	remove_idc = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_FLUSH_CMD_BUF_STATE_UNUSED_IDC) |
		     vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_FLUSH_CMD_BUF_STATE_USED_IDC);
	if (remove_idc)
		dev_dbg(inst->dev->dev, "%s: remove_idc 0x%lx\n", __func__, remove_idc);

	using_idc = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_FLUSH_CMD_BUF_STATE_USING_IDC);
	if (using_idc)
		dev_dbg(inst->dev->dev, "%s: using_idc 0x%x\n", __func__, using_idc);

	for_each_set_bit(index, &remove_idc, WAVE6_MAX_FBS) {
		dma_addr_t addr;

		addr = vpu_read_reg_relaxed(inst->dev, W6_RET_DEC_FLUSH_CMD_DISP_ADDR(index));
		wave6_dec_remove_display_buffer(inst, addr);
	}

	return 0;
}
