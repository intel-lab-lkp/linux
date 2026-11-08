// SPDX-License-Identifier: GPL-2.0
/*
 * Clock Control Unit driver for the Allwinner B288 (sun8iw10p1).
 *
 * Closely related to the A64; most of its PLLs are bit-identical.
 * Transcribed from the BSP clk-sun8iw10.{c,h} and cross-checked against
 * ccu-sun50i-a64.c; divergences are called out inline.
 *
 * The audio clock tree (i2s/spdif/dsd/dmic/adda) is not implemented.
 */

#include <linux/module.h>
#include <linux/platform_device.h>

#include "ccu_table.h"

#include "ccu-sun8i-b288.h"

/*
 * APB2 mux index 2 selects PLL_24M here rather than PLL_PERIPH0_2X as on
 * the H3.
 */
CCU_TBL_PARENTS(cpux_parents, CCU_TBL_LOSC, CCU_TBL_HOSC, CLK_PLL_CPUX,
		CLK_PLL_CPUX);
CCU_TBL_PARENTS(ahb1_parents, CCU_TBL_LOSC, CCU_TBL_HOSC, CLK_AXI,
		CLK_PLL_PERIPH0);
CCU_TBL_PARENTS(apb2_parents, CCU_TBL_LOSC, CCU_TBL_HOSC, CLK_PLL_24M,
		CLK_PLL_PERIPH0_2X);
CCU_TBL_PARENTS(mod0_parents, CCU_TBL_HOSC, CLK_PLL_PERIPH0_2X,
		CLK_PLL_PERIPH1_2X);
CCU_TBL_PARENTS(de_parents, CLK_PLL_PERIPH0_2X, CLK_PLL_DE);
CCU_TBL_PARENTS(tcon0_parents, CLK_PLL_VIDEO0, CLK_PLL_VIDEO1);
CCU_TBL_PARENTS(mbus_parents, CCU_TBL_HOSC, CLK_PLL_PERIPH0_2X, CLK_PLL_DDR0,
		CLK_PLL_DDR1);
CCU_TBL_PARENTS(dram_parents, CLK_PLL_DDR0, CLK_PLL_DDR1, CLK_PLL_PERIPH0_2X);

#define CRIT		CLK_IS_CRITICAL
#define UNGATE		CLK_SET_RATE_UNGATE
#define RATE_PARENT	CLK_SET_RATE_PARENT

