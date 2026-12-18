// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include "iris_core.h"
#include "iris_ctrls.h"
#include "iris_hfi_gen1.h"
#include "iris_hfi_gen1_defines.h"
#include "iris_platform_common.h"
#include "iris_vpu_buffer.h"
#include "iris_vpu_common.h"

#define WRAPPER_INTR_STATUS_A2HWD_BMSK	BIT(4)

static const struct iris_firmware_desc iris_venus_5_4_desc = {
	.firmware_data = &iris_hfi_gen1_ar50_data,
	.get_vpu_buffer_size = iris_vpu_ar50lt_gen1_buf_size,
	.fwname = "qcom/venus-5.4/venus.mbn",
};

static const struct iris_firmware_desc iris_venus_5_2_desc = {
	.firmware_data = &iris_hfi_gen1_ar50_data,
	.get_vpu_buffer_size = iris_vpu_ar50lt_gen1_buf_size,
	.fwname = "qcom/venus-5.2/venus.mbn",
};

static const u32 iris_fmts_ar50_dec[] = {
	V4L2_PIX_FMT_H264,
	V4L2_PIX_FMT_HEVC,
	V4L2_PIX_FMT_VP9,
};

static const struct iris_power_domain_data iris_ctrl_ar50 = {
	.pd_names = (const char *[]) {
		"venus",
	},
	.pd_cnt = 1,
	.clk_names = (const char *[]) {
		"core", "iface", "bus",
	},
	.clk_cnt = 3,
};

static const struct iris_power_domain_data iris_vcodec_ar50[] = {
	{
		.pd_names = (const char *[]) {
			"vcodec0",
		},
		.pd_cnt = 1,
		.clk_names = (const char *[]) {
			"vcodec0_core", "vcodec0_bus",
		},
		.clk_cnt = 2,
	},
};

static const struct iris_power_domain_data iris_vcodec_sdm845[] = {
	{
		.pd_names = (const char *[]) {
			"vcodec0",
		},
		.pd_cnt = 1,
		.clk_names = (const char *[]) {
			"vcodec0_core", "vcodec0_bus",
		},
		.clk_cnt = 2,
	},
	{
		.pd_names = (const char *[]) {
			"vcodec1",
		},
		.pd_cnt = 1,
		.clk_names = (const char *[]) {
			"vcodec1_core", "vcodec1_bus",
		},
		.clk_cnt = 2,
	},
};

static const char * const iris_opp_clk_table_ar50[] = {
	"vcodec0_core",
	NULL,
};

static const struct bw_info sc7180_bw_table_dec[] = {
	{ ((4096 * 2160) / 256) * 30, 1386000 },
	{ ((1920 * 1080) / 256) * 60,  865000 },
	{ ((1920 * 1080) / 256) * 30,  530000 },
};

static const struct icc_info sc7180_icc_table[] = {
	{ "cpu-cfg",    1000, 1000    },
	{ "video-mem",  1000, 1875000 },
};

static const char * const sc7180_opp_pd_table[] = { "cx" };

static const struct tz_cp_config sc7180_tz_cp_config[] = {
	{
		.cp_start = 0,
		.cp_size = 0x70800000,
		.cp_nonpixel_start = 0x01000000,
		.cp_nonpixel_size = 0x24800000,
	},
};

static struct platform_inst_caps sc7180_inst_caps = {
	.min_frame_width = 96,
	.max_frame_width = 4096,
	.min_frame_height = 96,
	.max_frame_height = 4096,
	.max_mbpf = (4096 * 2304) / 256,
	.mb_cycles_vsp = 10,
	.mb_cycles_vpp = 200,
	.max_frame_rate = 120,
	.max_operating_rate = 120,
};

const struct iris_platform_data sc7180_data = {
	.firmware_desc_gen1 = &iris_venus_5_4_desc,
	.vpu_ops = &iris_vpu_ar50_ops,
	.icc_tbl = sc7180_icc_table,
	.icc_tbl_size = ARRAY_SIZE(sc7180_icc_table),
	.bw_tbl_dec = sc7180_bw_table_dec,
	.bw_tbl_dec_size = ARRAY_SIZE(sc7180_bw_table_dec),
	.ctrl_data = &iris_ctrl_ar50,
	.vcodec_data = iris_vcodec_ar50,
	.opp_pd_tbl = sc7180_opp_pd_table,
	.opp_pd_tbl_size = ARRAY_SIZE(sc7180_opp_pd_table),
	.opp_clk_tbl = iris_opp_clk_table_ar50,
	/* Upper bound of DMA address range */
	.dma_mask = 0xe0000000 - 1,
	.inst_iris_fmts = iris_fmts_ar50_dec,
	.inst_iris_fmts_size = ARRAY_SIZE(iris_fmts_ar50_dec),
	.inst_caps = &sc7180_inst_caps,
	.tz_cp_config_data = sc7180_tz_cp_config,
	.tz_cp_config_data_size = ARRAY_SIZE(sc7180_tz_cp_config),
	.num_vpp_pipe = 1,
	.wd_intr_mask = WRAPPER_INTR_STATUS_A2HWD_BMSK,
	.icc_ib_multiplier = 1,
	.max_session_count = 16,
	.max_core_mbpf = ((4096 * 2176) / 256) * 2,
	.max_core_mbps = ((4096 * 2176) / 256) * 30 + ((1920 * 1088) / 256) * 30,
};

static const struct icc_info sdm845_icc_table[] = {
	{ "cpu-cfg",    1000, 1000    },
	{ "video-mem",  1000, 5551000 },
};

static const struct bw_info sdm845_bw_table_dec[] = {
	{ ((4096 * 2160) / 256) * 60, 3929000 },
	{ ((4096 * 2160) / 256) * 30, 1987000 },
	{ ((1920 * 1080) / 256) * 60, 1040000 },
	{ ((1920 * 1080) / 256) * 30,  530000 },
};

const struct iris_platform_data sdm845_data = {
	.firmware_desc_gen1 = &iris_venus_5_2_desc,
	.vpu_ops = &iris_vpu_ar50_ops,
	.icc_tbl = sdm845_icc_table,
	.icc_tbl_size = ARRAY_SIZE(sdm845_icc_table),
	.bw_tbl_dec = sdm845_bw_table_dec,
	.bw_tbl_dec_size = ARRAY_SIZE(sdm845_bw_table_dec),
	.ctrl_data = &iris_ctrl_ar50,
	.vcodec_data = iris_vcodec_sdm845,
	.num_cores = ARRAY_SIZE(iris_vcodec_sdm845),
	.opp_pd_tbl = sc7180_opp_pd_table,
	.opp_pd_tbl_size = ARRAY_SIZE(sc7180_opp_pd_table),
	.opp_clk_tbl = iris_opp_clk_table_ar50,
	/* Upper bound of DMA address range */
	.dma_mask = 0xe0000000 - 1,
	.inst_iris_fmts = iris_fmts_ar50_dec,
	.inst_iris_fmts_size = ARRAY_SIZE(iris_fmts_ar50_dec),
	.inst_caps = &sc7180_inst_caps,
	.tz_cp_config_data = sc7180_tz_cp_config,
	.tz_cp_config_data_size = ARRAY_SIZE(sc7180_tz_cp_config),
	.num_vpp_pipe = 1,
	.wd_intr_mask = WRAPPER_INTR_STATUS_A2HWD_BMSK,
	.icc_ib_multiplier = 1,
	.max_session_count = 16,
	.max_core_mbpf = ((4096 * 2176) / 256) * 2,
	.max_core_mbps = ((4096 * 2176) / 256) * 60,
};
