// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2022-2026 Realtek Semiconductor Corporation
 * Author: Cheng-Yu Lee <cylee12@realtek.com>
 */

#include <dt-bindings/clock/realtek,rtd1625-clk.h>
#include <linux/array_size.h>
#include <linux/bits.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include "clk-regmap-gate.h"
#include "clk-regmap-mux.h"
#include "clk-regmap-pll.h"
#include "clk-regmap-pll-mmc.h"

#define RTD1625_CRT_CLK_MAX	174

#define RTD1625_REG_PLL_ACPU1			0x10c
#define RTD1625_REG_PLL_ACPU2			0x110
#define RTD1625_REG_PLL_SSC_DIG_ACPU0		0x5c0
#define RTD1625_REG_PLL_SSC_DIG_ACPU1		0x5c4
#define RTD1625_REG_PLL_SSC_DIG_ACPU2		0x5c8
#define RTD1625_REG_PLL_SSC_DIG_ACPU_DBG2	0x5dc

#define RTD1625_REG_PLL_VE1_1			0x114
#define RTD1625_REG_PLL_VE1_2			0x118
#define RTD1625_REG_PLL_SSC_DIG_VE1_0		0x580
#define RTD1625_REG_PLL_SSC_DIG_VE1_1		0x584
#define RTD1625_REG_PLL_SSC_DIG_VE1_2		0x588
#define RTD1625_REG_PLL_SSC_DIG_VE1_DBG2	0x59c

#define RTD1625_REG_PLL_GPU1			0x1c0
#define RTD1625_REG_PLL_GPU2			0x1c4
#define RTD1625_REG_PLL_SSC_DIG_GPU0		0x5a0
#define RTD1625_REG_PLL_SSC_DIG_GPU1		0x5a4
#define RTD1625_REG_PLL_SSC_DIG_GPU2		0x5a8
#define RTD1625_REG_PLL_SSC_DIG_GPU_DBG2	0x5bc

#define RTD1625_REG_PLL_NPU1			0x1c8
#define RTD1625_REG_PLL_NPU2			0x1cc
#define RTD1625_REG_PLL_SSC_DIG_NPU0		0x800
#define RTD1625_REG_PLL_SSC_DIG_NPU1		0x804
#define RTD1625_REG_PLL_SSC_DIG_NPU2		0x808
#define RTD1625_REG_PLL_SSC_DIG_NPU_DBG2	0x81c

#define RTD1625_REG_PLL_VE2_1			0x1d0
#define RTD1625_REG_PLL_VE2_2			0x1d4
#define RTD1625_REG_PLL_SSC_DIG_VE2_0		0x5e0
#define RTD1625_REG_PLL_SSC_DIG_VE2_1		0x5e4
#define RTD1625_REG_PLL_SSC_DIG_VE2_2		0x5e8
#define RTD1625_REG_PLL_SSC_DIG_VE2_DBG2	0x5fc

#define RTD1625_REG_PLL_HIFI1			0x1d8
#define RTD1625_REG_PLL_HIFI2			0x1dc
#define RTD1625_REG_PLL_SSC_DIG_HIFI0		0x6e0
#define RTD1625_REG_PLL_SSC_DIG_HIFI1		0x6e4
#define RTD1625_REG_PLL_SSC_DIG_HIFI2		0x6e8
#define RTD1625_REG_PLL_SSC_DIG_HIFI_DBG2	0x6fc

#define RTD1625_REG_PLL_BUS1	0x524

#define RTD1625_REG_PLL_VODMA1	0x260

#define RTD1625_REG_PLL_SSC_DIG_DDSA1	0x564

#define RTD1625_REG_PLL_SSC_DIG_DCSB1	0x544

#define FREQ_NF_MASK     0x7ffff
#define FREQ_NF(_r, _nf) {.rate = _r, .val = (_nf),}

#define FREQ_MNO_MASK            (GENMASK(11, 4) | GENMASK(13, 12) | GENMASK(19, 17))
#define FREQ_MNO(_r, _m, _n, _o) { .rate = (_r), .val = ((_m) << 4) | \
				 ((_n) << 12) | ((_o) << 17), }

static const struct rtk_freq_table acpu_tbl[] = {
	FREQ_NF(513000000, 0x11000),
	FREQ_TABLE_END
};

static const struct rtk_freq_table ve_tbl[] = {
	FREQ_NF(553500000, 0x12800),
	FREQ_NF(661500000, 0x16800),
	FREQ_NF(688500000, 0x17800),
	FREQ_TABLE_END
};

static const struct rtk_freq_table bus_tbl[] = {
	FREQ_NF(513000000, 0x11000),
	FREQ_NF(540000000, 0x12000),
	FREQ_NF(553500000, 0x12800),
	FREQ_TABLE_END
};

static const struct rtk_freq_table ddsa_tbl[] = {
	FREQ_NF(432000000, 0xe000),
	FREQ_TABLE_END
};

static const struct rtk_freq_table gpu_tbl[] = {
	FREQ_NF(405000000, 0xd000),
	FREQ_NF(540000000, 0x12000),
	FREQ_NF(661500000, 0x16800),
	FREQ_NF(729000000, 0x19000),
	FREQ_NF(810000000, 0x1c000),
	FREQ_NF(850500000, 0x1d800),
	FREQ_TABLE_END
};

static const struct rtk_freq_table hifi_tbl[] = {
	FREQ_NF(756000000, 0x1a000),
	FREQ_NF(810000000, 0x1c000),
	FREQ_TABLE_END
};

static const struct rtk_freq_table npu_tbl[] = {
	FREQ_NF(661500000, 0x16800),
	FREQ_NF(729000000, 0x19000),
	FREQ_NF(810000000, 0x1c000),
	FREQ_TABLE_END
};

static const struct reg_sequence pll_acpu_seq_power_on[] = {
	{RTD1625_REG_PLL_ACPU2,         0x5},
	{RTD1625_REG_PLL_ACPU2,         0x7},
	{RTD1625_REG_PLL_ACPU1,         0x54000},
	{RTD1625_REG_PLL_SSC_DIG_ACPU2, 0x1e1f8e},
	{RTD1625_REG_PLL_SSC_DIG_ACPU0, 0x4},
	{RTD1625_REG_PLL_SSC_DIG_ACPU0, 0x5},
};

static const struct reg_sequence pll_acpu_seq_post_power_on[] = {
	{RTD1625_REG_PLL_ACPU2,         0x3},
};

static const struct reg_sequence pll_acpu_seq_power_off[] = {
	{RTD1625_REG_PLL_ACPU2,         0x4},
};

static const struct reg_sequence pll_acpu_seq_pre_set_freq[] = {
	{RTD1625_REG_PLL_SSC_DIG_ACPU0, 0x4},
};

static const struct reg_sequence pll_acpu_seq_post_set_freq[] = {
	{RTD1625_REG_PLL_SSC_DIG_ACPU0, 0x5},
};

