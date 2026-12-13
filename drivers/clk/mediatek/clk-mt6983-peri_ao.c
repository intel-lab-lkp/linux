// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 Venkat Yadlapati <venkat.yadlapati@yahoo.com>
 *
 * Register layout from the MediaTek MT6983 vendor clock driver.
 */

#include <dt-bindings/clock/mediatek,mt6983-clk.h>
#include <linux/clk-provider.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#include "clk-gate.h"
#include "clk-mtk.h"

static const struct mtk_gate_regs perao0_cg_regs = {
	.set_ofs = 0x3c,
	.clr_ofs = 0x3c,
	.sta_ofs = 0x3c,
};

#define GATE_PERAO0(_id, _name, _parent, _shift)			\
	GATE_MTK(_id, _name, _parent, &perao0_cg_regs, _shift,	\
		 &mtk_clk_gate_ops_no_setclr)

static const struct mtk_gate_regs perao1_cg_regs = {
	.set_ofs = 0x40,
	.clr_ofs = 0x40,
	.sta_ofs = 0x40,
};

#define GATE_PERAO1(_id, _name, _parent, _shift)			\
	GATE_MTK(_id, _name, _parent, &perao1_cg_regs, _shift,	\
		 &mtk_clk_gate_ops_no_setclr)

#define GATE_PERAO1_FLAGS(_id, _name, _parent, _shift, _flags)	\
	GATE_MTK_FLAGS(_id, _name, _parent, &perao1_cg_regs, _shift,	\
		       &mtk_clk_gate_ops_no_setclr, _flags)

static const struct mtk_gate_regs perao2_cg_regs = {
	.set_ofs = 0x44,
	.clr_ofs = 0x44,
	.sta_ofs = 0x44,
};

#define GATE_PERAO2(_id, _name, _parent, _shift)			\
	GATE_MTK(_id, _name, _parent, &perao2_cg_regs, _shift,	\
		 &mtk_clk_gate_ops_no_setclr)