static const struct ccu_tbl_clk sun8i_b288_clks[CLK_NUMBER] = {
	/*
	 * PLL_24M @ 0x034 -- B288 only. It feeds the PLLs 24 MHz whatever
	 * the crystal: it converts a 26 MHz one and is bypassed with a
	 * 24 MHz one.
	 */
	CCU_TBL_FIXED_RATE(CLK_PLL_24M, "pll-24m", CCU_TBL_HOSC, 24000000),

	CCU_TBL_STD1(CLK_PLL_CPUX, "pll-cpux", PLL_CPU, CLK_PLL_24M, UNGATE),
	CCU_TBL_STD1(CLK_PLL_AUDIO_BASE, "pll-audio-base", PLL_AUDIO,
		     CLK_PLL_24M, UNGATE),
	CCU_TBL_STD_AT(CLK_PLL_VIDEO0, "pll-video0", PLL_VIDEO, 0x010,
		       CLK_PLL_24M, UNGATE),
	CCU_TBL_STD_AT(CLK_PLL_VIDEO1, "pll-video1", PLL_VIDEO, 0x030,
		       CLK_PLL_24M, UNGATE),
	CCU_TBL_STD_AT(CLK_PLL_DE, "pll-de", PLL_VIDEO, 0x048,
		       CLK_PLL_24M, UNGATE),
	/* PLL_DDR0 @ 0x020 -- unlike the A64 there is no K, and N is 7 bits */
	CCU_TBL_PLL_NM(CLK_PLL_DDR0, "pll-ddr0", CLK_PLL_24M, 0x020,
		       8, 7, 0, 2, UNGATE),
	/* PLL_DDR1 @ 0x04c -- B288 only, same layout; this one feeds DRAM */
	CCU_TBL_PLL_NM(CLK_PLL_DDR1, "pll-ddr1", CLK_PLL_24M, 0x04c,
		       8, 7, 0, 2, UNGATE),
	/* PLL_PERIPH{0,1} -- as on the A64, post-div 2: 2x is the raw output */
	CCU_TBL_PLL_NK(CLK_PLL_PERIPH0, "pll-periph0", CLK_PLL_24M, 0x028,
		       8, 5, 4, 2, 2, 2, 0),
	CCU_TBL_PLL_NK(CLK_PLL_PERIPH1, "pll-periph1", CLK_PLL_24M, 0x044,
		       8, 5, 4, 2, 2, 2, 0),
	CCU_TBL_FIXED_FACTOR(CLK_PLL_PERIPH0_2X, "pll-periph0-2x",
			     CLK_PLL_PERIPH0, 2, 1),
	CCU_TBL_FIXED_FACTOR(CLK_PLL_PERIPH1_2X, "pll-periph1-2x",
			     CLK_PLL_PERIPH1, 2, 1),

	CCU_TBL_STD(CLK_CPUX, "cpux", CPUX, cpux_parents, CRIT | RATE_PARENT),
	CCU_TBL_STD1(CLK_AXI, "axi", AXI, CLK_CPUX, 0),
	/* CPU_CFG @ 0x050 -- CPUAPB divider [9:8] */
	CCU_TBL_DIV(CLK_CPUAPB, "cpuapb", CLK_CPUX, 0x050, 8, 2, 0),
	CCU_TBL_STD(CLK_AHB1, "ahb1", AHB1, ahb1_parents, 0),
	CCU_TBL_STD1(CLK_APB1, "apb1", APB1, CLK_AHB1, 0),
	CCU_TBL_STD(CLK_APB2, "apb2", APB2, apb2_parents, 0),

	CCU_TBL_MOD(CLK_NAND, "nand", mod0_parents, 0x080, 0),
	/* mmc0/mmc1 use the old timing mode and need the phase clocks */
	CCU_TBL_MOD(CLK_MMC0, "mmc0", mod0_parents, 0x088, 0),
	CCU_TBL_PHASE(CLK_MMC0_SAMPLE, "mmc0_sample", CLK_MMC0, 0x088, 20, 3),
	CCU_TBL_PHASE(CLK_MMC0_OUTPUT, "mmc0_output", CLK_MMC0, 0x088, 8, 3),
	CCU_TBL_MOD(CLK_MMC1, "mmc1", mod0_parents, 0x08c, 0),
	CCU_TBL_PHASE(CLK_MMC1_SAMPLE, "mmc1_sample", CLK_MMC1, 0x08c, 20, 3),
	CCU_TBL_PHASE(CLK_MMC1_OUTPUT, "mmc1_output", CLK_MMC1, 0x08c, 8, 3),
	/* mmc2/mmc3 halve the clock internally */
	CCU_TBL_MOD_POSTDIV(CLK_MMC2, "mmc2", mod0_parents, 0x090, 2, 0),
	CCU_TBL_MOD_POSTDIV(CLK_MMC3, "mmc3", mod0_parents, 0x094, 2, 0),
	CCU_TBL_MOD(CLK_SPI0, "spi0", mod0_parents, 0x0a0, 0),
	CCU_TBL_MOD(CLK_SPI1, "spi1", mod0_parents, 0x0a4, 0),
	CCU_TBL_MOD(CLK_SPI2, "spi2", mod0_parents, 0x0a8, 0),

	/* DRAM_CFG @ 0x0f4 -- M[1:0] mux[21:20] gate 31 */
	CCU_TBL_DIV_MUX_GATE(CLK_DRAM, "dram", dram_parents, 0x0f4,
			     0, 2, 20, 2, BIT(31), CRIT),
	/* DE_CFG @ 0x104, EE_CFG @ 0x108, EDMA_CFG @ 0x10c -- M[3:0] mux[26:24] */
	CCU_TBL_DIV_MUX_GATE(CLK_DE, "de", de_parents, 0x104,
			     0, 4, 24, 3, BIT(31), RATE_PARENT),
	CCU_TBL_DIV_MUX_GATE(CLK_EE, "ee", de_parents, 0x108,
			     0, 4, 24, 3, BIT(31), RATE_PARENT),
	CCU_TBL_DIV_MUX_GATE(CLK_EDMA, "edma", de_parents, 0x10c,
			     0, 4, 24, 3, BIT(31), RATE_PARENT),
	/* TCON_CFG @ 0x118 -- mux[26:24] gate 31, no divider */
	CCU_TBL_MUX_GATE(CLK_TCON0, "tcon0", tcon0_parents, 0x118, 24, 3,
			 BIT(31), RATE_PARENT),
	/* MBUS_CFG @ 0x15c -- M[2:0] mux[25:24] gate 31 */
	CCU_TBL_DIV_MUX_GATE(CLK_MBUS, "mbus", mbus_parents, 0x15c,
			     0, 3, 24, 2, BIT(31), CRIT),

	/* Bus gates; each reset is the same bit of the paired reset register */
	CCU_TBL_GATE(CLK_BUS_DMA, "bus-dma", CLK_AHB1, 0x060, 6, RST_BUS_DMA),
	CCU_TBL_GATE(CLK_BUS_SDMMC0_BUS, "bus-sdmmc0-bus", CLK_AHB1, 0x060, 8,
		     RST_BUS_MMC0),
	CCU_TBL_GATE(CLK_BUS_SDMMC1_BUS, "bus-sdmmc1-bus", CLK_AHB1, 0x060, 9,
		     RST_BUS_MMC1),
	CCU_TBL_GATE(CLK_BUS_SDMMC2_BUS, "bus-sdmmc2-bus", CLK_AHB1, 0x060, 10,
		     RST_BUS_MMC2),
	CCU_TBL_GATE(CLK_BUS_SDMMC3_BUS, "bus-sdmmc3-bus", CLK_AHB1, 0x060, 11,
		     RST_BUS_MMC3),
	CCU_TBL_GATE(CLK_BUS_NAND, "bus-nand", CLK_AHB1, 0x060, 13,
		     RST_BUS_NAND),
	CCU_TBL_GATE(CLK_BUS_SDRAM, "bus-sdram", CLK_AHB1, 0x060, 14,
		     RST_BUS_DRAM),
	CCU_TBL_GATE(CLK_BUS_PSRAM, "bus-psram", CLK_AHB1, 0x060, 15,
		     RST_BUS_PSRAM),
	CCU_TBL_GATE(CLK_BUS_SPI0, "bus-spi0", CLK_AHB1, 0x060, 20, RST_BUS_SPI0),
	CCU_TBL_GATE(CLK_BUS_SPI1, "bus-spi1", CLK_AHB1, 0x060, 21, RST_BUS_SPI1),
	CCU_TBL_GATE(CLK_BUS_SPI2, "bus-spi2", CLK_AHB1, 0x060, 22, RST_BUS_SPI2),
	CCU_TBL_GATE(CLK_BUS_USBOTG, "bus-usbotg", CLK_AHB1, 0x060, 24,
		     RST_BUS_OTG),
	CCU_TBL_GATE(CLK_BUS_USBEHCI0, "bus-usbehci0", CLK_AHB1, 0x060, 26,
		     RST_BUS_EHCI0),
	CCU_TBL_GATE(CLK_BUS_USBOHCI0, "bus-usbohci0", CLK_AHB1, 0x060, 29,
		     RST_BUS_OHCI0),
	CCU_TBL_GATE(CLK_BUS_TCON0, "bus-tcon0", CLK_AHB1, 0x064, 4,
		     RST_BUS_TCON0),
	/* csi_s, csi_m and csi_misc share one bus gate, as on the A64. */
	CCU_TBL_GATE(CLK_BUS_CSI, "bus-csi", CLK_AHB1, 0x064, 8, RST_BUS_CSI),
	CCU_TBL_GATE(CLK_BUS_DE, "bus-de", CLK_AHB1, 0x064, 12, RST_BUS_DE),
	CCU_TBL_GATE(CLK_BUS_EE, "bus-ee", CLK_AHB1, 0x064, 13, RST_BUS_EE),
	CCU_TBL_GATE(CLK_BUS_ADDA, "bus-adda", CLK_APB1, 0x068, 0, RST_BUS_ADDA),
	CCU_TBL_GATE(CLK_BUS_SPDIF, "bus-spdif", CLK_APB1, 0x068, 1,
		     RST_BUS_SPDIF),
	CCU_TBL_GATE(CLK_BUS_DSD, "bus-dsd", CLK_APB1, 0x068, 2, RST_BUS_DSD),
	CCU_TBL_GATE(CLK_BUS_DMIC, "bus-dmic", CLK_APB1, 0x068, 3, RST_BUS_DMIC),
	CCU_TBL_GATE(CLK_BUS_PIO, "bus-pio", CLK_APB1, 0x068, 5, CCU_TBL_NO_RST),
	CCU_TBL_GATE(CLK_BUS_THS, "bus-ths", CLK_APB1, 0x068, 8, RST_BUS_THS),
	CCU_TBL_GATE(CLK_BUS_KEYADC, "bus-keyadc", CLK_APB1, 0x068, 9,
		     RST_BUS_KEYADC),
	CCU_TBL_GATE(CLK_BUS_GPADC, "bus-gpadc", CLK_APB1, 0x068, 10,
		     RST_BUS_GPADC),
	CCU_TBL_GATE(CLK_BUS_I2S0, "bus-i2s0", CLK_APB1, 0x068, 12, RST_BUS_I2S0),
	CCU_TBL_GATE(CLK_BUS_I2S1, "bus-i2s1", CLK_APB1, 0x068, 13, RST_BUS_I2S1),
	CCU_TBL_GATE(CLK_BUS_TWI0, "bus-twi0", CLK_APB2, 0x06c, 0, RST_BUS_I2C0),
	CCU_TBL_GATE(CLK_BUS_TWI1, "bus-twi1", CLK_APB2, 0x06c, 1, RST_BUS_I2C1),
	CCU_TBL_GATE(CLK_BUS_TWI2, "bus-twi2", CLK_APB2, 0x06c, 2, RST_BUS_I2C2),
	CCU_TBL_GATE(CLK_BUS_UART0, "bus-uart0", CLK_APB2, 0x06c, 16,
		     RST_BUS_UART0),
	CCU_TBL_GATE(CLK_BUS_UART1, "bus-uart1", CLK_APB2, 0x06c, 17,
		     RST_BUS_UART1),
	CCU_TBL_GATE(CLK_BUS_UART2, "bus-uart2", CLK_APB2, 0x06c, 18,
		     RST_BUS_UART2),
	CCU_TBL_GATE(CLK_BUS_UART3, "bus-uart3", CLK_APB2, 0x06c, 19,
		     RST_BUS_UART3),
	CCU_TBL_GATE(CLK_BUS_UART4, "bus-uart4", CLK_APB2, 0x06c, 20,
		     RST_BUS_UART4),
	CCU_TBL_GATE(CLK_BUS_UART5, "bus-uart5", CLK_APB2, 0x06c, 21,
		     RST_BUS_UART5),
	/* losc_out is the RTC's osc32k-out */
};