static struct rtk_clk_regmap_pll pll_acpu = {
	.clkr.hw.init          = CLK_HW_INIT_FW_NAME("pll_acpu", "osc27m", &rtk_clk_pll_ops, 0),
	.seq_power_on          = pll_acpu_seq_power_on,
	.num_seq_power_on      = ARRAY_SIZE(pll_acpu_seq_power_on),
	.seq_post_power_on     = pll_acpu_seq_post_power_on,
	.num_seq_post_power_on = ARRAY_SIZE(pll_acpu_seq_post_power_on),
	.power_on_delay_us     = 200,
	.seq_power_off         = pll_acpu_seq_power_off,
	.num_seq_power_off     = ARRAY_SIZE(pll_acpu_seq_power_off),
	.seq_pre_set_freq      = pll_acpu_seq_pre_set_freq,
	.num_seq_pre_set_freq  = ARRAY_SIZE(pll_acpu_seq_pre_set_freq),
	.seq_post_set_freq     = pll_acpu_seq_post_set_freq,
	.num_seq_post_set_freq = ARRAY_SIZE(pll_acpu_seq_post_set_freq),
	.freq_reg              = RTD1625_REG_PLL_SSC_DIG_ACPU1,
	.freq_tbl              = acpu_tbl,
	.freq_mask             = FREQ_NF_MASK,
	.freq_ready_reg        = RTD1625_REG_PLL_SSC_DIG_ACPU_DBG2,
	.freq_ready_mask       = BIT(20),
	.freq_ready_val        = BIT(20),
	.power_reg             = RTD1625_REG_PLL_ACPU2,
	.power_mask            = 0x7,
	.power_val_on          = 0x3,
	.expected_parent_rate  = 27000000,
};

static const struct reg_sequence pll_ve1_seq_power_on[] = {
	{RTD1625_REG_PLL_VE1_2,         0x5},
	{RTD1625_REG_PLL_VE1_2,         0x7},
	{RTD1625_REG_PLL_VE1_1,         0x54000},
	{RTD1625_REG_PLL_SSC_DIG_VE1_0, 0x4},
	{RTD1625_REG_PLL_SSC_DIG_VE1_0, 0x5},
};

static const struct reg_sequence pll_ve1_seq_post_power_on[] = {
	{RTD1625_REG_PLL_VE1_2,         0x3},
};

static const struct reg_sequence pll_ve1_seq_power_off[] = {
	{RTD1625_REG_PLL_VE1_2,         0x4},
};

static const struct reg_sequence pll_ve1_seq_pre_set_freq[] = {
	{RTD1625_REG_PLL_SSC_DIG_VE1_0, 0x4},
};

static const struct reg_sequence pll_ve1_seq_post_set_freq[] = {
	{RTD1625_REG_PLL_SSC_DIG_VE1_0, 0x5},
};

static struct rtk_clk_regmap_pll pll_ve1 = {
	.clkr.hw.init          = CLK_HW_INIT_FW_NAME("pll_ve1", "osc27m", &rtk_clk_pll_ops, 0),
	.seq_power_on          = pll_ve1_seq_power_on,
	.num_seq_power_on      = ARRAY_SIZE(pll_ve1_seq_power_on),
	.seq_post_power_on     = pll_ve1_seq_post_power_on,
	.num_seq_post_power_on = ARRAY_SIZE(pll_ve1_seq_post_power_on),
	.power_on_delay_us     = 200,
	.seq_power_off         = pll_ve1_seq_power_off,
	.num_seq_power_off     = ARRAY_SIZE(pll_ve1_seq_power_off),
	.seq_pre_set_freq      = pll_ve1_seq_pre_set_freq,
	.num_seq_pre_set_freq  = ARRAY_SIZE(pll_ve1_seq_pre_set_freq),
	.seq_post_set_freq     = pll_ve1_seq_post_set_freq,
	.num_seq_post_set_freq = ARRAY_SIZE(pll_ve1_seq_post_set_freq),
	.freq_reg              = RTD1625_REG_PLL_SSC_DIG_VE1_1,
	.freq_tbl              = ve_tbl,
	.freq_mask             = FREQ_NF_MASK,
	.freq_ready_reg        = RTD1625_REG_PLL_SSC_DIG_VE1_DBG2,
	.freq_ready_mask       = BIT(20),
	.freq_ready_val        = BIT(20),
	.power_reg             = RTD1625_REG_PLL_VE1_2,
	.power_mask            = 0x7,
	.power_val_on          = 0x3,
	.expected_parent_rate  = 27000000,
};

static struct rtk_clk_regmap_pll pll_ddsa = {
	.clkr.hw.init = CLK_HW_INIT_FW_NAME("pll_ddsa", "osc27m", &rtk_clk_pll_ro_ops, 0),
	.freq_reg     = RTD1625_REG_PLL_SSC_DIG_DDSA1,
	.freq_tbl     = ddsa_tbl,
	.freq_mask    = FREQ_NF_MASK,
};

static CLK_FIXED_FACTOR_HW(clk_ddsa_div4, "clk_ddsa_div4",
			   &__rtk_clk_regmap_pll_hw(&pll_ddsa), 4, 1, 0);

static struct rtk_clk_regmap_pll pll_bus = {
	.clkr.hw.init = CLK_HW_INIT_FW_NAME("pll_bus", "osc27m", &rtk_clk_pll_ro_ops, 0),
	.freq_reg     = RTD1625_REG_PLL_BUS1,
	.freq_tbl     = bus_tbl,
	.freq_mask    = FREQ_NF_MASK,
};

static CLK_FIXED_FACTOR_HW(clk_sys, "clk_sys", &__rtk_clk_regmap_pll_hw(&pll_bus), 2, 1, 0);

static struct rtk_clk_regmap_pll pll_dcsb = {
	.clkr.hw.init = CLK_HW_INIT_FW_NAME("pll_dcsb", "osc27m", &rtk_clk_pll_ro_ops, 0),
	.freq_reg     = RTD1625_REG_PLL_SSC_DIG_DCSB1,
	.freq_tbl     = bus_tbl,
	.freq_mask    = FREQ_NF_MASK,
};

static CLK_FIXED_FACTOR_HW(clk_sysh, "clk_sysh", &__rtk_clk_regmap_pll_hw(&pll_dcsb), 1, 1, 0);

/* PLL VODMA: read-only, frequency is set by boot code; M/N/O from register */
static const struct rtk_freq_table pll_vodma_tbl[] = {
	FREQ_MNO(607500000, 0x29, 0x1, 0x0),	/* adjustment */
	FREQ_MNO(634500000, 0x2b, 0x1, 0x0),	/* default target */
	FREQ_TABLE_END
};

static struct rtk_clk_regmap_pll pll_vodma = {
	.clkr.hw.init = CLK_HW_INIT_FW_NAME("pll_vodma", "osc27m", &rtk_clk_pll_ro_ops, 0),
	.freq_reg     = RTD1625_REG_PLL_VODMA1,
	.freq_tbl     = pll_vodma_tbl,
	.freq_mask    = FREQ_MNO_MASK,
};

static const struct reg_sequence pll_gpu_seq_power_on[] = {
	{RTD1625_REG_PLL_GPU2,         0x5},
	{RTD1625_REG_PLL_GPU2,         0x7},
	{RTD1625_REG_PLL_GPU1,         0x54000},
	{RTD1625_REG_PLL_SSC_DIG_GPU0, 0x4},
	{RTD1625_REG_PLL_SSC_DIG_GPU0, 0x5},
};

static const struct reg_sequence pll_gpu_seq_post_power_on[] = {
	{RTD1625_REG_PLL_GPU2,         0x3},
};

static const struct reg_sequence pll_gpu_seq_power_off[] = {
	{RTD1625_REG_PLL_GPU2,         0x4},
};

static const struct reg_sequence pll_gpu_seq_pre_set_freq[] = {
	{RTD1625_REG_PLL_SSC_DIG_GPU0, 0x4},
};

