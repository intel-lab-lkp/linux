// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2021 MediaTek Inc.
 * Author: Ren-Ting Wang <ren-ting.wang@mediatek.com>
 * Copyright (c) 2026 Alexander Letuchiy <asalde.le1@gmail.com>
 */
#include <dt-bindings/clock/mediatek,mt6895-clock.h>

#include <linux/clk-provider.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#include "clk-gate.h"
#include "clk-mtk.h"

static const struct mtk_gate_regs perao0_cg_regs = {
	.set_ofs = 0x3c,
	.clr_ofs = 0x3c,
	.sta_ofs = 0x3c,
};

static const struct mtk_gate_regs perao1_cg_regs = {
	.set_ofs = 0x40,
	.clr_ofs = 0x40,
	.sta_ofs = 0x40,
};

#define GATE_PERAO0(_id, _name, _parent, _shift)			\
	GATE_MTK(_id, _name, _parent, &perao0_cg_regs, _shift,		\
		 &mtk_clk_gate_ops_no_setclr)

#define GATE_PERAO1(_id, _name, _parent, _shift)			\
	GATE_MTK(_id, _name, _parent, &perao1_cg_regs, _shift,		\
		 &mtk_clk_gate_ops_no_setclr)

static const struct mtk_gate perao_clks[] = {
	/* PERAO0 */
	GATE_PERAO0(CLK_PERI_AO_UART0, "peri_ao_uart0", "uart_sel", 0),
	GATE_PERAO0(CLK_PERI_AO_UART1, "peri_ao_uart1", "uart_sel", 1),
	GATE_PERAO0(CLK_PERI_AO_UART2, "peri_ao_uart2", "uart_sel", 2),
	GATE_PERAO0(CLK_PERI_AO_PWM_HCLK, "peri_ao_pwm_hclk",
		    "peri_axi_sel", 8),
	GATE_PERAO0(CLK_PERI_AO_PWM_BCLK, "peri_ao_pwm_bclk", "pwm_sel", 9),
	GATE_PERAO0(CLK_PERI_AO_PWM_FBCLK1, "peri_ao_pwm_fbclk1",
		    "pwm_sel", 10),
	GATE_PERAO0(CLK_PERI_AO_PWM_FBCLK2, "peri_ao_pwm_fbclk2",
		    "pwm_sel", 11),
	GATE_PERAO0(CLK_PERI_AO_PWM_FBCLK3, "peri_ao_pwm_fbclk3",
		    "pwm_sel", 12),
	GATE_PERAO0(CLK_PERI_AO_PWM_FBCLK4, "peri_ao_pwm_fbclk4",
		    "pwm_sel", 13),
	GATE_PERAO0(CLK_PERI_AO_BTIF, "peri_ao_btif", "peri_axi_sel", 14),
	GATE_PERAO0(CLK_PERI_AO_DISP, "peri_ao_disp", "disp_pwm_sel", 15),
	GATE_PERAO0(CLK_PERI_AO_DISP_H, "peri_ao_disp_h", "disp_pwm_sel", 16),
	GATE_PERAO0(CLK_PERI_AO_SPI0_BCLK, "peri_ao_spi0_bclk", "spi_sel", 17),
	GATE_PERAO0(CLK_PERI_AO_SPI1_BCLK, "peri_ao_spi1_bclk", "spi_sel", 18),
	GATE_PERAO0(CLK_PERI_AO_SPI2_BCLK, "peri_ao_spi2_bclk", "spi_sel", 19),
	GATE_PERAO0(CLK_PERI_AO_SPI3_BCLK, "peri_ao_spi3_bclk", "spi_sel", 20),
	GATE_PERAO0(CLK_PERI_AO_SPI4_BCLK, "peri_ao_spi4_bclk", "spi_sel", 21),
	GATE_PERAO0(CLK_PERI_AO_SPI5_BCLK, "peri_ao_spi5_bclk", "spi_sel", 22),
	GATE_PERAO0(CLK_PERI_AO_SPI6_BCLK, "peri_ao_spi6_bclk", "spi_sel", 23),
	GATE_PERAO0(CLK_PERI_AO_SPI7_BCLK, "peri_ao_spi7_bclk", "spi_sel", 24),
	/* PERAO1 */
	GATE_PERAO1(CLK_PERI_AO_DMA_BCLK, "peri_ao_dma_bclk",
		    "peri_axi_sel", 5),
	GATE_PERAO1(CLK_PERI_AO_USB_FRMC, "peri_ao_usb_frmc",
		    "univpll_192m_d4", 8),
	GATE_PERAO1(CLK_PERI_AO_USB_SYS, "peri_ao_usb_sys", "usb_sel", 10),
	GATE_PERAO1(CLK_PERI_AO_USB_XHCI, "peri_ao_usb_xhci",
		    "ssusb_xhci_sel", 11),
	GATE_PERAO1(CLK_PERI_AO_USB1P_FRMC, "peri_ao_usb1p_frmc",
		    "univpll_192m_d4", 15),
	GATE_PERAO1(CLK_PERI_AO_USB1P_SYS, "peri_ao_usb1p_sys",
		    "usb_1p_sel", 17),
	GATE_PERAO1(CLK_PERI_AO_USB1P_XHCI, "peri_ao_usb1p_xhci",
		    "ssusb_xhci_1p_sel", 18),
	GATE_PERAO1(CLK_PERI_AO_MSDC1, "peri_ao_msdc1", "msdc30_1_sel", 21),
	GATE_PERAO1(CLK_PERI_AO_MSDC1_HCLK, "peri_ao_msdc1_hclk",
		    "peri_axi_sel", 22),
	GATE_PERAO1(CLK_PERI_AO_MSDC2, "peri_ao_msdc2", "msdc30_2_sel", 23),
	GATE_PERAO1(CLK_PERI_AO_MSDC2_HCLK, "peri_ao_msdc2_hclk",
		    "peri_axi_sel", 24),
};

static const struct mtk_clk_desc perao_desc = {
	.clks = perao_clks,
	.num_clks = ARRAY_SIZE(perao_clks),
};

static const struct of_device_id of_match_clk_mt6895_peri_ao[] = {
	{ .compatible = "mediatek,mt6895-pericfg-ao", .data = &perao_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6895_peri_ao);

static struct platform_driver clk_mt6895_peri_ao_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6895-peri_ao",
		.of_match_table = of_match_clk_mt6895_peri_ao,
	},
};
module_platform_driver(clk_mt6895_peri_ao_drv);

MODULE_DESCRIPTION("MediaTek MT6895 peripheral clocks driver");
MODULE_LICENSE("GPL");