/* Resets without a bus gate */
static const struct ccu_reset_map sun8i_b288_resets[RST_NUMBER] = {
	[RST_USBPHY0]	= { 0x0cc, BIT(0) },
	[RST_MBUS]	= { 0x0fc, BIT(31) },
	[RST_BUS_WLAN]	= { 0x2c4, BIT(1) },
};

static const struct sunxi_ccu_table sun8i_b288_ccu_table = {
	.gen		= &ccu_tbl_gen_a31,
	.clks		= sun8i_b288_clks,
	.num_clks	= CLK_NUMBER,
	.resets		= sun8i_b288_resets,
	.num_resets	= RST_NUMBER,
};

static const struct of_device_id sun8i_b288_ccu_ids[] = {
	{
		.compatible	= "allwinner,sun8i-b288-ccu",
		.data		= &sun8i_b288_ccu_table,
	},
	{ }
};
MODULE_DEVICE_TABLE(of, sun8i_b288_ccu_ids);

static struct platform_driver sun8i_b288_ccu_driver = {
	.probe	= sunxi_ccu_table_platform_probe,
	.driver	= {
		.name			= "sun8i-b288-ccu",
		.suppress_bind_attrs	= true,
		.of_match_table		= sun8i_b288_ccu_ids,
	},
};
module_platform_driver(sun8i_b288_ccu_driver);

MODULE_IMPORT_NS("SUNXI_CCU");
MODULE_DESCRIPTION("Allwinner B288 (sun8iw10p1) CCU driver");
MODULE_LICENSE("GPL");