static const struct reg_sequence pll_gpu_seq_post_set_freq[] = {
	{RTD1625_REG_PLL_SSC_DIG_GPU0, 0x5},
};

static struct rtk_clk_regmap_pll pll_gpu = {
	.clkr.hw.init          = CLK_HW_INIT_FW_NAME("pll_gpu", "osc27m", &rtk_clk_pll_ops, 0),
	.seq_power_on          = pll_gpu_seq_power_on,
	.num_seq_power_on      = ARRAY_SIZE(pll_gpu_seq_power_on),
	.seq_post_power_on     = pll_gpu_seq_post_power_on,
	.num_seq_post_power_on = ARRAY_SIZE(pll_gpu_seq_post_power_on),
	.power_on_delay_us     = 200,
	.seq_power_off         = pll_gpu_seq_power_off,
	.num_seq_power_off     = ARRAY_SIZE(pll_gpu_seq_power_off),
	.seq_pre_set_freq      = pll_gpu_seq_pre_set_freq,
	.num_seq_pre_set_freq  = ARRAY_SIZE(pll_gpu_seq_pre_set_freq),
	.seq_post_set_freq     = pll_gpu_seq_post_set_freq,
	.num_seq_post_set_freq = ARRAY_SIZE(pll_gpu_seq_post_set_freq),
	.freq_reg              = RTD1625_REG_PLL_SSC_DIG_GPU1,
	.freq_tbl              = gpu_tbl,
	.freq_mask             = FREQ_NF_MASK,
	.freq_ready_reg        = RTD1625_REG_PLL_SSC_DIG_GPU_DBG2,
	.freq_ready_mask       = BIT(20),
	.freq_ready_val        = BIT(20),
	.power_reg             = RTD1625_REG_PLL_GPU2,
	.power_mask            = 0x7,
	.power_val_on          = 0x3,
	.expected_parent_rate  = 27000000,
};

static const struct reg_sequence pll_npu_seq_power_on[] = {
	{RTD1625_REG_PLL_NPU2,         0x5},
	{RTD1625_REG_PLL_NPU2,         0x7},
	{RTD1625_REG_PLL_NPU1,         0x54000},
	{RTD1625_REG_PLL_SSC_DIG_NPU0, 0x4},
	{RTD1625_REG_PLL_SSC_DIG_NPU0, 0x5},
};

static const struct reg_sequence pll_npu_seq_post_power_on[] = {
	{RTD1625_REG_PLL_NPU2,         0x3},
};

static const struct reg_sequence pll_npu_seq_power_off[] = {
	{RTD1625_REG_PLL_NPU2,         0x4},
	{RTD1625_REG_PLL_NPU1,         0x54010},
};

static const struct reg_sequence pll_npu_seq_pre_set_freq[] = {
	{RTD1625_REG_PLL_SSC_DIG_NPU0, 0x4},
};

static const struct reg_sequence pll_npu_seq_post_set_freq[] = {
	{RTD1625_REG_PLL_SSC_DIG_NPU0, 0x5},
};

static struct rtk_clk_regmap_pll pll_npu = {
	.clkr.hw.init          = CLK_HW_INIT_FW_NAME("pll_npu", "osc27m", &rtk_clk_pll_ops, 0),
	.seq_power_on          = pll_npu_seq_power_on,
	.num_seq_power_on      = ARRAY_SIZE(pll_npu_seq_power_on),
	.seq_post_power_on     = pll_npu_seq_post_power_on,
	.num_seq_post_power_on = ARRAY_SIZE(pll_npu_seq_post_power_on),
	.power_on_delay_us     = 200,
	.seq_power_off         = pll_npu_seq_power_off,
	.num_seq_power_off     = ARRAY_SIZE(pll_npu_seq_power_off),
	.seq_pre_set_freq      = pll_npu_seq_pre_set_freq,
	.num_seq_pre_set_freq  = ARRAY_SIZE(pll_npu_seq_pre_set_freq),
	.seq_post_set_freq     = pll_npu_seq_post_set_freq,
	.num_seq_post_set_freq = ARRAY_SIZE(pll_npu_seq_post_set_freq),
	.freq_reg              = RTD1625_REG_PLL_SSC_DIG_NPU1,
	.freq_tbl              = npu_tbl,
	.freq_mask             = FREQ_NF_MASK,
	.freq_ready_reg        = RTD1625_REG_PLL_SSC_DIG_NPU_DBG2,
	.freq_ready_mask       = BIT(20),
	.freq_ready_val        = BIT(20),
	.power_reg             = RTD1625_REG_PLL_NPU2,
	.power_mask            = 0x7,
	.power_val_on          = 0x3,
	.expected_parent_rate  = 27000000,
};

static CLK_FIXED_FACTOR_HW(clk_npu, "clk_npu", &__rtk_clk_regmap_pll_hw(&pll_npu), 1, 1,
			   CLK_SET_RATE_PARENT);
static CLK_FIXED_FACTOR_HW(clk_npu_mipi_csi, "clk_npu_mipi_csi",
			   &__rtk_clk_regmap_pll_hw(&pll_npu), 1, 1, CLK_SET_RATE_PARENT);

static const struct reg_sequence pll_ve2_seq_power_on[] = {
	{RTD1625_REG_PLL_VE2_2,         0x5},
	{RTD1625_REG_PLL_VE2_2,         0x7},
	{RTD1625_REG_PLL_VE2_1,         0x54000},
	{RTD1625_REG_PLL_SSC_DIG_VE2_0, 0x4},
	{RTD1625_REG_PLL_SSC_DIG_VE2_0, 0x5},
};

static const struct reg_sequence pll_ve2_seq_post_power_on[] = {
	{RTD1625_REG_PLL_VE2_2,         0x3},
};

static const struct reg_sequence pll_ve2_seq_power_off[] = {
	{RTD1625_REG_PLL_VE2_2,         0x4},
};

static const struct reg_sequence pll_ve2_seq_pre_set_freq[] = {
	{RTD1625_REG_PLL_SSC_DIG_VE2_0, 0x4},
};

static const struct reg_sequence pll_ve2_seq_post_set_freq[] = {
	{RTD1625_REG_PLL_SSC_DIG_VE2_0, 0x5},
};

static struct rtk_clk_regmap_pll pll_ve2 = {
	.clkr.hw.init          = CLK_HW_INIT_FW_NAME("pll_ve2", "osc27m", &rtk_clk_pll_ops, 0),
	.seq_power_on          = pll_ve2_seq_power_on,
	.num_seq_power_on      = ARRAY_SIZE(pll_ve2_seq_power_on),
	.seq_post_power_on     = pll_ve2_seq_post_power_on,
	.num_seq_post_power_on = ARRAY_SIZE(pll_ve2_seq_post_power_on),
	.power_on_delay_us     = 200,
	.seq_power_off         = pll_ve2_seq_power_off,
	.num_seq_power_off     = ARRAY_SIZE(pll_ve2_seq_power_off),
	.seq_pre_set_freq      = pll_ve2_seq_pre_set_freq,
	.num_seq_pre_set_freq  = ARRAY_SIZE(pll_ve2_seq_pre_set_freq),
	.seq_post_set_freq     = pll_ve2_seq_post_set_freq,
	.num_seq_post_set_freq = ARRAY_SIZE(pll_ve2_seq_post_set_freq),
	.freq_reg              = RTD1625_REG_PLL_SSC_DIG_VE2_1,
	.freq_tbl              = ve_tbl,
	.freq_mask             = FREQ_NF_MASK,
	.freq_ready_reg        = RTD1625_REG_PLL_SSC_DIG_VE2_DBG2,
	.freq_ready_mask       = BIT(20),
	.freq_ready_val        = BIT(20),
	.power_reg             = RTD1625_REG_PLL_VE2_2,
	.power_mask            = 0x7,
	.power_val_on          = 0x3,
	.expected_parent_rate  = 27000000,
};