static const struct mtk_gate perao_clks[] = {
	GATE_PERAO0(CLK_PERAO_UART0, "perao_uart0", "uart_sel", 0),
	GATE_PERAO0(CLK_PERAO_UART1, "perao_uart1", "uart_sel", 1),
	GATE_PERAO0(CLK_PERAO_UART2, "perao_uart2", "uart_sel", 2),
	GATE_PERAO0(CLK_PERAO_UART3, "perao_uart3", "uart_sel", 3),
	GATE_PERAO0(CLK_PERAO_PWM_HCLK, "perao_pwm_hclk", "peri_hd_faxi_sel",
		    8),
	GATE_PERAO0(CLK_PERAO_PWM_BCLK, "perao_pwm_bclk", "pwm_sel", 9),
	GATE_PERAO0(CLK_PERAO_PWM_FBCLK1, "perao_pwm_fbclk1", "pwm_sel", 10),
	GATE_PERAO0(CLK_PERAO_PWM_FBCLK2, "perao_pwm_fbclk2", "pwm_sel", 11),
	GATE_PERAO0(CLK_PERAO_PWM_FBCLK3, "perao_pwm_fbclk3", "pwm_sel", 12),
	GATE_PERAO0(CLK_PERAO_PWM_FBCLK4, "perao_pwm_fbclk4", "pwm_sel", 13),
	GATE_PERAO0(CLK_PERAO_BTIF_BCLK, "perao_btif_bclk", "peri_hd_faxi_sel",
		    14),
	GATE_PERAO0(CLK_PERAO_DISP_PWM0, "perao_disp_pwm0", "disp_pwm_sel", 15),
	GATE_PERAO0(CLK_PERAO_DISP_PWM1, "perao_disp_pwm1", "disp_pwm_sel", 16),
	GATE_PERAO0(CLK_PERAO_SPI0_BCLK, "perao_spi0_bclk", "spi_sel", 17),
	GATE_PERAO0(CLK_PERAO_SPI1_BCLK, "perao_spi1_bclk", "spi_sel", 18),
	GATE_PERAO0(CLK_PERAO_SPI2_BCLK, "perao_spi2_bclk", "spi_sel", 19),
	GATE_PERAO0(CLK_PERAO_SPI3_BCLK, "perao_spi3_bclk", "spi_sel", 20),
	GATE_PERAO0(CLK_PERAO_SPI4_BCLK, "perao_spi4_bclk", "spi_sel", 21),
	GATE_PERAO0(CLK_PERAO_SPI5_BCLK, "perao_spi5_bclk", "spi_sel", 22),
	GATE_PERAO0(CLK_PERAO_SPI6_BCLK, "perao_spi6_bclk", "spi_sel", 23),
	GATE_PERAO0(CLK_PERAO_SPI7_BCLK, "perao_spi7_bclk", "spi_sel", 24),
	GATE_PERAO0(CLK_PERAO_SPI0_HCLK, "perao_spi0_hclk", "peri_hd_faxi_sel",
		    25),
	GATE_PERAO0(CLK_PERAO_SPI1_HCLK, "perao_spi1_hclk", "peri_hd_faxi_sel",
		    26),
	GATE_PERAO0(CLK_PERAO_SPI2_HCLK, "perao_spi2_hclk", "peri_hd_faxi_sel",
		    27),
	GATE_PERAO0(CLK_PERAO_SPI3_HCLK, "perao_spi3_hclk", "peri_hd_faxi_sel",
		    28),
	GATE_PERAO0(CLK_PERAO_SPI4_HCLK, "perao_spi4_hclk", "peri_hd_faxi_sel",
		    29),
	GATE_PERAO0(CLK_PERAO_SPI5_HCLK, "perao_spi5_hclk", "peri_hd_faxi_sel",
		    30),
	GATE_PERAO0(CLK_PERAO_SPI6_HCLK, "perao_spi6_hclk", "peri_hd_faxi_sel",
		    31),
	GATE_PERAO1(CLK_PERAO_SPI7_HCLK, "perao_spi7_hclk", "peri_hd_faxi_sel",
		    0),
	GATE_PERAO1(CLK_PERAO_FSFLASH, "perao_fsflash", "sflash_sel", 1),
	GATE_PERAO1(CLK_PERAO_FSFLASH_FCLK, "perao_fsflash_fclk",
		    "peri_hd_faxi_sel", 2),
	GATE_PERAO1(CLK_PERAO_FSFLASH_HCLK, "perao_fsflash_hclk",
		    "peri_hd_faxi_sel", 3),
	/* I2C bus clock, not part of the I2C binding */
	GATE_PERAO1_FLAGS(CLK_PERAO_IIC, "perao_iic", "peri_hd_faxi_sel", 4,
			  CLK_IS_CRITICAL),
	GATE_PERAO1(CLK_PERAO_APDMA, "perao_apdma", "peri_hd_faxi_sel", 5),
	/* SSUSB APB clock, not part of the MTU3/xHCI bindings */
	GATE_PERAO1_FLAGS(CLK_PERAO_SSUSB_PCLK, "perao_ssusb_pclk",
			  "ssusb_xhci_sel", 6, CLK_IS_CRITICAL),
	GATE_PERAO1(CLK_PERAO_SSUSB_REF, "perao_ssusb_ref", "ssusb_xhci_sel",
		    7),
	GATE_PERAO1(CLK_PERAO_SSUSB_FRMCNT, "perao_ssusb_frmcnt",
		    "ssusb_xhci_sel", 8),
	GATE_PERAO1(CLK_PERAO_SSUSB_PHY, "perao_ssusb_phy", "ssusb_xhci_sel",
		    9),
	GATE_PERAO1(CLK_PERAO_SSUSB_SYS, "perao_ssusb_sys", "usb_top_sel", 10),
	GATE_PERAO1(CLK_PERAO_SSUSB_XHCI, "perao_ssusb_xhci", "ssusb_xhci_sel",
		    11),
	GATE_PERAO1(CLK_PERAO_SSUSB_DMA_BUS, "perao_ssusb_dma_bus",
		    "peri_hd_faxi_sel", 12),
	GATE_PERAO1(CLK_PERAO_SSUSB_MCU_BUS, "perao_ssusb_mcu_bus",
		    "peri_hd_faxi_sel", 13),
	GATE_PERAO1(CLK_PERAO_SSUSB1_REF, "perao_ssusb1_ref", "usb_top_1p_sel",
		    14),
	GATE_PERAO1(CLK_PERAO_SSUSB1_FRMCNT, "perao_ssusb1_frmcnt",
		    "ssusb_xhci_1p_sel", 15),
	GATE_PERAO1(CLK_PERAO_SSUSB1_PHY, "perao_ssusb1_phy", "usb_top_sel",
		    16),
	GATE_PERAO1(CLK_PERAO_SSUSB1_SYS, "perao_ssusb1_sys", "usb_top_1p_sel",
		    17),
	GATE_PERAO1(CLK_PERAO_SSUSB1_XHCI, "perao_ssusb1_xhci",
		    "ssusb_xhci_1p_sel", 18),
	GATE_PERAO1(CLK_PERAO_SSUSB1_DMA_BUS, "perao_ssusb1_dma_bus",
		    "peri_hd_faxi_sel", 19),
	GATE_PERAO1(CLK_PERAO_SSUSB1_MCU_BUS, "perao_ssusb1_mcu_bus",
		    "peri_hd_faxi_sel", 20),
	GATE_PERAO1(CLK_PERAO_MSDC1_S, "perao_msdc1_s", "msdc30_1_sel", 21),
	GATE_PERAO1(CLK_PERAO_MSDC1_H, "perao_msdc1_h", "peri_hd_faxi_sel", 22),
	GATE_PERAO1(CLK_PERAO_MSDC2_S, "perao_msdc2_s", "msdc30_2_sel", 23),
	GATE_PERAO1(CLK_PERAO_MSDC2_H, "perao_msdc2_h", "peri_hd_faxi_sel", 24),
	GATE_PERAO1(CLK_PERAO_PCIE0_26M, "perao_pcie0_26m", "clk26m", 25),
	GATE_PERAO1(CLK_PERAO_PCIE0_250M, "perao_pcie0_250m", "clk26m", 26),
	GATE_PERAO1(CLK_PERAO_PCIE0_GFMUX, "perao_pcie0_gfmux", "tl_sel", 27),
	GATE_PERAO1(CLK_PERAO_PCIE1_26M, "perao_pcie1_26m", "clk26m", 28),
	GATE_PERAO1(CLK_PERAO_PCIE1_250M, "perao_pcie1_250m", "clk26m", 29),
	GATE_PERAO1(CLK_PERAO_PCIE1_GFMUX, "perao_pcie1_gfmux", "tl_sel", 30),
	GATE_PERAO1(CLK_PERAO_PCIE0_MEM, "perao_pcie0_mem", "peri_hf_fmem_sel",
		    31),
	GATE_PERAO2(CLK_PERAO_PCIE1_MEM, "perao_pcie1_mem", "peri_hf_fmem_sel",
		    0),
	GATE_PERAO2(CLK_PERAO_PCIE0_PCIE1_HCLK, "perao_pcie0_pcie1_hclk",
		    "peri_hd_faxi_sel", 1),
};

static const struct mtk_clk_desc perao_desc = {
	.clks = perao_clks,
	.num_clks = ARRAY_SIZE(perao_clks),
};

static const struct of_device_id of_match_clk_mt6983_peri_ao[] = {
	{ .compatible = "mediatek,mt6983-pericfg-ao", .data = &perao_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6983_peri_ao);

static struct platform_driver clk_mt6983_peri_ao_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6983-peri-ao",
		.of_match_table = of_match_clk_mt6983_peri_ao,
	},
};
module_platform_driver(clk_mt6983_peri_ao_drv);

MODULE_DESCRIPTION("MediaTek MT6983 pericfg_ao clocks driver");
MODULE_LICENSE("GPL");
