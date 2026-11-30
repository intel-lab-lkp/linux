// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include <linux/array_size.h>
#include <linux/bits.h>
#include <linux/pm_domain.h>

#include <dt-bindings/interconnect/qcom,sm8250-cam-icc.h>

#include "qcom-cam-icc-core.h"

#define SM8250_CDM		0x0000
#define SM8250_FD		0x0600
#define SM8250_IFE_LINEAR	0x0a00
#define SM8250_IFE_RDI_RD	0x1000
#define SM8250_IFE_RDI_WR	0x1400
#define SM8250_IFE_UBWC_STATS	0x1a00
#define SM8250_IPE0_RD		0x1e00
#define SM8250_IPE1_BPS_RD	0x2400
#define SM8250_IPE_BPS_WR	0x2800
#define SM8250_JPEG		0x2e00

enum {
	SM8250_CAMNOC_RT0_WR = SLAVE_CAMNOC_AHB + 1,
	SM8250_CAMNOC_RT0_RD,
	SM8250_CAMNOC_NRT0_WR,
	SM8250_CAMNOC_NRT0_RD,
	SM8250_CAMNOC_NUM_NODES,
};

static const struct qcom_cam_icc_node sm8250_nodes[] = {
	CAMNOC_PORT(MASTER_CAMNOC_IFE_LINEAR_WR, "camnoc_ife_linear_wr", SM8250_CAMNOC_RT0_WR),
	CAMNOC_PORT(MASTER_CAMNOC_IFE_RDI_WR, "camnoc_ife_rdi_wr", SM8250_CAMNOC_RT0_WR),
	CAMNOC_PORT(MASTER_CAMNOC_IFE_RDI_RD, "camnoc_ife_rdi_rd", SM8250_CAMNOC_RT0_RD),
	CAMNOC_PORT(MASTER_CAMNOC_JPEG_WR, "camnoc_jpeg_wr", SM8250_CAMNOC_NRT0_WR),
	CAMNOC_PORT(MASTER_CAMNOC_JPEG_RD, "camnoc_jpeg_rd", SM8250_CAMNOC_NRT0_RD),
	{
		.name = "camnoc_ahb",
		.id = MASTER_CAMNOC_AHB,
		.num_links = 1,
		.links = { SLAVE_CAMNOC_AHB },
	},
	CAMNOC_LINK_SLAVE(SLAVE_CAMNOC_HF, "camnoc_hf", "hf"),
	CAMNOC_LINK_SLAVE(SLAVE_CAMNOC_SF, "camnoc_sf", "sf"),
	CAMNOC_LINK_SLAVE(SLAVE_CAMNOC_AHB, "camnoc_ahb_slv", "cfg"),
	CAMNOC_INTERNAL(SM8250_CAMNOC_RT0_WR, "camnoc_rt0_wr", SLAVE_CAMNOC_HF,
			QCOM_CAM_ICC_MERGE_SUM_INTERLEAVE),
	CAMNOC_INTERNAL(SM8250_CAMNOC_RT0_RD, "camnoc_rt0_rd", SLAVE_CAMNOC_HF,
			QCOM_CAM_ICC_MERGE_SUM_INTERLEAVE),
	CAMNOC_INTERNAL(SM8250_CAMNOC_NRT0_WR, "camnoc_nrt0_wr", SLAVE_CAMNOC_SF,
			QCOM_CAM_ICC_MERGE_SUM_INTERLEAVE),
	CAMNOC_INTERNAL(SM8250_CAMNOC_NRT0_RD, "camnoc_nrt0_rd", SLAVE_CAMNOC_SF,
			QCOM_CAM_ICC_MERGE_SUM_INTERLEAVE),
};

static const struct qcom_cam_icc_ahb_level sm8250_ahb_levels[] = {
	{ .cfg_kbps = 76800,	.slow_ahb_rate = 80000000 },
	{ .cfg_kbps = 150000,	.slow_ahb_rate = 80000000 },
	{ .cfg_kbps = 300000,	.slow_ahb_rate = 80000000 },
};

static const char * const sm8250_rail_pd_names[] = { "mmcx" };

static const struct dev_pm_domain_attach_data sm8250_rail_pd_data = {
	.pd_names = sm8250_rail_pd_names,
	.num_pd_names = ARRAY_SIZE(sm8250_rail_pd_names),
	.pd_flags = PD_FLAG_REQUIRED_OPP,
};