static const struct reg_sequence pll_hifi_seq_power_on[] = {
	{RTD1625_REG_PLL_HIFI2,         0x5},
	{RTD1625_REG_PLL_HIFI2,         0x7},
	{RTD1625_REG_PLL_HIFI1,         0x54000},
	{RTD1625_REG_PLL_SSC_DIG_HIFI0, 0x4},
	{RTD1625_REG_PLL_SSC_DIG_HIFI0, 0x5},
};

static const struct reg_sequence pll_hifi_seq_post_power_on[] = {
	{RTD1625_REG_PLL_HIFI2,         0x3},
};

static const struct reg_sequence pll_hifi_seq_power_off[] = {
	{RTD1625_REG_PLL_HIFI2,         0x4},
};

static const struct reg_sequence pll_hifi_seq_pre_set_freq[] = {
	{RTD1625_REG_PLL_SSC_DIG_HIFI0, 0x4},
};

static const struct reg_sequence pll_hifi_seq_post_set_freq[] = {
	{RTD1625_REG_PLL_SSC_DIG_HIFI0, 0x5},
};

static struct rtk_clk_regmap_pll pll_hifi = {
	.clkr.hw.init          = CLK_HW_INIT_FW_NAME("pll_hifi", "osc27m", &rtk_clk_pll_ops, 0),
	.seq_power_on          = pll_hifi_seq_power_on,
	.num_seq_power_on      = ARRAY_SIZE(pll_hifi_seq_power_on),
	.seq_post_power_on     = pll_hifi_seq_post_power_on,
	.num_seq_post_power_on = ARRAY_SIZE(pll_hifi_seq_post_power_on),
	.power_on_delay_us     = 200,
	.seq_power_off         = pll_hifi_seq_power_off,
	.num_seq_power_off     = ARRAY_SIZE(pll_hifi_seq_power_off),
	.seq_pre_set_freq      = pll_hifi_seq_pre_set_freq,
	.num_seq_pre_set_freq  = ARRAY_SIZE(pll_hifi_seq_pre_set_freq),
	.seq_post_set_freq     = pll_hifi_seq_post_set_freq,
	.num_seq_post_set_freq = ARRAY_SIZE(pll_hifi_seq_post_set_freq),
	.freq_reg              = RTD1625_REG_PLL_SSC_DIG_HIFI1,
	.freq_tbl              = hifi_tbl,
	.freq_mask             = FREQ_NF_MASK,
	.freq_ready_reg        = RTD1625_REG_PLL_SSC_DIG_HIFI_DBG2,
	.freq_ready_mask       = BIT(20),
	.freq_ready_val        = BIT(20),
	.power_reg             = RTD1625_REG_PLL_HIFI2,
	.power_mask            = 0x7,
	.power_val_on          = 0x3,
	.expected_parent_rate  = 27000000,
};

static CLK_FIXED_FACTOR_FW_NAME(pll_emmc_ref, "pll_emmc_ref", "osc27m", 1, 1, 0);

static struct rtk_clk_regmap_pll_mmc pll_emmc = {
	.pll_ofs        = 0x1f0,
	.ssc_dig_ofs    = 0x6b0,
	.clkr.hw.init   = CLK_HW_INIT_HW("pll_emmc", &pll_emmc_ref.hw, &rtk_clk_pll_mmc_ops, 0),
};

static struct rtk_clk_pll_mmc_phase pll_emmc_vp0 = {
	.clkr.hw.init = CLK_HW_INIT_HW("pll_emmc_vp0",
				       &__rtk_clk_regmap_pll_mmc_phase_hw(&pll_emmc),
				       &rtk_clk_pll_mmc_phase_ops, 0),
	.pll_mmc = &pll_emmc,
	.phsel_mask = GENMASK(7, 3),
};

static struct rtk_clk_pll_mmc_phase pll_emmc_vp1 = {
	.clkr.hw.init = CLK_HW_INIT_HW("pll_emmc_vp1",
				       &__rtk_clk_regmap_pll_mmc_phase_hw(&pll_emmc),
				       &rtk_clk_pll_mmc_phase_ops, 0),
	.pll_mmc = &pll_emmc,
	.phsel_mask = GENMASK(12, 8),
};

static const struct clk_hw *clk_gpu_parents[] = { &__rtk_clk_regmap_pll_hw(&pll_gpu), &clk_sys.hw };
static RTK_CLK_REGMAP_MUX_HW(clk_gpu, clk_gpu_parents,
			     CLK_SET_RATE_PARENT | CLK_SET_RATE_NO_REPARENT, 0x28, 12, 0x1);
static const struct clk_hw *clk_ve_parents[] = { &__rtk_clk_regmap_pll_hw(&pll_vodma), &clk_sysh.hw,
						&__rtk_clk_regmap_pll_hw(&pll_ve1),
						&__rtk_clk_regmap_pll_hw(&pll_ve2) };
static RTK_CLK_REGMAP_MUX_HW(clk_ve1, clk_ve_parents,
			     CLK_SET_RATE_PARENT | CLK_SET_RATE_NO_REPARENT, 0x4c, 0, 0x3);
static RTK_CLK_REGMAP_MUX_HW(clk_ve2, clk_ve_parents,
			     CLK_SET_RATE_PARENT | CLK_SET_RATE_NO_REPARENT, 0x4c, 3, 0x3);
static RTK_CLK_REGMAP_MUX_HW(clk_ve4, clk_ve_parents,
			     CLK_SET_RATE_PARENT | CLK_SET_RATE_NO_REPARENT, 0x4c, 6, 0x3);

/*
 * The gates marked CLK_IS_CRITICAL below are enabled by the boot code and
 * none of them has a consumer in Linux: the drivers for the blocks they feed
 * are not upstream yet. Without the flag clk_disable_unused() would consider
 * them unused and gate them at boot, which is not known to be safe for these
 * blocks.
 */
