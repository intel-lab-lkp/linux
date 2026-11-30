/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __QCOM_CAM_ICC_H__
#define __QCOM_CAM_ICC_H__

#include <linux/types.h>

struct dev_pm_domain_attach_data;

#define QCOM_CAM_ICC_MAX_LINKS		1

#define QCOM_CAM_ICC_PRIORITYLUT_LOW	0x30
#define QCOM_CAM_ICC_PRIORITYLUT_HIGH	0x34
#define QCOM_CAM_ICC_URGENCY_LOW	0x38
#define QCOM_CAM_ICC_DANGERLUT_LOW	0x40
#define QCOM_CAM_ICC_SAFELUT_LOW	0x48
#define QCOM_CAM_ICC_MAINCTL_LOW	0x08
#define QCOM_CAM_ICC_SHAPING_LOW	0x20
#define QCOM_CAM_ICC_SHAPING_HIGH	0x24
#define QCOM_CAM_ICC_DECERRSTATUS_LOW	0x110
#define QCOM_CAM_ICC_DECERRCLR_LOW	0x118
#define QCOM_CAM_ICC_DECERREN_LOW	0x120
#define QCOM_CAM_ICC_ENCCTL_LOW		0x188
#define QCOM_CAM_ICC_ENCERRSTATUS_LOW	0x190
#define QCOM_CAM_ICC_ENCERRCLR_LOW	0x198
#define QCOM_CAM_ICC_ENCERREN_LOW	0x1a0

enum qcom_cam_icc_merge {
	QCOM_CAM_ICC_MERGE_SUM,
	QCOM_CAM_ICC_MERGE_SUM_INTERLEAVE,
};

struct qcom_cam_icc_node {
	const char *name;
	u16 id;
	u16 num_links;
	u16 links[QCOM_CAM_ICC_MAX_LINKS];
	enum qcom_cam_icc_merge merge;
	u8 width_factor;
	bool rate_node;
	const char *link_path;
};

struct qcom_cam_icc_ahb_level {
	u32 cfg_kbps;
	unsigned long slow_ahb_rate;
};

struct qcom_cam_icc_qos {
	u32 offset;
	u32 value;
};

struct qcom_cam_icc_sbm {
	u32 enable_reg;
	u32 status_reg;
	u32 clear_reg;
	u32 clear_val;
};

struct qcom_cam_icc_irq_err {
	const char *name;
	u32 sbm_mask;
	u32 base;
	u32 enable_off;
	u32 enable_val;
	u32 status_off;
	u32 clear_off;
};

struct qcom_cam_icc_erl {
	u32 base;
	u32 sbm_mask;
};

struct qcom_cam_icc_data {
	const char *rate_clk;
	const struct qcom_cam_icc_node *nodes;
	size_t num_nodes;
	size_t num_ids;
	const struct qcom_cam_icc_ahb_level *ahb_levels;
	size_t num_ahb_levels;
	u16 ahb_id;
	const struct dev_pm_domain_attach_data *rail_pd_data;
	const struct qcom_cam_icc_qos *qos;
	size_t num_qos;
	const struct qcom_cam_icc_sbm *sbm;
	const struct qcom_cam_icc_irq_err *irq_errs;
	size_t num_irq_errs;
	const struct qcom_cam_icc_erl *err_logger;
};

#define CAMNOC_PORT(_id, _name, _link)			\
	{						\
		.name = _name,				\
		.id = _id,				\
		.num_links = 1,				\
		.links = { _link },			\
		.merge = QCOM_CAM_ICC_MERGE_SUM,	\
		.width_factor = 1,			\
		.rate_node = true,			\
	}

#define CAMNOC_INTERNAL(_id, _name, _link, _merge)	\
	{						\
		.name = _name,				\
		.id = _id,				\
		.num_links = 1,				\
		.links = { _link },			\
		.merge = _merge,			\
		.width_factor = 1,			\
		.rate_node = true,			\
	}

#define CAMNOC_LINK_SLAVE(_id, _name, _link_path)	\
	{						\
		.name = _name,				\
		.id = _id,				\
		.link_path = _link_path,		\
	}

#define CAMNOC_QOS(_base, _reg, _value)				\
	{							\
		.offset = (_base) + QCOM_CAM_ICC_##_reg,	\
		.value = _value,				\
	}

#define CAMNOC_IRQ_ERR(_name, _mask, _base, _type, _enable_val)		\
	{								\
		.name = _name,						\
		.sbm_mask = _mask,					\
		.base = _base,						\
		.enable_off = QCOM_CAM_ICC_##_type##ERREN_LOW,		\
		.enable_val = _enable_val,				\
		.status_off = QCOM_CAM_ICC_##_type##ERRSTATUS_LOW,	\
		.clear_off = QCOM_CAM_ICC_##_type##ERRCLR_LOW,		\
	}

extern const struct qcom_cam_icc_data qcom_cam_icc_sa8775p_data;
extern const struct qcom_cam_icc_data qcom_cam_icc_sc7280_data;
extern const struct qcom_cam_icc_data qcom_cam_icc_sm8250_data;

#endif