static const struct qcom_cam_icc_qos sm8250_qos[] = {
	CAMNOC_QOS(SM8250_CDM, URGENCY_LOW, 0x3),
	CAMNOC_QOS(SM8250_FD, URGENCY_LOW, 0x33),
	CAMNOC_QOS(SM8250_IFE_LINEAR, PRIORITYLUT_LOW, 0x66665433),
	CAMNOC_QOS(SM8250_IFE_LINEAR, PRIORITYLUT_HIGH, 0x66666666),
	CAMNOC_QOS(SM8250_IFE_LINEAR, URGENCY_LOW, 0x1030),
	CAMNOC_QOS(SM8250_IFE_LINEAR, DANGERLUT_LOW, 0xffffff00),
	CAMNOC_QOS(SM8250_IFE_LINEAR, SAFELUT_LOW, 0xf),
	CAMNOC_QOS(SM8250_IFE_RDI_RD, URGENCY_LOW, 0x3),
	CAMNOC_QOS(SM8250_IFE_RDI_RD, DANGERLUT_LOW, 0x0),
	CAMNOC_QOS(SM8250_IFE_RDI_WR, PRIORITYLUT_LOW, 0x66665433),
	CAMNOC_QOS(SM8250_IFE_RDI_WR, PRIORITYLUT_HIGH, 0x66666666),
	CAMNOC_QOS(SM8250_IFE_RDI_WR, URGENCY_LOW, 0x1030),
	CAMNOC_QOS(SM8250_IFE_RDI_WR, DANGERLUT_LOW, 0xffffff00),
	CAMNOC_QOS(SM8250_IFE_RDI_WR, SAFELUT_LOW, 0xf),
	CAMNOC_QOS(SM8250_IFE_UBWC_STATS, PRIORITYLUT_LOW, 0x66665433),
	CAMNOC_QOS(SM8250_IFE_UBWC_STATS, PRIORITYLUT_HIGH, 0x66666666),
	CAMNOC_QOS(SM8250_IFE_UBWC_STATS, URGENCY_LOW, 0x1030),
	CAMNOC_QOS(SM8250_IFE_UBWC_STATS, DANGERLUT_LOW, 0xffffff00),
	CAMNOC_QOS(SM8250_IFE_UBWC_STATS, SAFELUT_LOW, 0xf),
	CAMNOC_QOS(SM8250_IPE0_RD, URGENCY_LOW, 0x3),
	CAMNOC_QOS(SM8250_IPE1_BPS_RD, URGENCY_LOW, 0x3),
	CAMNOC_QOS(SM8250_IPE_BPS_WR, PRIORITYLUT_LOW, 0x33333333),
	CAMNOC_QOS(SM8250_IPE_BPS_WR, PRIORITYLUT_HIGH, 0x33333333),
	CAMNOC_QOS(SM8250_IPE_BPS_WR, URGENCY_LOW, 0x30),
	CAMNOC_QOS(SM8250_JPEG, PRIORITYLUT_LOW, 0x22222222),
	CAMNOC_QOS(SM8250_JPEG, PRIORITYLUT_HIGH, 0x22222222),
	CAMNOC_QOS(SM8250_JPEG, URGENCY_LOW, 0x22),
};

static const struct qcom_cam_icc_sbm sm8250_sbm = {
	.enable_reg = 0x3840,
	.status_reg = 0x3848,
	.clear_reg = 0x3880,
	.clear_val = 0x1,
};

static const struct qcom_cam_icc_irq_err sm8250_irq_errs[] = {
	CAMNOC_IRQ_ERR("ife_ubwc_stats encode", BIT(1), SM8250_IFE_UBWC_STATS, ENC, 1),
	CAMNOC_IRQ_ERR("ipe1_bps_rd decode", BIT(2), SM8250_IPE1_BPS_RD, DEC, 1),
	CAMNOC_IRQ_ERR("ipe0_rd decode", BIT(3), SM8250_IPE0_RD, DEC, 1),
	CAMNOC_IRQ_ERR("ipe_bps_wr encode", BIT(4), SM8250_IPE_BPS_WR, ENC, 1),
};

static const struct qcom_cam_icc_erl sm8250_err_log = {
	.base = 0x7000,
	.sbm_mask = BIT(0),
};

const struct qcom_cam_icc_data qcom_cam_icc_sm8250_data = {
	.rate_clk	= "camnoc_axi",
	.nodes		= sm8250_nodes,
	.num_nodes	= ARRAY_SIZE(sm8250_nodes),
	.num_ids	= SM8250_CAMNOC_NUM_NODES,
	.ahb_levels	= sm8250_ahb_levels,
	.num_ahb_levels	= ARRAY_SIZE(sm8250_ahb_levels),
	.ahb_id		= SLAVE_CAMNOC_AHB,
	.rail_pd_data	= &sm8250_rail_pd_data,
	.qos		= sm8250_qos,
	.num_qos	= ARRAY_SIZE(sm8250_qos),
	.sbm		= &sm8250_sbm,
	.irq_errs	= sm8250_irq_errs,
	.num_irq_errs	= ARRAY_SIZE(sm8250_irq_errs),
	.err_logger	= &sm8250_err_log,
};