/* Parent of the misc gates of this driver and of the ISO controller. */
static RTK_CLK_REGMAP_GATE_HW(clk_en_misc, &clk_sys.hw, CLK_IS_CRITICAL, 0x50, 0, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_pcie0, &clk_sys.hw, 0, 0x50, 2, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_gspi, &clk_sys.hw, 0, 0x50, 6, 1);
/* Shared gate of the ISO-domain peripherals. */
static RTK_CLK_REGMAP_GATE_HW(clk_en_iso_misc, &clk_sys.hw, CLK_IS_CRITICAL, 0x50, 10, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_sds, &clk_sys.hw, 0, 0x50, 12, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_hdmi, &clk_sys.hw, 0, 0x50, 14, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_gpu, &__rtk_clk_regmap_mux_hw(&clk_gpu),
			      CLK_SET_RATE_PARENT, 0x50, 18, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_ve1, &__rtk_clk_regmap_mux_hw(&clk_ve1),
			      CLK_SET_RATE_PARENT, 0x50, 20, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_ve2, &__rtk_clk_regmap_mux_hw(&clk_ve2),
			      CLK_SET_RATE_PARENT, 0x50, 22, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_md, &clk_sys.hw, 0, 0x54, 4, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_tp, &clk_sys.hw, 0, 0x54, 6, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_rcic, &clk_sys.hw, 0, 0x54, 8, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_nf, &clk_sys.hw, 0, 0x54, 10, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_emmc, &clk_sys.hw, 0, 0x54, 12, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_sd, &clk_sys.hw, 0, 0x54, 14, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_sdio_ip, &clk_sys.hw, 0, 0x54, 16, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_mipi_csi, &clk_sysh.hw, 0, 0x54, 18, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_emmc_ip, &__rtk_clk_regmap_pll_mmc_hw(&pll_emmc),
			      CLK_SET_RATE_PARENT,
			      0x54, 20, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_sdio, &clk_sys.hw, 0, 0x54, 22, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_sd_ip, &clk_sys.hw, 0, 0x54, 24, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_tpb, &clk_sys.hw, 0, 0x54, 28, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_misc_sc1, &__rtk_clk_regmap_gate_hw(&clk_en_misc),
			      0, 0x54, 30, 1);
static RTK_CLK_REGMAP_GATE_FW_NAME(clk_en_misc_i2c_3, "osc27m", 0, 0x58, 0, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_jpeg, &clk_sysh.hw, 0, 0x58, 4, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_acpu, &__rtk_clk_regmap_pll_hw(&pll_acpu),
			      CLK_SET_RATE_PARENT, 0x58, 6, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_misc_sc0, &__rtk_clk_regmap_gate_hw(&clk_en_misc),
			      0, 0x58, 10, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_hdmirx, &clk_sys.hw, 0, 0x58, 26, 1);
/* Hardware security engine gate; no kernel driver. */
static RTK_CLK_REGMAP_GATE_HW(clk_en_hse, &clk_sysh.hw, CLK_IS_CRITICAL, 0x58, 28, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_fan, &clk_sys.hw, 0, 0x5c, 2, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_sata_wrap_sys, &clk_sys.hw, 0, 0x5c, 8, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_sata_wrap_sysh, &clk_sysh.hw, 0, 0x5c, 10, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_sata_mac_sysh, &clk_sysh.hw, 0, 0x5c, 12, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_r2rdsc, &clk_sys.hw, 0, 0x5c, 14, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_pcie1, &clk_sys.hw, 0, 0x5c, 18, 1);
static RTK_CLK_REGMAP_GATE_FW_NAME(clk_en_misc_i2c_4, "osc27m", 0, 0x5c, 20, 1);
static RTK_CLK_REGMAP_GATE_FW_NAME(clk_en_misc_i2c_5, "osc27m", 0, 0x5c, 22, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_tsio, &clk_sys.hw, 0, 0x5c, 24, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_ve4, &__rtk_clk_regmap_mux_hw(&clk_ve4),
			      CLK_SET_RATE_PARENT, 0x5c, 26, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_edp, &clk_sys.hw, 0, 0x5c, 28, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_tsio_trx, &clk_sys.hw, 0, 0x5c, 30, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_pcie2, &clk_sys.hw, 0, 0x8c, 0, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_earc, &clk_sys.hw, 0, 0x8c, 4, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_lite, &clk_sys.hw, 0, 0x8c, 6, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_mipi_dsi, &clk_sys.hw, 0, 0x8c, 8, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_npupp, &clk_sys.hw, 0, 0x8c, 10, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_npu, &clk_npu.hw, 0, 0x8c, 12, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_aucpu0, &__rtk_clk_regmap_pll_hw(&pll_hifi),
			      0, 0x8c, 14, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_aucpu1, &__rtk_clk_regmap_pll_hw(&pll_hifi),
			      0, 0x8c, 16, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_nsram, &clk_sys.hw, 0, 0x8c, 18, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_hdmitop, &clk_sys.hw, 0, 0x8c, 20, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_aucpu_iso_npu, &__rtk_clk_regmap_pll_hw(&pll_hifi),
			      0, 0x8c, 24, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_keyladder, &clk_sys.hw, 0, 0x8c, 26, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_ifcp_klm, &clk_sys.hw, 0, 0x8c, 28, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_ifcp, &clk_sys.hw, 0, 0x8c, 30, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_mdl_genpw, &clk_sys.hw, 0, 0xb0, 0, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_mdl_chip, &clk_sys.hw, 0, 0xb0, 2, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_mdl_ip, &clk_sys.hw, 0, 0xb0, 4, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_mdlm2m, &clk_sys.hw, 0, 0xb0, 6, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_mdl_xtal, &clk_sys.hw, 0, 0xb0, 8, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_test_mux, &clk_sys.hw, 0, 0xb0, 10, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_dla, &clk_sysh.hw, 0, 0xb0, 12, 1);
/* TransPort control word gate; no kernel driver. */
static RTK_CLK_REGMAP_GATE_HW(clk_en_tpcw, &clk_sys.hw, CLK_IS_CRITICAL, 0xb0, 16, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_gpu_ts_src, &clk_sys.hw, 0, 0xb0, 18, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_vi, &clk_sysh.hw, 0, 0xb0, 22, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_lvds1, &clk_sys.hw, 0, 0xb0, 24, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_lvds2, &clk_sys.hw, 0, 0xb0, 26, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_aucpu, &__rtk_clk_regmap_pll_hw(&pll_hifi),
			      0, 0xb0, 28, 1);
/* UR block gate; no kernel driver. */
static RTK_CLK_REGMAP_GATE_HW(clk_en_ur_top, &clk_sys.hw, CLK_IS_CRITICAL, 0x884, 18, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_ur1, &__rtk_clk_regmap_gate_hw(&clk_en_ur_top),
			      0, 0x884, 0, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_ur2, &__rtk_clk_regmap_gate_hw(&clk_en_ur_top),
			      0, 0x884, 2, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_ur3, &__rtk_clk_regmap_gate_hw(&clk_en_ur_top),
			      0, 0x884, 4, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_ur4, &__rtk_clk_regmap_gate_hw(&clk_en_ur_top),
			      0, 0x884, 6, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_ur5, &__rtk_clk_regmap_gate_hw(&clk_en_ur_top),
			      0, 0x884, 8, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_ur6, &__rtk_clk_regmap_gate_hw(&clk_en_ur_top),
			      0, 0x884, 10, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_ur7, &__rtk_clk_regmap_gate_hw(&clk_en_ur_top),
			      0, 0x884, 12, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_ur8, &__rtk_clk_regmap_gate_hw(&clk_en_ur_top),
			      0, 0x884, 14, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_ur9, &__rtk_clk_regmap_gate_hw(&clk_en_ur_top),
			      0, 0x884, 16, 1);
static RTK_CLK_REGMAP_GATE_FW_NAME(clk_en_misc_i2c_7, "osc27m", 0, 0x884, 28, 1);
static RTK_CLK_REGMAP_GATE_FW_NAME(clk_en_misc_i2c_6, "osc27m", 0, 0x884, 30, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_spi0, &clk_sys.hw, 0, 0x894, 0, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_spi1, &clk_sys.hw, 0, 0x894, 2, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_spi2, &clk_sys.hw, 0, 0x894, 4, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_lsadc0, &clk_sys.hw, 0, 0x894, 16, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_lsadc1, &clk_sys.hw, 0, 0x894, 18, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_isomis_dma, &clk_sys.hw, 0, 0x894, 20, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_dptx, &clk_sys.hw, 0, 0x894, 24, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_npu_mipi_csi, &clk_npu_mipi_csi.hw, 0, 0x894, 26, 1);
static RTK_CLK_REGMAP_GATE_HW(clk_en_edptx, &clk_sys.hw, 0, 0x894, 28, 1);

static struct rtk_clk_regmap *rtd1625_crt_regmap_clks[] = {
	&clk_en_misc.clkr,
	&clk_en_pcie0.clkr,
	&clk_en_gspi.clkr,
	&clk_en_iso_misc.clkr,
	&clk_en_sds.clkr,
	&clk_en_hdmi.clkr,
	&clk_en_gpu.clkr,
	&clk_en_ve1.clkr,
	&clk_en_ve2.clkr,
	&clk_en_md.clkr,
	&clk_en_tp.clkr,
	&clk_en_rcic.clkr,
	&clk_en_nf.clkr,
	&clk_en_emmc.clkr,
	&pll_emmc_vp0.clkr,
	&pll_emmc_vp1.clkr,
	&clk_en_sd.clkr,
	&clk_en_sdio_ip.clkr,
	&clk_en_mipi_csi.clkr,
	&clk_en_emmc_ip.clkr,
	&clk_en_sdio.clkr,
	&clk_en_sd_ip.clkr,
	&clk_en_tpb.clkr,
	&clk_en_misc_sc1.clkr,
	&clk_en_misc_i2c_3.clkr,
	&clk_en_jpeg.clkr,
	&clk_en_acpu.clkr,
	&clk_en_misc_sc0.clkr,
	&clk_en_hdmirx.clkr,
	&clk_en_hse.clkr,
	&clk_en_fan.clkr,
	&clk_en_sata_wrap_sys.clkr,
	&clk_en_sata_wrap_sysh.clkr,
	&clk_en_sata_mac_sysh.clkr,
	&clk_en_r2rdsc.clkr,
	&clk_en_pcie1.clkr,
	&clk_en_misc_i2c_4.clkr,
	&clk_en_misc_i2c_5.clkr,
	&clk_en_tsio.clkr,
	&clk_en_ve4.clkr,
	&clk_en_edp.clkr,
	&clk_en_tsio_trx.clkr,
	&clk_en_pcie2.clkr,
	&clk_en_earc.clkr,
	&clk_en_lite.clkr,
	&clk_en_mipi_dsi.clkr,
	&clk_en_npupp.clkr,
	&clk_en_npu.clkr,
	&clk_en_aucpu0.clkr,
	&clk_en_aucpu1.clkr,
	&clk_en_nsram.clkr,
	&clk_en_hdmitop.clkr,
	&clk_en_aucpu_iso_npu.clkr,
	&clk_en_keyladder.clkr,
	&clk_en_ifcp_klm.clkr,
	&clk_en_ifcp.clkr,
	&clk_en_mdl_genpw.clkr,
	&clk_en_mdl_chip.clkr,
	&clk_en_mdl_ip.clkr,
	&clk_en_mdlm2m.clkr,
	&clk_en_mdl_xtal.clkr,
	&clk_en_test_mux.clkr,
	&clk_en_dla.clkr,
	&clk_en_tpcw.clkr,
	&clk_en_gpu_ts_src.clkr,
	&clk_en_vi.clkr,
	&clk_en_lvds1.clkr,
	&clk_en_lvds2.clkr,
	&clk_en_aucpu.clkr,
	&clk_en_ur1.clkr,
	&clk_en_ur2.clkr,
	&clk_en_ur3.clkr,
	&clk_en_ur4.clkr,
	&clk_en_ur5.clkr,
	&clk_en_ur6.clkr,
	&clk_en_ur7.clkr,
	&clk_en_ur8.clkr,
	&clk_en_ur9.clkr,
	&clk_en_ur_top.clkr,
	&clk_en_misc_i2c_7.clkr,
	&clk_en_misc_i2c_6.clkr,
	&clk_en_spi0.clkr,
	&clk_en_spi1.clkr,
	&clk_en_spi2.clkr,
	&clk_en_lsadc0.clkr,
	&clk_en_lsadc1.clkr,
	&clk_en_isomis_dma.clkr,
	&clk_en_dptx.clkr,
	&clk_en_npu_mipi_csi.clkr,
	&clk_en_edptx.clkr,
	&clk_gpu.clkr,
	&clk_ve1.clkr,
	&clk_ve2.clkr,
	&clk_ve4.clkr,
	&pll_ve1.clkr,
	&pll_ddsa.clkr,
	&pll_bus.clkr,
	&pll_dcsb.clkr,
	&pll_gpu.clkr,
	&pll_npu.clkr,
	&pll_ve2.clkr,
	&pll_hifi.clkr,
	&pll_emmc.clkr,
	&pll_vodma.clkr,
	&pll_acpu.clkr,
};

static struct clk_hw_onecell_data rtd1625_crt_hw_data = {
	.num = RTD1625_CRT_CLK_MAX,
	.hws = {
		[RTD1625_CRT_CLK_EN_MISC]       = &__rtk_clk_regmap_gate_hw(&clk_en_misc),
		[RTD1625_CRT_CLK_EN_PCIE0]      = &__rtk_clk_regmap_gate_hw(&clk_en_pcie0),
		[RTD1625_CRT_CLK_EN_GSPI]       = &__rtk_clk_regmap_gate_hw(&clk_en_gspi),
		[RTD1625_CRT_CLK_EN_ISO_MISC]   = &__rtk_clk_regmap_gate_hw(&clk_en_iso_misc),
		[RTD1625_CRT_CLK_EN_SDS]        = &__rtk_clk_regmap_gate_hw(&clk_en_sds),
		[RTD1625_CRT_CLK_EN_HDMI]       = &__rtk_clk_regmap_gate_hw(&clk_en_hdmi),
		[RTD1625_CRT_CLK_EN_GPU]        = &__rtk_clk_regmap_gate_hw(&clk_en_gpu),
		[RTD1625_CRT_CLK_EN_VE1]        = &__rtk_clk_regmap_gate_hw(&clk_en_ve1),
		[RTD1625_CRT_CLK_EN_VE2]        = &__rtk_clk_regmap_gate_hw(&clk_en_ve2),
		[RTD1625_CRT_CLK_EN_MD]         = &__rtk_clk_regmap_gate_hw(&clk_en_md),
		[RTD1625_CRT_CLK_EN_TP]         = &__rtk_clk_regmap_gate_hw(&clk_en_tp),
		[RTD1625_CRT_CLK_EN_RCIC]       = &__rtk_clk_regmap_gate_hw(&clk_en_rcic),
		[RTD1625_CRT_CLK_EN_NF]         = &__rtk_clk_regmap_gate_hw(&clk_en_nf),
		[RTD1625_CRT_CLK_EN_EMMC]       = &__rtk_clk_regmap_gate_hw(&clk_en_emmc),
		[RTD1625_CRT_CLK_EN_SD]         = &__rtk_clk_regmap_gate_hw(&clk_en_sd),
		[RTD1625_CRT_CLK_EN_SDIO_IP]    = &__rtk_clk_regmap_gate_hw(&clk_en_sdio_ip),
		[RTD1625_CRT_CLK_EN_MIPI_CSI]   = &__rtk_clk_regmap_gate_hw(&clk_en_mipi_csi),
		[RTD1625_CRT_CLK_EN_EMMC_IP]    = &__rtk_clk_regmap_gate_hw(&clk_en_emmc_ip),
		[RTD1625_CRT_CLK_EN_SDIO]       = &__rtk_clk_regmap_gate_hw(&clk_en_sdio),
		[RTD1625_CRT_CLK_EN_SD_IP]      = &__rtk_clk_regmap_gate_hw(&clk_en_sd_ip),
		[RTD1625_CRT_CLK_EN_TPB]        = &__rtk_clk_regmap_gate_hw(&clk_en_tpb),
		[RTD1625_CRT_CLK_EN_MISC_SC1]   = &__rtk_clk_regmap_gate_hw(&clk_en_misc_sc1),
		[RTD1625_CRT_CLK_EN_MISC_I2C_3] = &__rtk_clk_regmap_gate_hw(&clk_en_misc_i2c_3),
		[RTD1625_CRT_CLK_EN_ACPU]       = &__rtk_clk_regmap_gate_hw(&clk_en_acpu),
		[RTD1625_CRT_CLK_EN_JPEG]       = &__rtk_clk_regmap_gate_hw(&clk_en_jpeg),
		[RTD1625_CRT_CLK_EN_MISC_SC0]   = &__rtk_clk_regmap_gate_hw(&clk_en_misc_sc0),
		[RTD1625_CRT_CLK_EN_HDMIRX]     = &__rtk_clk_regmap_gate_hw(&clk_en_hdmirx),
		[RTD1625_CRT_CLK_EN_HSE]        = &__rtk_clk_regmap_gate_hw(&clk_en_hse),
		[RTD1625_CRT_CLK_EN_FAN]        = &__rtk_clk_regmap_gate_hw(&clk_en_fan),
		[RTD1625_CRT_CLK_EN_SATA_WRAP_SYS] =
			&__rtk_clk_regmap_gate_hw(&clk_en_sata_wrap_sys),
		[RTD1625_CRT_CLK_EN_SATA_WRAP_SYSH] =
			&__rtk_clk_regmap_gate_hw(&clk_en_sata_wrap_sysh),
		[RTD1625_CRT_CLK_EN_SATA_MAC_SYSH] =
			&__rtk_clk_regmap_gate_hw(&clk_en_sata_mac_sysh),
		[RTD1625_CRT_CLK_EN_R2RDSC]     = &__rtk_clk_regmap_gate_hw(&clk_en_r2rdsc),
		[RTD1625_CRT_CLK_EN_PCIE1]      = &__rtk_clk_regmap_gate_hw(&clk_en_pcie1),
		[RTD1625_CRT_CLK_EN_MISC_I2C_4] = &__rtk_clk_regmap_gate_hw(&clk_en_misc_i2c_4),
		[RTD1625_CRT_CLK_EN_MISC_I2C_5] = &__rtk_clk_regmap_gate_hw(&clk_en_misc_i2c_5),
		[RTD1625_CRT_CLK_EN_TSIO]       = &__rtk_clk_regmap_gate_hw(&clk_en_tsio),
		[RTD1625_CRT_CLK_EN_VE4]        = &__rtk_clk_regmap_gate_hw(&clk_en_ve4),
		[RTD1625_CRT_CLK_EN_EDP]        = &__rtk_clk_regmap_gate_hw(&clk_en_edp),
		[RTD1625_CRT_CLK_EN_TSIO_TRX]   = &__rtk_clk_regmap_gate_hw(&clk_en_tsio_trx),
		[RTD1625_CRT_CLK_EN_PCIE2]      = &__rtk_clk_regmap_gate_hw(&clk_en_pcie2),
		[RTD1625_CRT_CLK_EN_EARC]       = &__rtk_clk_regmap_gate_hw(&clk_en_earc),
		[RTD1625_CRT_CLK_EN_LITE]       = &__rtk_clk_regmap_gate_hw(&clk_en_lite),
		[RTD1625_CRT_CLK_EN_MIPI_DSI]   = &__rtk_clk_regmap_gate_hw(&clk_en_mipi_dsi),
		[RTD1625_CRT_CLK_EN_NPUPP]      = &__rtk_clk_regmap_gate_hw(&clk_en_npupp),
		[RTD1625_CRT_CLK_EN_NPU]        = &__rtk_clk_regmap_gate_hw(&clk_en_npu),
		[RTD1625_CRT_CLK_EN_AUCPU0]     = &__rtk_clk_regmap_gate_hw(&clk_en_aucpu0),
		[RTD1625_CRT_CLK_EN_AUCPU1]     = &__rtk_clk_regmap_gate_hw(&clk_en_aucpu1),
		[RTD1625_CRT_CLK_EN_NSRAM]      = &__rtk_clk_regmap_gate_hw(&clk_en_nsram),
		[RTD1625_CRT_CLK_EN_HDMITOP]    = &__rtk_clk_regmap_gate_hw(&clk_en_hdmitop),
		[RTD1625_CRT_CLK_EN_AUCPU_ISO_NPU] =
			&__rtk_clk_regmap_gate_hw(&clk_en_aucpu_iso_npu),
		[RTD1625_CRT_CLK_EN_KEYLADDER]  = &__rtk_clk_regmap_gate_hw(&clk_en_keyladder),
		[RTD1625_CRT_CLK_EN_IFCP_KLM]   = &__rtk_clk_regmap_gate_hw(&clk_en_ifcp_klm),
		[RTD1625_CRT_CLK_EN_IFCP]       = &__rtk_clk_regmap_gate_hw(&clk_en_ifcp),
		[RTD1625_CRT_CLK_EN_MDL_GENPW]  = &__rtk_clk_regmap_gate_hw(&clk_en_mdl_genpw),
		[RTD1625_CRT_CLK_EN_MDL_CHIP]   = &__rtk_clk_regmap_gate_hw(&clk_en_mdl_chip),
		[RTD1625_CRT_CLK_EN_MDL_IP]     = &__rtk_clk_regmap_gate_hw(&clk_en_mdl_ip),
		[RTD1625_CRT_CLK_EN_MDLM2M]     = &__rtk_clk_regmap_gate_hw(&clk_en_mdlm2m),
		[RTD1625_CRT_CLK_EN_MDL_XTAL]   = &__rtk_clk_regmap_gate_hw(&clk_en_mdl_xtal),
		[RTD1625_CRT_CLK_EN_TEST_MUX]   = &__rtk_clk_regmap_gate_hw(&clk_en_test_mux),
		[RTD1625_CRT_CLK_EN_DLA]        = &__rtk_clk_regmap_gate_hw(&clk_en_dla),
		[RTD1625_CRT_CLK_EN_TPCW]       = &__rtk_clk_regmap_gate_hw(&clk_en_tpcw),
		[RTD1625_CRT_CLK_EN_GPU_TS_SRC] = &__rtk_clk_regmap_gate_hw(&clk_en_gpu_ts_src),
		[RTD1625_CRT_CLK_EN_VI]         = &__rtk_clk_regmap_gate_hw(&clk_en_vi),
		[RTD1625_CRT_CLK_EN_LVDS1]      = &__rtk_clk_regmap_gate_hw(&clk_en_lvds1),
		[RTD1625_CRT_CLK_EN_LVDS2]      = &__rtk_clk_regmap_gate_hw(&clk_en_lvds2),
		[RTD1625_CRT_CLK_EN_AUCPU]      = &__rtk_clk_regmap_gate_hw(&clk_en_aucpu),
		[RTD1625_CRT_CLK_EN_UR1]        = &__rtk_clk_regmap_gate_hw(&clk_en_ur1),
		[RTD1625_CRT_CLK_EN_UR2]        = &__rtk_clk_regmap_gate_hw(&clk_en_ur2),
		[RTD1625_CRT_CLK_EN_UR3]        = &__rtk_clk_regmap_gate_hw(&clk_en_ur3),
		[RTD1625_CRT_CLK_EN_UR4]        = &__rtk_clk_regmap_gate_hw(&clk_en_ur4),
		[RTD1625_CRT_CLK_EN_UR5]        = &__rtk_clk_regmap_gate_hw(&clk_en_ur5),
		[RTD1625_CRT_CLK_EN_UR6]        = &__rtk_clk_regmap_gate_hw(&clk_en_ur6),
		[RTD1625_CRT_CLK_EN_UR7]        = &__rtk_clk_regmap_gate_hw(&clk_en_ur7),
		[RTD1625_CRT_CLK_EN_UR8]        = &__rtk_clk_regmap_gate_hw(&clk_en_ur8),
		[RTD1625_CRT_CLK_EN_UR9]        = &__rtk_clk_regmap_gate_hw(&clk_en_ur9),
		[RTD1625_CRT_CLK_EN_UR_TOP]     = &__rtk_clk_regmap_gate_hw(&clk_en_ur_top),
		[RTD1625_CRT_CLK_EN_MISC_I2C_7] = &__rtk_clk_regmap_gate_hw(&clk_en_misc_i2c_7),
		[RTD1625_CRT_CLK_EN_MISC_I2C_6] = &__rtk_clk_regmap_gate_hw(&clk_en_misc_i2c_6),
		[RTD1625_CRT_CLK_EN_SPI0]       = &__rtk_clk_regmap_gate_hw(&clk_en_spi0),
		[RTD1625_CRT_CLK_EN_SPI1]       = &__rtk_clk_regmap_gate_hw(&clk_en_spi1),
		[RTD1625_CRT_CLK_EN_SPI2]       = &__rtk_clk_regmap_gate_hw(&clk_en_spi2),
		[RTD1625_CRT_CLK_EN_LSADC0]     = &__rtk_clk_regmap_gate_hw(&clk_en_lsadc0),
		[RTD1625_CRT_CLK_EN_LSADC1]     = &__rtk_clk_regmap_gate_hw(&clk_en_lsadc1),
		[RTD1625_CRT_CLK_EN_ISOMIS_DMA] = &__rtk_clk_regmap_gate_hw(&clk_en_isomis_dma),
		[RTD1625_CRT_CLK_EN_DPTX]       = &__rtk_clk_regmap_gate_hw(&clk_en_dptx),
		[RTD1625_CRT_CLK_EN_NPU_MIPI_CSI] =
			&__rtk_clk_regmap_gate_hw(&clk_en_npu_mipi_csi),
		[RTD1625_CRT_CLK_EN_EDPTX]     = &__rtk_clk_regmap_gate_hw(&clk_en_edptx),
		[RTD1625_CRT_CLK_GPU]          = &__rtk_clk_regmap_mux_hw(&clk_gpu),
		[RTD1625_CRT_CLK_VE1]          = &__rtk_clk_regmap_mux_hw(&clk_ve1),
		[RTD1625_CRT_CLK_VE2]          = &__rtk_clk_regmap_mux_hw(&clk_ve2),
		[RTD1625_CRT_CLK_VE4]          = &__rtk_clk_regmap_mux_hw(&clk_ve4),
		[RTD1625_CRT_PLL_VE1]          = &__rtk_clk_regmap_pll_hw(&pll_ve1),
		[RTD1625_CRT_PLL_DDSA]         = &__rtk_clk_regmap_pll_hw(&pll_ddsa),
		[RTD1625_CRT_CLK_DDSA_DIV4]    = &clk_ddsa_div4.hw,
		[RTD1625_CRT_PLL_BUS]          = &__rtk_clk_regmap_pll_hw(&pll_bus),
		[RTD1625_CRT_CLK_SYS]          = &clk_sys.hw,
		[RTD1625_CRT_PLL_DCSB]         = &__rtk_clk_regmap_pll_hw(&pll_dcsb),
		[RTD1625_CRT_CLK_SYSH]         = &clk_sysh.hw,
		[RTD1625_CRT_PLL_GPU]          = &__rtk_clk_regmap_pll_hw(&pll_gpu),
		[RTD1625_CRT_PLL_NPU]          = &__rtk_clk_regmap_pll_hw(&pll_npu),
		[RTD1625_CRT_PLL_VE2]          = &__rtk_clk_regmap_pll_hw(&pll_ve2),
		[RTD1625_CRT_PLL_HIFI]         = &__rtk_clk_regmap_pll_hw(&pll_hifi),
		[RTD1625_CRT_PLL_EMMC_REF]     = &pll_emmc_ref.hw,
		[RTD1625_CRT_PLL_EMMC]         = &__rtk_clk_regmap_pll_mmc_hw(&pll_emmc),
		[RTD1625_CRT_PLL_EMMC_VP0]     =
			&__rtk_clk_regmap_pll_mmc_phase_hw(&pll_emmc_vp0),
		[RTD1625_CRT_PLL_EMMC_VP1]     =
			&__rtk_clk_regmap_pll_mmc_phase_hw(&pll_emmc_vp1),
		[RTD1625_CRT_PLL_ACPU]         = &__rtk_clk_regmap_pll_hw(&pll_acpu),
		[RTD1625_CRT_CLK_NPU]          = &clk_npu.hw,
		[RTD1625_CRT_CLK_NPU_MIPI_CSI] = &clk_npu_mipi_csi.hw,
		[RTD1625_CRT_PLL_VODMA]        = &__rtk_clk_regmap_pll_hw(&pll_vodma),
	},
};

static const struct rtk_clk_desc rtd1625_crt_desc = {
	.clk_data  = &rtd1625_crt_hw_data,
	.clks      = rtd1625_crt_regmap_clks,
	.num_clks  = ARRAY_SIZE(rtd1625_crt_regmap_clks),
	.aux_name  = "rtd1625_crt_rst",
};

static int rtd1625_crt_probe(struct platform_device *pdev)
{
	const struct rtk_clk_desc *desc;

	desc = device_get_match_data(&pdev->dev);
	if (!desc)
		return -EINVAL;

	return rtk_clk_probe(pdev, desc);
}

static const struct of_device_id rtd1625_crt_match[] = {
	{ .compatible = "realtek,rtd1625-crt-clk", .data = &rtd1625_crt_desc, },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, rtd1625_crt_match);

static struct platform_driver rtd1625_crt_driver = {
	.probe  = rtd1625_crt_probe,
	.driver = {
		.name = "rtk-rtd1625-crt-clk",
		.of_match_table = rtd1625_crt_match,
		.suppress_bind_attrs = true,
	},
};

module_platform_driver(rtd1625_crt_driver)

MODULE_DESCRIPTION("Realtek RTD1625 CRT Clock Controller Driver");
MODULE_AUTHOR("Cheng-Yu Lee <cylee12@realtek.com>");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("CLK_REALTEK");
