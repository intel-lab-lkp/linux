// SPDX-License-Identifier: GPL-2.0-only
/*
 * Rockchip RK628 HDMI to LVDS bridge driver
 *
 * Copyright (c) 2020-2021 Rockchip Electronics Co., Ltd.
 * Copyright (c) 2026 SECO S.p.A.
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/iopoll.h>
#include <linux/math64.h>
#include <linux/media-bus-format.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_graph.h>
#include <linux/rational.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_bridge.h>
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_modes.h>
#include <drm/drm_of.h>

#define RK628_UPDATE(x, h, l)		FIELD_PREP(GENMASK((h), (l)), (x))

static inline u32 rk628_hiword_update(u32 val, unsigned int high,
				      unsigned int low)
{
	u32 mask = GENMASK(high, low);

	return ((val << low) & mask) | (mask << 16);
}

#define RK628_HIWORD_UPDATE(v, h, l)	rk628_hiword_update((v), (h), (l))

/* General Register Files (GRF: 0x000000) */
#define GRF_SYSTEM_CON0			0x000000
#define SW_VSYNC_POL_MASK		BIT(26)
#define SW_VSYNC_POL(x)			RK628_UPDATE(x, 26, 26)
#define SW_HSYNC_POL_MASK		BIT(25)
#define SW_HSYNC_POL(x)			RK628_UPDATE(x, 25, 25)
#define SW_I2S_DATA_OEN_MASK		BIT(10)
#define SW_I2S_DATA_OEN(x)		RK628_UPDATE(x, 10, 10)
#define SW_OUTPUT_RGB_MODE_MASK		GENMASK(7, 6)
#define SW_OUTPUT_RGB_MODE(x)		RK628_UPDATE(x, 7, 6)
#define SW_HDMITX_EN_MASK		BIT(5)
#define SW_HDMITX_EN(x)			RK628_UPDATE(x, 5, 5)
#define SW_OUTPUT_MODE_MASK		GENMASK(5, 3)
#define SW_OUTPUT_MODE(x)		RK628_UPDATE(x, 5, 3)
#define SW_OUTPUT_COMBTX_MODE_MASK	GENMASK(4, 3)
#define SW_OUTPUT_COMBTX_MODE(x)	RK628_UPDATE(x, 4, 3)
#define SW_INPUT_MODE_MASK		GENMASK(2, 0)
#define SW_INPUT_MODE(x)		RK628_UPDATE(x, 2, 0)

#define GRF_SCALER_CON0			0x000010
#define SCL_VER_DOWN_MODE(x)		RK628_HIWORD_UPDATE(x, 8, 8)
#define SCL_HOR_DOWN_MODE(x)		RK628_HIWORD_UPDATE(x, 7, 7)
#define SCL_VER_MODE(x)			RK628_HIWORD_UPDATE(x, 4, 3)
#define SCL_HOR_MODE(x)			RK628_HIWORD_UPDATE(x, 2, 1)
#define SCL_EN(x)			RK628_HIWORD_UPDATE(x, 0, 0)
#define GRF_SCALER_CON1			0x000014
#define SCL_V_FACTOR(x)			RK628_UPDATE(x, 31, 16)
#define SCL_H_FACTOR(x)			RK628_UPDATE(x, 15, 0)
#define GRF_SCALER_CON2			0x000018
#define DSP_FRAME_VST(x)		RK628_UPDATE(x, 28, 16)
#define DSP_FRAME_HST(x)		RK628_UPDATE(x, 12, 0)
#define GRF_SCALER_CON3			0x00001c
#define DSP_HS_END(x)			RK628_UPDATE(x, 23, 16)
#define DSP_HTOTAL(x)			RK628_UPDATE(x, 12, 0)
#define GRF_SCALER_CON4			0x000020
#define DSP_HACT_ST(x)			RK628_UPDATE(x, 28, 16)
#define DSP_HACT_END(x)			RK628_UPDATE(x, 12, 0)
#define GRF_SCALER_CON5			0x000024
#define DSP_VS_END(x)			RK628_UPDATE(x, 23, 16)
#define DSP_VTOTAL(x)			RK628_UPDATE(x, 12, 0)
#define GRF_SCALER_CON6			0x000028
#define DSP_VACT_ST(x)			RK628_UPDATE(x, 28, 16)
#define DSP_VACT_END(x)			RK628_UPDATE(x, 12, 0)
#define GRF_SCALER_CON7			0x00002c
#define DSP_HBOR_ST(x)			RK628_UPDATE(x, 28, 16)
#define DSP_HBOR_END(x)			RK628_UPDATE(x, 12, 0)
#define GRF_SCALER_CON8			0x000030
#define DSP_VBOR_ST(x)			RK628_UPDATE(x, 28, 16)
#define DSP_VBOR_END(x)			RK628_UPDATE(x, 12, 0)

#define GRF_POST_PROC_CON		0x000034
#define SW_TXPHY_REFCLK_SEL_MASK	GENMASK(6, 5)
#define SW_TXPHY_REFCLK_SEL(x)		RK628_UPDATE(x, 6, 5)

#define GRF_CSC_CTRL_CON		0x000038
#define SW_Y2R_MODE(x)			RK628_HIWORD_UPDATE(x, 13, 12)
#define SW_FROM_CSC_MATRIX_EN(x)	RK628_HIWORD_UPDATE(x, 11, 11)
#define SW_R2Y_EN(x)			RK628_HIWORD_UPDATE(x, 4, 4)
#define SW_Y2R_EN(x)			RK628_HIWORD_UPDATE(x, 0, 0)

#define GRF_LVDS_TX_CON			0x00003c
#define SW_LVDS_CON_DUAL_SEL(x)		RK628_HIWORD_UPDATE(x, 12, 12)
#define SW_LVDS_CON_CLKINV(x)		RK628_HIWORD_UPDATE(x, 9, 9)
#define SW_LVDS_CON_STARTSEL(x)		RK628_HIWORD_UPDATE(x, 7, 7)
#define SW_LVDS_CON_CHASEL(x)		RK628_HIWORD_UPDATE(x, 6, 6)
#define SW_LVDS_CON_MSBSEL(x)		RK628_HIWORD_UPDATE(x, 2, 2)
#define SW_LVDS_CON_SELECT(x)		RK628_HIWORD_UPDATE(x, 1, 0)

#define GRF_RGB_DEC_CON0		0x000040
#define SW_HRES_MASK			GENMASK(28, 16)
#define SW_HRES(x)			RK628_UPDATE(x, 28, 16)

#define GRF_DPHY0_STATUS		0x000064
#define DPHY_PHYLOCK			BIT(24)

#define GRF_GPIO1AB_SEL_CON		0x000074
#define GRF_GPIO2AB_SEL_CON		0x000078
#define GRF_GPIO2C_SEL_CON		0x00007c
#define GRF_GPIO3AB_SEL_CON		0x000080
#define GRF_GPIO2C_P_CON		0x0000b0
#define GRF_GPIO3A_P_CON		0x0000b4
#define GRF_SW_HDMIRXPHY_CRTL		0x0000f4

#define GRF_SYSTEM_STATUS0		0x000120
#define I2C_ONLY_FLAG			BIT(6)

#define GRF_CSC_MATRIX_COE01_COE00	0x0001a0
#define GRF_CSC_MATRIX_COE10_COE02	0x0001a4
#define GRF_CSC_MATRIX_COE12_COE11	0x0001a8
#define GRF_CSC_MATRIX_COE21_COE20	0x0001ac
#define GRF_CSC_MATRIX_COE22		0x0001b0
#define GRF_CSC_MATRIX_OFFSET0		0x0001b4
#define GRF_CSC_MATRIX_OFFSET1		0x0001b8
#define GRF_CSC_MATRIX_OFFSET2		0x0001bc
#define GRF_SOC_VERSION			0x000200
#define GRF_MAX_REGISTER		0x000300

#define RK628D_VERSION			0x20200326
#define RK628F_VERSION			0x20230321

/* Combo RX PHY (RK628D HDMI RX PHY: 0x010000) */
#define COMBRX_REG(x)			((x) + 0x010000)

/* HDMI RX Controller (0x030000) */
#define HDMIRX_REG(x)			((x) + 0x030000)
#define HDMI_RX_HDMI_TIMER_CTRL		HDMIRX_REG(0x0008)
#define HDMI_RX_HDMI_MODE_RECOVER	HDMIRX_REG(0x0080)
#define HDMI_RX_HDMI_ERROR_PROTECT	HDMIRX_REG(0x0084)
#define HDMI_RX_HDMI_SYNC_CTRL		HDMIRX_REG(0x0090)
#define HDMI_RX_HDMI_CKM_EVLTM		HDMIRX_REG(0x0094)
#define HDMI_RX_HDMI_CKM_F		HDMIRX_REG(0x0098)
#define HDMI_RX_HDMI_RESMPL_CTRL	HDMIRX_REG(0x00a4)
#define HDMI_RX_HDMI_DCM_CTRL		HDMIRX_REG(0x00a8)
#define HDMI_RX_HDMI_STS		HDMIRX_REG(0x00bc)
#define HDMI_STS_HSYNC_POL		BIT(8)
#define HDMI_STS_VSYNC_POL		BIT(9)
#define HDMI_RX_HDCP_SETTINGS		HDMIRX_REG(0x00c4)
#define HDMI_RESERVED(x)		RK628_UPDATE(x, 13, 13)
#define HDMI_RESERVED_MASK		BIT(13)
#define FAST_I2C(x)			RK628_UPDATE(x, 12, 12)
#define FAST_I2C_MASK			BIT(12)
#define ONE_DOT_ONE(x)			RK628_UPDATE(x, 9, 9)
#define ONE_DOT_ONE_MASK		BIT(9)
#define FAST_REAUTH(x)			RK628_UPDATE(x, 8, 8)
#define FAST_REAUTH_MASK		BIT(8)
#define HDMI_RX_MD_HCTRL1		HDMIRX_REG(0x0140)
#define HDMI_RX_MD_HCTRL2		HDMIRX_REG(0x0144)
#define HDMI_RX_MD_HACT_PX		HDMIRX_REG(0x0150)
#define HDMI_RX_MD_VCTRL		HDMIRX_REG(0x0158)
#define HDMI_RX_MD_VAL			HDMIRX_REG(0x0168)
#define HDMI_RX_MD_VTH			HDMIRX_REG(0x016c)
#define HDMI_RX_MD_IL_POL		HDMIRX_REG(0x017c)
#define HDMI_RX_SNPS_PHYG3_CTRL		HDMIRX_REG(0x02c0)
#define HDMI_RX_I2CM_PHYG3_ADDRESS	HDMIRX_REG(0x02c8)
#define HDMI_RX_I2CM_PHYG3_DATAO	HDMIRX_REG(0x02cc)
#define HDMI_RX_I2CM_PHYG3_DATAI	HDMIRX_REG(0x02d0)
#define HDMI_RX_I2CM_PHYG3_OPERATION	HDMIRX_REG(0x02d4)
#define HDMI_RX_I2CM_PHYG3_MODE		HDMIRX_REG(0x02d8)
#define HDMI_RX_I2CM_PHYG3_SS_CNTS	HDMIRX_REG(0x02e0)
#define HDMI_RX_I2CM_PHYG3_FS_HCNT	HDMIRX_REG(0x02e4)
#define HDMI_RX_PDEC_CTRL		HDMIRX_REG(0x0300)
#define HDMI_RX_PDEC_ACRM_CTRL		HDMIRX_REG(0x0330)
#define HDMI_RX_PDEC_ERR_FILTER		HDMIRX_REG(0x033c)
#define HDMI_RX_PDEC_ASP_CTRL		HDMIRX_REG(0x0340)
#define HDMI_RX_PDEC_STS		HDMIRX_REG(0x0360)
#define HDMI_RX_PDEC_GCP_AVMUTE		HDMIRX_REG(0x0380)
#define PKTDEC_GCP_CD_MASK		GENMASK(7, 4)
#define HDMI_RX_PDEC_AVI_PB		HDMIRX_REG(0x03a4)
#define VIDEO_FORMAT_MASK		GENMASK(6, 5)
#define HDMI_RX_HDMI20_CONTROL		HDMIRX_REG(0x0800)
#define HDMI_RX_SCDC_I2CCONFIG		HDMIRX_REG(0x0804)
#define HDMI_RX_SCDC_CONFIG		HDMIRX_REG(0x0808)
#define HDMI_RX_CHLOCK_CONFIG		HDMIRX_REG(0x080c)
#define HDMI_RX_SCDC_REGS1		HDMIRX_REG(0x0824)
#define HDMI_RX_SCDC_WRDATA0		HDMIRX_REG(0x0860)
#define HDMI_RX_PDEC_ISTS		HDMIRX_REG(0x0f80)
#define AVI_RCV_ISTS			BIT(18)
#define HDMI_RX_PDEC_ICLR		HDMIRX_REG(0x0f88)
#define HDMI_RX_DMI_DISABLE_IF		HDMIRX_REG(0x0ff4)
#define VID_ENABLE_MASK			BIT(7)
#define VID_ENABLE(x)			RK628_UPDATE(x, 7, 7)

/* HDMI TX PHY registers used only to power down unused HDMITX block */
#define HDMI_PHY_SYS_CTL		0x070380
#define HDMI_PHY_CHG_PWR		0x070384

/* Combo TX PHY (LVDS TX PHY: 0x090000) */
#define COMBTXPHY_BASE			0x090000
#define COMBTXPHY_CON0			(COMBTXPHY_BASE + 0x0000)
#define SW_TX_IDLE_MASK			GENMASK(29, 20)
#define SW_TX_IDLE(x)			RK628_UPDATE(x, 29, 20)
#define SW_TX_PD_MASK			GENMASK(17, 8)
#define SW_TX_PD(x)			RK628_UPDATE(x, 17, 8)
#define SW_BUS_WIDTH_MASK		GENMASK(6, 5)
#define SW_BUS_WIDTH_7BIT		RK628_UPDATE(0x3, 6, 5)
#define SW_PD_PLL_MASK			BIT(4)
#define SW_PD_PLL			BIT(4)
#define SW_GVI_LVDS_EN_MASK		BIT(3)
#define SW_GVI_LVDS_EN			BIT(3)
#define SW_MIPI_DSI_EN_MASK		BIT(2)
#define SW_MODULEB_EN_MASK		BIT(1)
#define SW_MODULEB_EN			BIT(1)
#define SW_MODULEA_EN_MASK		BIT(0)
#define SW_MODULEA_EN			BIT(0)
#define COMBTXPHY_CON5			(COMBTXPHY_BASE + 0x0014)
#define SW_RATE(x)			RK628_UPDATE(x, 26, 24)
#define SW_REF_DIV(x)			RK628_UPDATE(x, 20, 16)
#define SW_PLL_FB_DIV(x)		RK628_UPDATE(x, 14, 10)
#define SW_PLL_FRAC_DIV(x)		RK628_UPDATE(x, 9, 0)
#define COMBTXPHY_CON7			(COMBTXPHY_BASE + 0x001c)
#define SW_TX_RTERM_MASK		GENMASK(22, 20)
#define SW_TX_RTERM(x)			RK628_UPDATE(x, 22, 20)
#define SW_TX_MODE_MASK			GENMASK(17, 16)
#define SW_TX_MODE(x)			RK628_UPDATE(x, 17, 16)
#define BYPASS_095V_LDO_MASK		BIT(3)
#define BYPASS_095V_LDO(x)		RK628_UPDATE(x, 3, 3)
#define TX_COM_VOLT_ADJ_MASK		GENMASK(2, 0)
#define TX_COM_VOLT_ADJ(x)		RK628_UPDATE(x, 2, 0)
#define COMBTXPHY_CON10			(COMBTXPHY_BASE + 0x0028)
#define TX7_CKDRV_EN			BIT(7)
#define TX2_CKDRV_EN			BIT(2)

/* Clock & Reset Unit (CRU: 0x0c0000) */
#define CRU_REG(x)			((x) + 0x0c0000)
#define CRU_CPLL_CON0			CRU_REG(0x0000)
#define PLL_BYPASS_MASK			BIT(15)
#define PLL_BYPASS(x)			RK628_HIWORD_UPDATE(x, 15, 15)
#define PLL_POSTDIV1_MASK		GENMASK(14, 12)
#define PLL_POSTDIV1(x)			RK628_HIWORD_UPDATE(x, 14, 12)
#define PLL_POSTDIV1_SHIFT		12
#define PLL_FBDIV_MASK			GENMASK(11, 0)
#define PLL_FBDIV(x)			RK628_HIWORD_UPDATE(x, 11, 0)
#define CRU_CPLL_CON1			CRU_REG(0x0004)
#define PLL_PD(x)			RK628_HIWORD_UPDATE(x, 13, 13)
#define PLL_DSMPD_MASK			BIT(12)
#define PLL_DSMPD(x)			RK628_HIWORD_UPDATE(x, 12, 12)
#define PLL_LOCK			BIT(10)
#define PLL_POSTDIV2_MASK		GENMASK(8, 6)
#define PLL_POSTDIV2(x)			RK628_HIWORD_UPDATE(x, 8, 6)
#define PLL_POSTDIV2_SHIFT		6
#define PLL_REFDIV_MASK			GENMASK(5, 0)
#define PLL_REFDIV(x)			RK628_HIWORD_UPDATE(x, 5, 0)
#define CRU_CPLL_CON2			CRU_REG(0x0008)
#define PLL_FRAC_MASK			GENMASK(23, 0)
#define CRU_GPLL_CON0			CRU_REG(0x0020)
#define CRU_MODE_CON00			CRU_REG(0x0060)
#define CLK_GPLL_MODE_MASK		BIT(2)
#define CLK_CPLL_MODE_MASK		BIT(0)
#define CRU_CLKSEL_CON00		CRU_REG(0x0080)
#define CRU_CLKSEL_CON02		CRU_REG(0x0088)
#define SCLK_VOP_SEL_MASK		BIT(9)
#define CLK_RX_READ_SEL_MASK		BIT(8)
#define CRU_CLKSEL_CON13		CRU_REG(0x00b4)
#define CRU_CLKSEL_CON14		CRU_REG(0x00b8)
#define CRU_SOFTRST_CON02		CRU_REG(0x0208)
#define CRU_MAX_REGISTER		CRU_REG(0x0210)

/* GPIO1 Bank (GPIO1_B0 = HDMIRX_HPD, bit 8) */
#define RK628_GPIO1_BASE		0x0e0000
#define GPIO_SWPORT_DR_L		0x00
#define GPIO_SWPORT_DDR_L		0x08
#define GPIO_VER_ID			0x78

#define RK628_REFCLK_RATE		24000000UL
#define RK628_MIN_HDMI_CLK_KHZ		25000U
#define RK628_MAX_HDMI_CLK_KHZ		297000U
#define RK628_MAX_LVDS_LINK_CLK_KHZ	100000U

#define COMBRX_MAX_ROUND		6
#define COMBRX_MAX_DATA_NUM		16
#define COMBRX_MAX_CHANNEL		3
#define COMBRX_CLK_DET_TRIES		10
#define COMBRX_ALIGN_CHECKS		100
#define COMBRX_STABLE_LOOPS		10
#define COMBRX_STABLE_THRESHOLD		6

enum rk628_input_mode {
	INPUT_MODE_HDMI = 0,
};

enum rk628_output_mode {
	OUTPUT_MODE_LVDS = 2,
	OUTPUT_MODE_HDMI = 3,
	OUTPUT_MODE_RGB = 16,
};

enum rk628_lvds_format {
	LVDS_FORMAT_VESA_24BIT = 0,
	LVDS_FORMAT_JEIDA_24BIT = 1,
	LVDS_FORMAT_JEIDA_18BIT = 2,
};

enum rk628_lvds_link_type {
	LVDS_SINGLE_LINK,
	LVDS_DUAL_LINK_ODD_EVEN_PIXELS,
	LVDS_DUAL_LINK_EVEN_ODD_PIXELS,
};

enum rk628_bus_format {
	RK628_BUS_FMT_RGB = 0,
	RK628_BUS_FMT_YUV422 = 1,
	RK628_BUS_FMT_YUV444 = 2,
	RK628_BUS_FMT_YUV420 = 3,
};

static const char * const rk628_supply_names[] = {
	"vdd",
	"vccio",
};

/*
 * RK628D COMBRXPHY hardware auto-CDR supported TMDS pixel clock rates (kHz),
 * indexed by register 0x16654[20:16].
 */
static const u32 rk628d_cdr_rates_khz[] = {
	25170,  27000,  33750,  40000,  59400,  65000,  68250,
	74250,  83500,  85500,  88750,  92812, 101000, 108000,
	119000, 135000, 148500, 162000, 297000,
};

struct rk628 {
	struct device *dev;
	struct regmap *regmap;
	struct regulator_bulk_data supplies[ARRAY_SIZE(rk628_supply_names)];
	struct gpio_desc *reset_gpio;
	struct clk *ref_clk;

	struct drm_bridge bridge;

	u32 version;
	enum rk628_lvds_link_type lvds_link_type;

	struct drm_display_mode src_mode;
	struct drm_display_mode dst_mode;
	enum rk628_bus_format input_fmt;
	bool powered;
};

static const struct regmap_range rk628_readable_ranges[] = {
	regmap_reg_range(0x000000, GRF_MAX_REGISTER),
	regmap_reg_range(COMBRX_REG(0x6600), COMBRX_REG(0x665b)),
	regmap_reg_range(COMBRX_REG(0x66a0), COMBRX_REG(0x66db)),
	regmap_reg_range(COMBRX_REG(0x66f0), COMBRX_REG(0x6790)),
	regmap_reg_range(HDMIRX_REG(0x0000), HDMIRX_REG(0x0008)),
	regmap_reg_range(HDMIRX_REG(0x0080), HDMIRX_REG(0x0084)),
	regmap_reg_range(HDMIRX_REG(0x0090), HDMIRX_REG(0x009c)),
	regmap_reg_range(HDMIRX_REG(0x00a4), HDMIRX_REG(0x00a8)),
	regmap_reg_range(HDMIRX_REG(0x00b4), HDMIRX_REG(0x00c4)),
	regmap_reg_range(HDMIRX_REG(0x0140), HDMIRX_REG(0x0150)),
	regmap_reg_range(HDMIRX_REG(0x0158), HDMIRX_REG(0x015c)),
	regmap_reg_range(HDMIRX_REG(0x0164), HDMIRX_REG(0x0170)),
	regmap_reg_range(HDMIRX_REG(0x017c), HDMIRX_REG(0x0180)),
	regmap_reg_range(HDMI_RX_I2CM_PHYG3_DATAI, HDMI_RX_I2CM_PHYG3_DATAI),
	regmap_reg_range(HDMI_RX_PDEC_CTRL, HDMI_RX_PDEC_CTRL),
	regmap_reg_range(HDMI_RX_PDEC_ACRM_CTRL, HDMI_RX_PDEC_ASP_CTRL),
	regmap_reg_range(HDMI_RX_PDEC_STS, HDMI_RX_PDEC_STS),
	regmap_reg_range(HDMI_RX_PDEC_GCP_AVMUTE, HDMI_RX_PDEC_GCP_AVMUTE),
	regmap_reg_range(HDMI_RX_PDEC_AVI_PB, HDMI_RX_PDEC_AVI_PB),
	regmap_reg_range(HDMI_RX_HDMI20_CONTROL, HDMI_RX_CHLOCK_CONFIG),
	regmap_reg_range(HDMIRX_REG(0x0820), HDMIRX_REG(0x0828)),
	regmap_reg_range(HDMI_RX_SCDC_WRDATA0, HDMI_RX_SCDC_WRDATA0),
	regmap_reg_range(HDMIRX_REG(0x0f80), HDMIRX_REG(0x0f84)),
	regmap_reg_range(HDMI_RX_DMI_DISABLE_IF, HDMI_RX_DMI_DISABLE_IF),
	regmap_reg_range(HDMI_PHY_SYS_CTL, HDMI_PHY_CHG_PWR),
	regmap_reg_range(COMBTXPHY_CON0, COMBTXPHY_CON10),
	regmap_reg_range(CRU_CPLL_CON0, CRU_REG(0x0050)),
	regmap_reg_range(CRU_MODE_CON00, CRU_MODE_CON00),
	regmap_reg_range(CRU_CLKSEL_CON00, CRU_REG(0x00d4)),
	regmap_reg_range(CRU_REG(0x0180), CRU_REG(0x0194)),
	regmap_reg_range(CRU_REG(0x0200), CRU_MAX_REGISTER),
	regmap_reg_range(RK628_GPIO1_BASE, RK628_GPIO1_BASE + GPIO_VER_ID),
};

static const struct regmap_access_table rk628_readable_table = {
	.yes_ranges = rk628_readable_ranges,
	.n_yes_ranges = ARRAY_SIZE(rk628_readable_ranges),
};

static const struct regmap_config rk628_regmap_config = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = 4,
	.max_register = RK628_GPIO1_BASE + GPIO_VER_ID,
	.reg_format_endian = REGMAP_ENDIAN_LITTLE,
	.val_format_endian = REGMAP_ENDIAN_LITTLE,
	.rd_table = &rk628_readable_table,
	.cache_type = REGCACHE_NONE,
};

static inline struct rk628 *bridge_to_rk628(struct drm_bridge *bridge)
{
	return container_of(bridge, struct rk628, bridge);
}

static int rk628_power_on(struct rk628 *rk628)
{
	int ret;

	if (rk628->powered)
		return 0;

	ret = clk_prepare_enable(rk628->ref_clk);
	if (ret) {
		dev_err(rk628->dev, "failed to enable reference clock: %d\n",
			ret);
		return ret;
	}

	ret = regulator_bulk_enable(ARRAY_SIZE(rk628->supplies),
				    rk628->supplies);
	if (ret) {
		dev_err(rk628->dev, "failed to enable power supplies: %d\n",
			ret);
		clk_disable_unprepare(rk628->ref_clk);
		return ret;
	}

	usleep_range(10000, 11000);
	gpiod_set_value_cansleep(rk628->reset_gpio, 0);
	usleep_range(10000, 11000);
	gpiod_set_value_cansleep(rk628->reset_gpio, 1);
	usleep_range(10000, 11000);
	gpiod_set_value_cansleep(rk628->reset_gpio, 0);
	usleep_range(10000, 11000);

	rk628->powered = true;

	return 0;
}

static void rk628_power_off(struct rk628 *rk628)
{
	if (!rk628->powered)
		return;

	gpiod_set_value_cansleep(rk628->reset_gpio, 1);
	regulator_bulk_disable(ARRAY_SIZE(rk628->supplies), rk628->supplies);
	clk_disable_unprepare(rk628->ref_clk);

	rk628->powered = false;
}

static void rk628_power_off_action(void *data)
{
	rk628_power_off(data);
}

static void rk628_hdmirx_hpd_ctrl(struct rk628 *rk628, bool assert_hpd)
{
	/* Configure GPIO1_B0 (offset 8) as output and drive HPD level */
	regmap_write(rk628->regmap, GRF_GPIO1AB_SEL_CON,
		     RK628_HIWORD_UPDATE(0, 8, 8));
	regmap_write(rk628->regmap, RK628_GPIO1_BASE + GPIO_SWPORT_DR_L,
		     RK628_HIWORD_UPDATE(assert_hpd ? 1 : 0, 8, 8));
	regmap_write(rk628->regmap, RK628_GPIO1_BASE + GPIO_SWPORT_DDR_L,
		     RK628_HIWORD_UPDATE(1, 8, 8));
}

static void rk628_pwr_consumption_init(struct rk628 *rk628)
{
	u32 mask, val;

	/* Set unused RGB/BT.1120 pins to GPIO input with pull-down */
	regmap_write(rk628->regmap, GRF_GPIO2AB_SEL_CON, 0xffff0000);
	regmap_write(rk628->regmap, GRF_GPIO2C_SEL_CON, 0xffff0000);
	regmap_write(rk628->regmap, GRF_GPIO3AB_SEL_CON, 0x010b0000);
	regmap_write(rk628->regmap, GRF_GPIO2C_P_CON, 0x003f0015);
	regmap_write(rk628->regmap, GRF_GPIO3A_P_CON, 0x00cc0044);

	if (rk628->version == RK628F_VERSION) {
		mask = SW_HDMITX_EN_MASK;
		val = SW_HDMITX_EN(1);
	} else {
		mask = SW_OUTPUT_MODE_MASK;
		val = SW_OUTPUT_MODE(OUTPUT_MODE_HDMI);
	}

	/* Power down unused HDMI TX PHY clock/data channels and bandgap */
	regmap_update_bits(rk628->regmap, GRF_SYSTEM_CON0, mask, val);
	regmap_write(rk628->regmap, HDMI_PHY_SYS_CTL, 0x17);
	regmap_write(rk628->regmap, HDMI_PHY_CHG_PWR, 0x00);
	regmap_update_bits(rk628->regmap, GRF_SYSTEM_CON0, mask, 0);
}

static void rk628_cru_init(struct rk628 *rk628)
{
	unsigned int val = 0;
	bool mcu_mode;

	regmap_read(rk628->regmap, GRF_SYSTEM_STATUS0, &val);
	mcu_mode = !(val & I2C_ONLY_FLAG);
	/*
	 * Unlike RK628D (which resets with CPLL and GPLL in 24 MHz slow mode),
	 * RK628F resets with CLK_CPLL_MODE (bit 0) and CLK_GPLL_MODE (bit 2)
	 * already in normal PLL mode (1), while only APLL (bit 4) resets to
	 * slow mode (0). RK628_HIWORD_UPDATE(1, 4, 4) switches bit 4 via its
	 * high-word write mask (BIT(20)) without clearing bits 0 and 2.
	 */
	if (mcu_mode || rk628->version >= RK628F_VERSION) {
		regmap_write(rk628->regmap, CRU_MODE_CON00,
			     RK628_HIWORD_UPDATE(1, 4, 4));
		return;
	}

	/*
	 * On RK628D in I2C-only mode, ping-pong pclk_logic between GPLL and
	 * CPLL while ramping both PLLs from slow mode so I2C register access
	 * remains clocked without glitching:
	 * 1. Stage GPLL at ~99 MHz, switch GPLL to normal mode, and move
	 *    pclk_logic onto GPLL / 4.
	 * 2. Stage CPLL at ~400 MHz, switch CPLL to normal mode, and move
	 *    pclk_logic onto CPLL / 12.
	 * 3. Program GPLL to 983.04 MHz, move pclk_logic onto GPLL / 12,
	 *    program CPLL to 1188 MHz, and park pclk_logic on CPLL / 12
	 *    (99 MHz).
	 */
	regmap_write(rk628->regmap, CRU_GPLL_CON0, 0xffff701d);
	usleep_range(1000, 1500);
	regmap_write(rk628->regmap, CRU_MODE_CON00, 0xffff0004);
	usleep_range(1000, 1500);
	regmap_write(rk628->regmap, CRU_CLKSEL_CON00, 0x00ff0080);
	regmap_write(rk628->regmap, CRU_CLKSEL_CON00, 0x00ff0083);
	regmap_write(rk628->regmap, CRU_CPLL_CON0, 0xffff3063);
	usleep_range(1000, 1500);
	regmap_write(rk628->regmap, CRU_MODE_CON00, 0xffff0005);
	usleep_range(1000, 1500);
	regmap_write(rk628->regmap, CRU_CLKSEL_CON00, 0x00ff0003);
	regmap_write(rk628->regmap, CRU_CLKSEL_CON00, 0x00ff000b);
	regmap_write(rk628->regmap, CRU_GPLL_CON0, 0xffff1028);
	usleep_range(1000, 1500);
	regmap_write(rk628->regmap, CRU_CLKSEL_CON00, 0x00ff008b);
	regmap_write(rk628->regmap, CRU_CPLL_CON0, 0xffff1063);
	usleep_range(1000, 1500);
	regmap_write(rk628->regmap, CRU_CLKSEL_CON00, 0x00ff000b);
}

static unsigned long rk628_cru_get_pll_rate(struct rk628 *rk628, bool is_gpll)
{
	unsigned int mode = 0, con0 = 0, con1 = 0, con2 = 0;
	unsigned long parent_rate = RK628_REFCLK_RATE;
	u32 postdiv1, fbdiv, dsmpd, postdiv2, refdiv, frac;
	u32 offset = is_gpll ? 0x20 : 0x00;
	u32 mode_mask = is_gpll ? CLK_GPLL_MODE_MASK : CLK_CPLL_MODE_MASK;
	u64 foutvco, foutpostdiv;

	if (rk628->ref_clk) {
		unsigned long clk_rate = clk_get_rate(rk628->ref_clk);

		if (clk_rate)
			parent_rate = clk_rate;
	}

	regmap_read(rk628->regmap, CRU_MODE_CON00, &mode);
	if (!(mode & mode_mask))
		return parent_rate;

	regmap_read(rk628->regmap, CRU_CPLL_CON0 + offset, &con0);
	regmap_read(rk628->regmap, CRU_CPLL_CON1 + offset, &con1);
	regmap_read(rk628->regmap, CRU_CPLL_CON2 + offset, &con2);

	if (con0 & PLL_BYPASS_MASK)
		return parent_rate;

	postdiv1 = (con0 & PLL_POSTDIV1_MASK) >> PLL_POSTDIV1_SHIFT;
	fbdiv = con0 & PLL_FBDIV_MASK;
	dsmpd = !!(con1 & PLL_DSMPD_MASK);
	postdiv2 = (con1 & PLL_POSTDIV2_MASK) >> PLL_POSTDIV2_SHIFT;
	refdiv = con1 & PLL_REFDIV_MASK;
	frac = con2 & PLL_FRAC_MASK;

	if (!refdiv || !postdiv1 || !postdiv2)
		return parent_rate;

	foutvco = div_u64((u64)parent_rate * fbdiv, refdiv);
	if (!dsmpd) {
		u64 frac_rate = div_u64((u64)parent_rate * frac, refdiv);

		foutvco += frac_rate >> 24;
	}

	foutpostdiv = div_u64(foutvco, postdiv1 * postdiv2);

	return (unsigned long)foutpostdiv;
}

static void rk628_cru_set_cpll_rate(struct rk628 *rk628, unsigned long rate)
{
	unsigned long fin = RK628_REFCLK_RATE;
	u8 postdiv1 = 1, postdiv2 = 1, refdiv = 1, dsmpd = 1;
	unsigned int val = 0;
	u64 fout = rate;
	u16 fbdiv = 0;
	u32 frac = 0;
	int ret;
	u8 r;

	if (!fout)
		return;

	if (rk628->ref_clk) {
		unsigned long clk_rate = clk_get_rate(rk628->ref_clk);

		if (clk_rate)
			fin = clk_rate;
	}

	regmap_write(rk628->regmap, CRU_CPLL_CON1, PLL_PD(1));

	if (fout < 600000000ULL) {
		u32 div = DIV_ROUND_UP_ULL(600000000ULL, fout);

		for (postdiv2 = 1; postdiv2 < 8; postdiv2++) {
			if (div % postdiv2)
				continue;
			postdiv1 = div / postdiv2;
			if (postdiv1 > 0 && postdiv1 < 8)
				break;
		}
		if (postdiv2 >= 8) {
			postdiv1 = min_t(u32, div, 7);
			postdiv2 = 1;
		}
		fout *= (u64)postdiv1 * postdiv2;
	}

	for (r = 1; r <= 24; r++) {
		u64 tmp, frac_rate;

		if (fin % r)
			continue;
		tmp = div_u64(fout * r, fin);
		if (tmp < 10 || tmp > 1600)
			continue;
		refdiv = r;
		fbdiv = tmp;
		tmp = div_u64((u64)fbdiv * fin, refdiv);
		frac_rate = fout - tmp;
		if (frac_rate) {
			tmp = div_u64((frac_rate * refdiv) << 24, fin);
			frac = tmp;
			dsmpd = 0;
		}
		break;
	}

	regmap_write(rk628->regmap, CRU_CPLL_CON0,
		     PLL_BYPASS(0) | PLL_POSTDIV1(postdiv1) | PLL_FBDIV(fbdiv));
	regmap_write(rk628->regmap, CRU_CPLL_CON1,
		     PLL_DSMPD(dsmpd) | PLL_POSTDIV2(postdiv2) |
		     PLL_REFDIV(refdiv));
	regmap_write(rk628->regmap, CRU_CPLL_CON2, frac);
	regmap_write(rk628->regmap, CRU_CPLL_CON1, PLL_PD(0));

	ret = regmap_read_poll_timeout(rk628->regmap, CRU_CPLL_CON1, val,
				       val & PLL_LOCK, 200, 10000);
	if (ret)
		dev_err(rk628->dev, "CPLL failed to lock: %d\n", ret);
}

static void rk628_cru_set_frac_clk(struct rk628 *rk628, unsigned int clksel_reg,
				   u32 sel_mask, unsigned long rate)
{
	unsigned long m = 0, n = 0, parent_rate;
	unsigned int val = 0;

	regmap_read(rk628->regmap, CRU_CLKSEL_CON02, &val);
	parent_rate = rk628_cru_get_pll_rate(rk628, !!(val & sel_mask));

	rational_best_approximation(rate, parent_rate,
				    GENMASK(15, 0), GENMASK(15, 0), &m, &n);
	regmap_write(rk628->regmap, clksel_reg, (m << 16) | n);
}

/* --- RK628D COMBRXPHY (HDMI RX PHY) --- */

static int rk628_combrxphy_try_clk_detect(struct rk628 *rk628)
{
	unsigned int val = 0;
	int i;

	regmap_read(rk628->regmap, COMBRX_REG(0x6630), &val);
	val &= ~0x09U;
	regmap_write(rk628->regmap, COMBRX_REG(0x6630), val);

	val |= BIT(24);
	regmap_write(rk628->regmap, COMBRX_REG(0x6630), val);

	/* Pulse analog and digital resets */
	regmap_update_bits(rk628->regmap, COMBRX_REG(0x66f0), BIT(8), 0);
	regmap_update_bits(rk628->regmap, COMBRX_REG(0x66f4), BIT(0), 0);
	regmap_update_bits(rk628->regmap, COMBRX_REG(0x66f0), BIT(8), BIT(8));
	regmap_update_bits(rk628->regmap, COMBRX_REG(0x66f4), BIT(0), BIT(0));

	/* Trigger auto FSM */
	regmap_update_bits(rk628->regmap, COMBRX_REG(0x66f0), 0x7, 0x5);
	regmap_update_bits(rk628->regmap, COMBRX_REG(0x66f0), 0x7, 0x4);

	for (i = 0; i < COMBRX_CLK_DET_TRIES; i++) {
		usleep_range(1000, 1500);
		regmap_read(rk628->regmap, COMBRX_REG(0x6654), &val);
		if ((val & 0xf0000000U) == 0x80000000U)
			return 0;
	}

	return -ETIMEDOUT;
}

static void rk628_combrxphy_reorder_round(const u32 *data, u32 *data_in)
{
	static const u8 perm[COMBRX_MAX_DATA_NUM] = {
		0, 7, 13, 14, 15, 1, 2, 3, 4, 5, 6, 8, 9, 10, 11, 12
	};
	int i;

	for (i = 0; i < COMBRX_MAX_DATA_NUM; i++)
		data_in[i] = data[perm[i]];
}

static void rk628_combrxphy_score_round(const u32 *data_in, u32 *max_zero,
					u32 *max_val, int n)
{
	u32 cnt = 0, max_v = 0;
	int i;

	for (i = 0; i < COMBRX_MAX_DATA_NUM; i++) {
		if (max_v < data_in[i])
			max_v = data_in[i];
		if (data_in[i] == 0)
			cnt += 200;
		else if (data_in[i] < 100)
			cnt += 100 - data_in[i];
	}

	max_zero[n] = (cnt >= 3200) ? 0 : cnt;
	max_val[n] = max_v;
}

static u32 rk628_combrxphy_pick_round(const u32 *rd_max_zero,
				      const u32 *rd_max_val)
{
	u32 best_rd = 0, max_z = 0, max_v = 0;
	int i;

	for (i = 0; i < COMBRX_MAX_ROUND; i++) {
		if (rd_max_zero[i] > max_z ||
		    (rd_max_zero[i] == max_z && rd_max_val[i] > max_v)) {
			max_z = rd_max_zero[i];
			max_v = rd_max_val[i];
			best_rd = i;
		}
	}

	return best_rd;
}

static void rk628_combrxphy_set_equ_gain(struct rk628 *rk628,
					 u32 ch0, u32 ch1, u32 ch2)
{
	u32 val = ((ch1 & 0xf) << 20) | ((ch0 & 0xf) << 16) |
		  ((ch2 & 0xf) << 8);

	regmap_update_bits(rk628->regmap, COMBRX_REG(0x6618), 0x00ff0f00U, val);
}

static void rk628_combrxphy_start_sample_edge(struct rk628 *rk628)
{
	regmap_update_bits(rk628->regmap, COMBRX_REG(0x66f0), 0x0e00U, 0);
	regmap_update_bits(rk628->regmap, COMBRX_REG(0x66f0), 0x0e00U,
			   0x7U << 9);
}

static void rk628_combrxphy_sample_edge(struct rk628 *rk628, u32 cdr_mode,
					u32 frame_pixels)
{
	u32 round_max_zero[COMBRX_MAX_CHANNEL][COMBRX_MAX_ROUND] = { };
	u32 round_max_val[COMBRX_MAX_CHANNEL][COMBRX_MAX_ROUND] = { };
	u32 data[COMBRX_MAX_DATA_NUM], data_in[COMBRX_MAX_DATA_NUM];
	u32 ch_round[COMBRX_MAX_CHANNEL];
	u32 dc_gain, rd_offset, edge;
	int ch, i;
	u32 n;

	for (ch = 0; ch < COMBRX_MAX_CHANNEL; ch++)
		regmap_update_bits(rk628->regmap, COMBRX_REG(0x6634),
				   0xfU << ((ch + 1) * 4), 0);

	for (ch = 0; ch < COMBRX_MAX_CHANNEL; ch++) {
		regmap_update_bits(rk628->regmap, COMBRX_REG(0x6700), 0x3U, ch);
		regmap_update_bits(rk628->regmap, COMBRX_REG(0x6730),
				   0xffffU, 0x1U);
	}

	if (cdr_mode < 16) {
		dc_gain = 0;
		rd_offset = 0;
	} else if (cdr_mode < 18) {
		dc_gain = 1;
		rd_offset = 0;
	} else {
		dc_gain = 3;
		rd_offset = 2;
	}

	edge = frame_pixels ? frame_pixels : (2200U * 1125U);
	for (ch = 0; ch < COMBRX_MAX_CHANNEL; ch++) {
		regmap_update_bits(rk628->regmap, COMBRX_REG(0x6700), 0x3U, ch);
		regmap_write(rk628->regmap, COMBRX_REG(0x6708), edge);
	}

	regmap_update_bits(rk628->regmap, COMBRX_REG(0x661c), 0x00f0f0f0U,
			   (dc_gain << 20) | (dc_gain << 12) | (dc_gain << 4));

	for (n = rd_offset; n < rd_offset + COMBRX_MAX_ROUND; n++) {
		rk628_combrxphy_set_equ_gain(rk628, n, n, n);
		rk628_combrxphy_start_sample_edge(rk628);
		msleep(41);

		for (ch = 0; ch < COMBRX_MAX_CHANNEL; ch++) {
			regmap_update_bits(rk628->regmap, COMBRX_REG(0x6700),
					   0x3U, ch);
			for (i = 0; i < COMBRX_MAX_DATA_NUM; i++)
				regmap_read(rk628->regmap,
					    COMBRX_REG(0x6740 + i * 4),
					    &data[i]);

			rk628_combrxphy_reorder_round(data, data_in);
			rk628_combrxphy_score_round(data_in,
						    round_max_zero[ch],
						    round_max_val[ch],
						    n - rd_offset);
		}
	}

	for (ch = 0; ch < COMBRX_MAX_CHANNEL; ch++)
		ch_round[ch] = rk628_combrxphy_pick_round(round_max_zero[ch],
							  round_max_val[ch]) +
			       rd_offset;

	rk628_combrxphy_set_equ_gain(rk628, ch_round[0], ch_round[1],
				     ch_round[2]);
	rk628_combrxphy_start_sample_edge(rk628);
	msleep(41);
}

static int rk628d_combrxphy_power_on(struct rk628 *rk628)
{
	u32 cdr_mode, cdr_data, cdr_min, cdr_max, pll_man, tmds_kbps;
	unsigned int val = 0, data_a = 0, data_b = 0;
	u32 frame_pixels = rk628->src_mode.htotal * rk628->src_mode.vtotal;
	int i, j, count = 0;
	u32 state;

	for (i = 0; i < COMBRX_CLK_DET_TRIES; i++) {
		if (rk628_combrxphy_try_clk_detect(rk628) == 0)
			break;
		usleep_range(1000, 1500);
	}

	regmap_read(rk628->regmap, COMBRX_REG(0x6654), &val);
	state = (val >> 28) & 0xf;

	regmap_read(rk628->regmap, COMBRX_REG(0x6620), &val);
	if (i == COMBRX_CLK_DET_TRIES ||
	    !(val & 0x7f000000U) || !(val & 0x007f0000U) ||
	    !(val & 0x00007f00U) || !(val & 0x0000007fU)) {
		regmap_write(rk628->regmap, COMBRX_REG(0x6620), 0x66666666U);
		regmap_update_bits(rk628->regmap, COMBRX_REG(0x6604),
				   BIT(31), BIT(31));
		usleep_range(1000, 1500);
	}

	for (j = 0; j < COMBRX_STABLE_LOOPS; j++) {
		cdr_min = U32_MAX;
		cdr_max = 0;
		for (i = 0; i < COMBRX_CLK_DET_TRIES; i++) {
			regmap_read(rk628->regmap, COMBRX_REG(0x6654), &val);
			cdr_data = val & 0xffffU;
			cdr_min = min(cdr_min, cdr_data);
			cdr_max = max(cdr_max, cdr_data);
			usleep_range(50, 80);
		}
		if ((cdr_max - cdr_min) <= COMBRX_STABLE_THRESHOLD &&
		    cdr_min >= 60)
			break;
	}

	if (j == COMBRX_STABLE_LOOPS) {
		if (state == 4) {
			regmap_update_bits(rk628->regmap, COMBRX_REG(0x6628),
					   BIT(31), BIT(31));
		} else {
			dev_err(rk628->dev, "HDMI RX clock not stable\n");
			return -ETIMEDOUT;
		}
	}

	regmap_read(rk628->regmap, COMBRX_REG(0x6654), &val);
	cdr_mode = (val >> 16) & 0x1fU;
	if (cdr_mode >= ARRAY_SIZE(rk628d_cdr_rates_khz)) {
		dev_err(rk628->dev, "unsupported COMBRXPHY CDR mode: 0x%x\n",
			cdr_mode);
		return -EINVAL;
	}

	regmap_write(rk628->regmap, COMBRX_REG(0x662c), 0x01000500U);
	regmap_write(rk628->regmap, COMBRX_REG(0x66a8), 0x0000c600U);

	tmds_kbps = rk628d_cdr_rates_khz[cdr_mode] * 10U;
	if (tmds_kbps < 400000)
		pll_man = 0x7960c;
	else if (tmds_kbps < 600000)
		pll_man = 0x7750c;
	else if (tmds_kbps < 800000)
		pll_man = 0x7964c;
	else if (tmds_kbps < 1000000)
		pll_man = 0x7754c;
	else if (tmds_kbps < 1600000)
		pll_man = 0x7a108;
	else if (tmds_kbps < 2400000)
		pll_man = 0x73588;
	else if (tmds_kbps < 3400000)
		pll_man = 0x7a108;
	else
		pll_man = 0x7f0c8;

	regmap_write(rk628->regmap, COMBRX_REG(0x6630), pll_man);

	rk628_combrxphy_sample_edge(rk628, cdr_mode, frame_pixels);

	/* Reset and enable RX input FIFO */
	regmap_write(rk628->regmap, COMBRX_REG(0x66a0), 0x00000003U);
	regmap_write(rk628->regmap, COMBRX_REG(0x66b0), 0x00080060U);
	regmap_write(rk628->regmap, COMBRX_REG(0x66a0), 0x00000083U);
	regmap_write(rk628->regmap, COMBRX_REG(0x66b0), 0x00380060U);
	regmap_update_bits(rk628->regmap, COMBRX_REG(0x66ac),
			   GENMASK(31, 24), RK628_UPDATE(0x22, 31, 24));
	usleep_range(6000, 7000);

	/*
	 * Run the full ~100 ms alignment sampling window after RX input FIFO
	 * reset deassertion so all three TMDS data channels settle reliably.
	 */
	for (i = 0; i < COMBRX_ALIGN_CHECKS; i++) {
		usleep_range(1000, 1300);
		regmap_read(rk628->regmap, COMBRX_REG(0x66b4), &data_a);
		regmap_read(rk628->regmap, COMBRX_REG(0x66b8), &data_b);
		if ((data_a & 0x00ff00ffU) == 0x00ff00ffU &&
		    (data_b & 0xffU) == 0xffU)
			count++;
	}

	if (!count) {
		dev_err(rk628->dev, "HDMI RX channel alignment failed\n");
		return -EIO;
	}

	return 0;
}

/* --- RK628F Synopsys Gen3 HDMI RX PHY --- */

static void rk628f_hdmirx_phy_write(struct rk628 *rk628, u32 offset, u32 val)
{
	regmap_write(rk628->regmap, HDMI_RX_I2CM_PHYG3_ADDRESS, offset);
	regmap_write(rk628->regmap, HDMI_RX_I2CM_PHYG3_DATAO, val);
	regmap_write(rk628->regmap, HDMI_RX_I2CM_PHYG3_OPERATION, 1);
}

static void rk628f_hdmirx_phy_power_on(struct rk628 *rk628)
{
	regmap_write(rk628->regmap, GRF_SW_HDMIRXPHY_CRTL, 0x17);
	usleep_range(20, 30);
	regmap_write(rk628->regmap, GRF_SW_HDMIRXPHY_CRTL, 0x15);

	regmap_write(rk628->regmap, HDMI_RX_SNPS_PHYG3_CTRL, 0);
	regmap_write(rk628->regmap, HDMI_RX_I2CM_PHYG3_SS_CNTS, 0x018c01d2);
	regmap_write(rk628->regmap, HDMI_RX_I2CM_PHYG3_FS_HCNT, 0x003c0081);
	regmap_write(rk628->regmap, HDMI_RX_I2CM_PHYG3_MODE, 1);
	regmap_write(rk628->regmap, GRF_SW_HDMIRXPHY_CRTL, 0x11);

	rk628f_hdmirx_phy_write(rk628, 0x02, 0x1860);
	rk628f_hdmirx_phy_write(rk628, 0x03, 0x0060);
	rk628f_hdmirx_phy_write(rk628, 0x27, 0x1c94);
	rk628f_hdmirx_phy_write(rk628, 0x28, 0x3713);
	rk628f_hdmirx_phy_write(rk628, 0x29, 0x24da);
	rk628f_hdmirx_phy_write(rk628, 0x2a, 0x5492);
	rk628f_hdmirx_phy_write(rk628, 0x2b, 0x4b0d);
	rk628f_hdmirx_phy_write(rk628, 0x2d, 0x008c);
	rk628f_hdmirx_phy_write(rk628, 0x2e, 0x0001);
	rk628f_hdmirx_phy_write(rk628, 0x0e, 0x0008);

	regmap_write(rk628->regmap, GRF_SW_HDMIRXPHY_CRTL, 0x14);
}

static void rk628f_hdmirx_phy_prepclk_cfg(struct rk628 *rk628)
{
	unsigned int avi = 0, gcp = 0;
	bool is_8bit = false;

	regmap_read(rk628->regmap, HDMI_RX_PDEC_AVI_PB, &avi);
	if (((avi & VIDEO_FORMAT_MASK) >> 5) == 3)
		is_8bit = true;

	regmap_read(rk628->regmap, HDMI_RX_PDEC_GCP_AVMUTE, &gcp);
	if (((gcp & PKTDEC_GCP_CD_MASK) >> 4) == 5)
		is_8bit = true;

	rk628f_hdmirx_phy_write(rk628, 0x03, is_8bit ? 0x0000 : 0x0060);
}

/* --- HDMI RX Controller --- */

static void rk628_hdmirx_pre_init(struct rk628 *rk628)
{
	/* HDMIRX DDC/HPD IOMUX, disable I2S output */
	regmap_write(rk628->regmap, GRF_GPIO1AB_SEL_CON,
		     RK628_HIWORD_UPDATE(0x7, 10, 8));
	regmap_write(rk628->regmap, GRF_GPIO1AB_SEL_CON,
		     RK628_HIWORD_UPDATE(0, 0, 0));
	regmap_write(rk628->regmap, GRF_GPIO3AB_SEL_CON,
		     RK628_HIWORD_UPDATE(1, 14, 14));

	regmap_update_bits(rk628->regmap, GRF_SYSTEM_CON0,
			   SW_OUTPUT_RGB_MODE_MASK | SW_INPUT_MODE_MASK |
			   SW_I2S_DATA_OEN_MASK,
			   SW_OUTPUT_RGB_MODE(OUTPUT_MODE_RGB >> 3) |
			   SW_INPUT_MODE(INPUT_MODE_HDMI) |
			   SW_I2S_DATA_OEN(1));

	regmap_write(rk628->regmap, HDMI_RX_PDEC_ICLR, AVI_RCV_ISTS);
	regmap_write(rk628->regmap, HDMI_RX_SCDC_CONFIG, 0x00000001);
	rk628_hdmirx_hpd_ctrl(rk628, true);
}

static void rk628_hdmirx_ctrl_enable(struct rk628 *rk628)
{
	/* Pulse presetn_hdmirx and resetn_hdmirx_pon */
	regmap_write(rk628->regmap, CRU_SOFTRST_CON02, 0x00040004);
	regmap_write(rk628->regmap, CRU_SOFTRST_CON02, 0x10001000);
	usleep_range(20, 40);
	regmap_write(rk628->regmap, CRU_SOFTRST_CON02, 0x00040000);
	regmap_write(rk628->regmap, CRU_SOFTRST_CON02, 0x10000000);
	usleep_range(20, 40);

	regmap_update_bits(rk628->regmap, GRF_SYSTEM_CON0,
			   SW_INPUT_MODE_MASK, SW_INPUT_MODE(INPUT_MODE_HDMI));

	regmap_write(rk628->regmap, HDMI_RX_HDMI20_CONTROL, 0x10001f11);
	regmap_write(rk628->regmap, HDMI_RX_HDMI_TIMER_CTRL, 0x00000a78);
	regmap_write(rk628->regmap, HDMI_RX_HDMI_MODE_RECOVER, 0x00000021);
	regmap_write(rk628->regmap, HDMI_RX_PDEC_CTRL, 0xbfff8011);
	regmap_write(rk628->regmap, HDMI_RX_PDEC_ASP_CTRL, 0x00000040);
	regmap_write(rk628->regmap, HDMI_RX_HDMI_RESMPL_CTRL, 0x00000001);
	regmap_write(rk628->regmap, HDMI_RX_HDMI_SYNC_CTRL, 0x00000014);
	regmap_write(rk628->regmap, HDMI_RX_PDEC_ERR_FILTER, 0x00000008);
	regmap_write(rk628->regmap, HDMI_RX_SCDC_I2CCONFIG, 0x01000000);
	regmap_write(rk628->regmap, HDMI_RX_SCDC_CONFIG, 0x00000001);
	regmap_write(rk628->regmap, HDMI_RX_SCDC_WRDATA0, 0xabcdef01);
	regmap_write(rk628->regmap, HDMI_RX_CHLOCK_CONFIG, 0x0030c15c);
	regmap_write(rk628->regmap, HDMI_RX_HDMI_ERROR_PROTECT, 0x000d0c98);
	regmap_write(rk628->regmap, HDMI_RX_MD_HCTRL1, 0x00000010);
	regmap_write(rk628->regmap, HDMI_RX_MD_HCTRL2,
		     rk628->version == RK628D_VERSION ?
		     0x00001738 : 0x0000173a);
	regmap_write(rk628->regmap, HDMI_RX_MD_VCTRL, 0x00000002);
	regmap_write(rk628->regmap, HDMI_RX_MD_VTH, 0x0000073a);
	regmap_write(rk628->regmap, HDMI_RX_MD_IL_POL, 0x00000004);
	regmap_write(rk628->regmap, HDMI_RX_PDEC_ACRM_CTRL, 0x00000000);
	regmap_write(rk628->regmap, HDMI_RX_HDMI_DCM_CTRL, 0x00040414);
	regmap_write(rk628->regmap, HDMI_RX_HDMI_CKM_EVLTM, 0x00103e70);
	regmap_write(rk628->regmap, HDMI_RX_HDMI_CKM_F, 0x0c1c0b54);
	regmap_write(rk628->regmap, HDMI_RX_HDMI_RESMPL_CTRL, 0x00000001);

	regmap_update_bits(rk628->regmap, HDMI_RX_HDCP_SETTINGS,
			   HDMI_RESERVED_MASK | FAST_I2C_MASK |
			   ONE_DOT_ONE_MASK | FAST_REAUTH_MASK,
			   HDMI_RESERVED(1) | FAST_I2C(0) |
			   ONE_DOT_ONE(1) | FAST_REAUTH(1));
}

static void rk628_hdmirx_detect_format(struct rk628 *rk628)
{
	unsigned int ists = 0, format = 0, prev = 0;
	int i, stable = 0;

	rk628->input_fmt = RK628_BUS_FMT_RGB;

	regmap_read(rk628->regmap, HDMI_RX_PDEC_ISTS, &ists);
	if (!(ists & AVI_RCV_ISTS))
		return;

	for (i = 0; i < 10; i++) {
		regmap_read(rk628->regmap, HDMI_RX_PDEC_AVI_PB, &format);
		if (format && format == prev) {
			if (++stable >= 2)
				break;
		} else {
			stable = 0;
			prev = format;
		}
		usleep_range(5000, 7000);
	}

	switch ((prev & VIDEO_FORMAT_MASK) >> 5) {
	case 1:
		rk628->input_fmt = RK628_BUS_FMT_YUV422;
		break;
	case 2:
		rk628->input_fmt = RK628_BUS_FMT_YUV444;
		break;
	case 3:
		rk628->input_fmt = RK628_BUS_FMT_YUV420;
		break;
	default:
		rk628->input_fmt = RK628_BUS_FMT_RGB;
		break;
	}

	regmap_write(rk628->regmap, HDMI_RX_PDEC_ICLR, AVI_RCV_ISTS);
}

/*
 * Note: The RK628 HDMI receiver requires true HDMI TMDS framing (video/data
 * island preambles and guard bands) to lock symbol alignment and color depth;
 * raw DVI TMDS signalling is not supported by the hardware.
 */
static int rk628_hdmirx_enable(struct rk628 *rk628)
{
	unsigned int status = 0, hact = 0, vact = 0, sts = 0;
	int i, ret;

	rk628_hdmirx_ctrl_enable(rk628);

	if (rk628->version == RK628D_VERSION) {
		ret = rk628d_combrxphy_power_on(rk628);
		if (ret)
			return ret;
	} else {
		rk628f_hdmirx_phy_power_on(rk628);
	}

	for (i = 0; i < 20; i++) {
		msleep(30);
		regmap_read(rk628->regmap, HDMI_RX_SCDC_REGS1, &status);
		regmap_read(rk628->regmap, HDMI_RX_MD_HACT_PX, &hact);
		regmap_read(rk628->regmap, HDMI_RX_MD_VAL, &vact);
		hact &= 0xffffU;
		vact &= 0xffffU;

		if ((status & 0xfffU) == 0xf00U && hact && vact)
			break;
	}

	if ((status & 0xfffU) != 0xf00U || !hact || !vact) {
		dev_err(rk628->dev,
			"HDMI RX failed to lock (status=0x%x, %ux%u)\n",
			status, hact, vact);
		return -ETIMEDOUT;
	}

	/* Update sync polarity flags from the live received HDMI stream */
	regmap_read(rk628->regmap, HDMI_RX_HDMI_STS, &sts);
	rk628->src_mode.flags &= ~(DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NHSYNC |
				   DRM_MODE_FLAG_PVSYNC | DRM_MODE_FLAG_NVSYNC);
	rk628->src_mode.flags |= (sts & HDMI_STS_HSYNC_POL) ?
				 DRM_MODE_FLAG_PHSYNC : DRM_MODE_FLAG_NHSYNC;
	rk628->src_mode.flags |= (sts & HDMI_STS_VSYNC_POL) ?
				 DRM_MODE_FLAG_PVSYNC : DRM_MODE_FLAG_NVSYNC;

	rk628_hdmirx_detect_format(rk628);

	if (rk628->version != RK628D_VERSION) {
		unsigned long cpll_target;

		rk628f_hdmirx_phy_prepclk_cfg(rk628);
		cpll_target = div_u64(1188000000ULL,
				      rk628->src_mode.clock * 1000UL) *
			      rk628->src_mode.clock * 1000UL;
		rk628_cru_set_cpll_rate(rk628, cpll_target);
		msleep(20);
	}

	regmap_update_bits(rk628->regmap, HDMI_RX_DMI_DISABLE_IF,
			   VID_ENABLE_MASK, VID_ENABLE(1));

	return 0;
}

/* --- Post-processor (CRU, Scaler / Timing Generator, CSC) --- */

static void rk628_calc_dsp_frm_hst_vst(const struct drm_display_mode *src,
				       const struct drm_display_mode *dst,
				       u32 *dsp_frame_hst, u32 *dsp_frame_vst)
{
	u32 src_hsync = src->hsync_end - src->hsync_start;
	u32 src_hbp = src->htotal - src->hsync_end;
	u32 src_vsync = src->vsync_end - src->vsync_start;
	u32 src_vbp = src->vtotal - src->vsync_end;
	u32 dst_hsync = dst->hsync_end - dst->hsync_start;
	u32 dst_hbp = dst->htotal - dst->hsync_end;
	u32 dst_vsync = dst->vsync_end - dst->vsync_start;
	u32 dst_vbp = dst->vtotal - dst->vsync_end;
	u32 src_pixclock = div_u64(1000000000ULL, src->clock);
	u32 dst_pixclock = div_u64(1000000000ULL, dst->clock);
	u32 bp_in, bp_out, v_scale_ratio, rem, x;
	u64 t_bp_in, t_bp_out, t_delta, tin, t_frm_st;

	bp_in = (src_vbp + src_vsync) * src->htotal + src_hsync + src_hbp;
	bp_out = (dst_vbp + dst_vsync) * dst->htotal + dst_hsync + dst_hbp;

	t_bp_in = (u64)bp_in * src_pixclock;
	t_bp_out = (u64)bp_out * dst_pixclock;
	tin = (u64)src->vtotal * src->htotal * src_pixclock;

	v_scale_ratio = dst->vdisplay ? (src->vdisplay / dst->vdisplay) : 1;
	x = 5;

	do {
		bool wrapped = false;

		t_delta = (u64)(v_scale_ratio <= 2 ? x : 12) *
			  src->htotal * src_pixclock;

		if (t_bp_in + t_delta > t_bp_out) {
			t_frm_st = t_bp_in + t_delta - t_bp_out;
		} else {
			t_frm_st = tin - (t_bp_out - (t_bp_in + t_delta));
			wrapped = true;
		}

		t_frm_st = div_u64(t_frm_st, src_pixclock);
		t_frm_st = div_u64_rem(t_frm_st, src->htotal, &rem);
		if (!wrapped && t_frm_st >= 2 && t_frm_st < src->vtotal)
			break;
		x++;
	} while (x < 12);

	if (t_bp_in + t_delta <= t_bp_out || t_frm_st < 2) {
		if (src->vdisplay > 480 && src->hdisplay > 480)
			t_frm_st = 4;
	}

	*dsp_frame_hst = rem;
	*dsp_frame_vst = (u32)t_frm_st;
}

static void rk628_post_process_csc(struct rk628 *rk628)
{
	/*
	 * RK628F VOP2-style CSC_13BIT_DEPTH (CSC_BT709L_13BIT): BT.709
	 * limited-range YCbCr -> full-range RGB in 13-bit signed Q3.10
	 * fixed-point (1.0 = 1024).
	 */
	static const s16 y2r_bt709[3][3] = {
		{ 1196,    0, 1841 },
		{ 1196, -219, -547 },
		{ 1196, 2169,    0 },
	};
	static const s32 y2r_bt709_dc[3] = { -995, 308, -1159 };

	if (rk628->input_fmt == RK628_BUS_FMT_RGB) {
		regmap_write(rk628->regmap, GRF_CSC_CTRL_CON,
			     SW_R2Y_EN(0) | SW_Y2R_EN(0) |
			     SW_FROM_CSC_MATRIX_EN(0));
		return;
	}

	if (rk628->version == RK628D_VERSION) {
		regmap_write(rk628->regmap, GRF_CSC_CTRL_CON,
			     SW_R2Y_EN(0) | SW_Y2R_EN(1));
		return;
	}

	regmap_write(rk628->regmap, GRF_CSC_MATRIX_COE01_COE00,
		     ((u16)y2r_bt709[0][1] << 16) | (u16)y2r_bt709[0][0]);
	regmap_write(rk628->regmap, GRF_CSC_MATRIX_COE10_COE02,
		     ((u16)y2r_bt709[1][0] << 16) | (u16)y2r_bt709[0][2]);
	regmap_write(rk628->regmap, GRF_CSC_MATRIX_COE12_COE11,
		     ((u16)y2r_bt709[1][2] << 16) | (u16)y2r_bt709[1][1]);
	regmap_write(rk628->regmap, GRF_CSC_MATRIX_COE21_COE20,
		     ((u16)y2r_bt709[2][1] << 16) | (u16)y2r_bt709[2][0]);
	regmap_write(rk628->regmap, GRF_CSC_MATRIX_COE22,
		     (u16)y2r_bt709[2][2]);
	regmap_write(rk628->regmap, GRF_CSC_MATRIX_OFFSET0, y2r_bt709_dc[0]);
	regmap_write(rk628->regmap, GRF_CSC_MATRIX_OFFSET1, y2r_bt709_dc[1]);
	regmap_write(rk628->regmap, GRF_CSC_MATRIX_OFFSET2, y2r_bt709_dc[2]);
	regmap_write(rk628->regmap, GRF_CSC_CTRL_CON,
		     SW_Y2R_MODE(0) | SW_FROM_CSC_MATRIX_EN(1));
}

static void rk628_post_process_enable(struct rk628 *rk628)
{
	struct drm_display_mode *src = &rk628->src_mode;
	struct drm_display_mode *dst = &rk628->dst_mode;
	u32 dst_hsync = dst->hsync_end - dst->hsync_start;
	u32 dst_hbp = dst->htotal - dst->hsync_end;
	u32 dst_vsync = dst->vsync_end - dst->vsync_start;
	u32 dst_vbp = dst->vtotal - dst->vsync_end;
	u32 dsp_hact_st = dst_hsync + dst_hbp;
	u32 dsp_hact_end = dsp_hact_st + dst->hdisplay;
	u32 dsp_vact_st = dst_vsync + dst_vbp;
	u32 dsp_vact_end = dsp_vact_st + dst->vdisplay;
	u32 scl_hor_mode = 0, scl_ver_mode = 0;
	u32 scl_h_factor = 0, scl_v_factor = 0;
	u32 dsp_frame_hst, dsp_frame_vst;
	u64 src_rate_hz, dst_rate_hz;
	u32 pol;

	src_rate_hz = (u64)src->clock * 1000ULL;
	dst_rate_hz = div_u64(src_rate_hz * dst->htotal * dst->vtotal,
			      (u64)src->htotal * src->vtotal);
	dst->clock = div_u64(dst_rate_hz, 1000);

	rk628_cru_set_frac_clk(rk628, CRU_CLKSEL_CON14, CLK_RX_READ_SEL_MASK,
			       (unsigned long)src_rate_hz);
	rk628_cru_set_frac_clk(rk628, CRU_CLKSEL_CON13, SCLK_VOP_SEL_MASK,
			       (unsigned long)dst_rate_hz);

	pol = SW_VSYNC_POL(!!(src->flags & DRM_MODE_FLAG_PVSYNC)) |
	      SW_HSYNC_POL(!!(src->flags & DRM_MODE_FLAG_PHSYNC));
	regmap_update_bits(rk628->regmap, GRF_SYSTEM_CON0,
			   SW_VSYNC_POL_MASK | SW_HSYNC_POL_MASK, pol);

	rk628_calc_dsp_frm_hst_vst(src, dst, &dsp_frame_hst, &dsp_frame_vst);

	/*
	 * Both Q2.14 (<< 14) downscale formulas correspond to bilinear
	 * downscale mode 0 (SCL_*_DOWN_MODE(0)); mode 1 uses Q0.16
	 * reciprocal factors ((dst << 16) / (src - 1)).
	 */
	if (src->hdisplay > dst->hdisplay) {
		scl_hor_mode = 2;
		if ((src->hdisplay - 1) / (dst->hdisplay - 1) > 2)
			scl_h_factor = ((u32)(src->hdisplay - 1) << 14) /
				       (dst->hdisplay - 1);
		else
			scl_h_factor = ((u32)(src->hdisplay - 2) << 14) /
				       (dst->hdisplay - 1);
	} else if (src->hdisplay < dst->hdisplay) {
		scl_hor_mode = 1;
		scl_h_factor = ((u32)(src->hdisplay - 1) << 16) /
			       (dst->hdisplay - 1);
	}

	if (src->vdisplay > dst->vdisplay) {
		scl_ver_mode = 2;
		if ((src->vdisplay - 1) / (dst->vdisplay - 1) > 2)
			scl_v_factor = ((u32)(src->vdisplay - 1) << 14) /
				       (dst->vdisplay - 1);
		else
			scl_v_factor = ((u32)(src->vdisplay - 2) << 14) /
				       (dst->vdisplay - 1);
	} else if (src->vdisplay < dst->vdisplay) {
		scl_ver_mode = 1;
		scl_v_factor = ((u32)(src->vdisplay - 1) << 16) /
			       (dst->vdisplay - 1);
	}

	regmap_update_bits(rk628->regmap, GRF_RGB_DEC_CON0, SW_HRES_MASK,
			   SW_HRES(src->hdisplay));
	regmap_write(rk628->regmap, GRF_SCALER_CON0,
		     SCL_VER_DOWN_MODE(0) | SCL_HOR_DOWN_MODE(0) |
		     SCL_VER_MODE(scl_ver_mode) | SCL_HOR_MODE(scl_hor_mode));
	regmap_write(rk628->regmap, GRF_SCALER_CON1,
		     SCL_V_FACTOR(scl_v_factor) | SCL_H_FACTOR(scl_h_factor));
	regmap_write(rk628->regmap, GRF_SCALER_CON2,
		     DSP_FRAME_VST(dsp_frame_vst) |
		     DSP_FRAME_HST(dsp_frame_hst));
	regmap_write(rk628->regmap, GRF_SCALER_CON3,
		     DSP_HS_END(dst_hsync) | DSP_HTOTAL(dst->htotal));
	regmap_write(rk628->regmap, GRF_SCALER_CON4,
		     DSP_HACT_END(dsp_hact_end) | DSP_HACT_ST(dsp_hact_st));
	regmap_write(rk628->regmap, GRF_SCALER_CON5,
		     DSP_VS_END(dst_vsync) | DSP_VTOTAL(dst->vtotal));
	regmap_write(rk628->regmap, GRF_SCALER_CON6,
		     DSP_VACT_END(dsp_vact_end) | DSP_VACT_ST(dsp_vact_st));
	regmap_write(rk628->regmap, GRF_SCALER_CON7,
		     DSP_HBOR_END(dsp_hact_end) | DSP_HBOR_ST(dsp_hact_st));
	regmap_write(rk628->regmap, GRF_SCALER_CON8,
		     DSP_VBOR_END(dsp_vact_end) | DSP_VBOR_ST(dsp_vact_st));

	rk628_post_process_csc(rk628);
	regmap_write(rk628->regmap, GRF_SCALER_CON0, SCL_EN(1));
}

/* --- LVDS TX & COMBTXPHY --- */

static void rk628_lvds_enable(struct rk628 *rk628,
			      const struct drm_bridge_state *bridge_state)
{
	bool data_mirror = !!(bridge_state->output_bus_cfg.flags &
			      DRM_BUS_FLAG_DATA_LSB_TO_MSB);
	u32 rate_khz = rk628->dst_mode.clock * 7U;
	enum rk628_lvds_format lvds_fmt;
	u32 rate_div, mask, val, phy_mod;
	unsigned int status = 0;
	int ret;

	switch (bridge_state->output_bus_cfg.format) {
	case MEDIA_BUS_FMT_RGB888_1X7X4_JEIDA:
		lvds_fmt = LVDS_FORMAT_JEIDA_24BIT;
		break;
	case MEDIA_BUS_FMT_RGB666_1X7X3_SPWG:
		lvds_fmt = LVDS_FORMAT_JEIDA_18BIT;
		break;
	case MEDIA_BUS_FMT_RGB888_1X7X4_SPWG:
	default:
		lvds_fmt = LVDS_FORMAT_VESA_24BIT;
		break;
	}

	if (rk628->version == RK628F_VERSION) {
		mask = SW_OUTPUT_COMBTX_MODE_MASK;
		val = SW_OUTPUT_COMBTX_MODE(OUTPUT_MODE_LVDS);
	} else {
		mask = SW_OUTPUT_MODE_MASK;
		val = SW_OUTPUT_MODE(OUTPUT_MODE_LVDS);
	}
	regmap_update_bits(rk628->regmap, GRF_SYSTEM_CON0, mask, val);

	switch (rk628->lvds_link_type) {
	case LVDS_DUAL_LINK_ODD_EVEN_PIXELS:
		val = SW_LVDS_CON_CHASEL(1) | SW_LVDS_CON_STARTSEL(0) |
		      SW_LVDS_CON_DUAL_SEL(0);
		phy_mod = SW_MODULEA_EN | SW_MODULEB_EN;
		break;
	case LVDS_DUAL_LINK_EVEN_ODD_PIXELS:
		val = SW_LVDS_CON_CHASEL(1) | SW_LVDS_CON_STARTSEL(1) |
		      SW_LVDS_CON_DUAL_SEL(0);
		phy_mod = SW_MODULEA_EN | SW_MODULEB_EN;
		break;
	case LVDS_SINGLE_LINK:
	default:
		val = SW_LVDS_CON_CHASEL(0) | SW_LVDS_CON_STARTSEL(0) |
		      SW_LVDS_CON_DUAL_SEL(0);
		phy_mod = SW_MODULEA_EN;
		break;
	}

	val |= SW_LVDS_CON_SELECT(lvds_fmt) |
	       SW_LVDS_CON_MSBSEL(data_mirror ? 1 : 0) |
	       SW_LVDS_CON_CLKINV(0);
	regmap_write(rk628->regmap, GRF_LVDS_TX_CON, val);

	/* Power down TX PHY while configuring PLL */
	regmap_update_bits(rk628->regmap, COMBTXPHY_CON0,
			   SW_TX_IDLE_MASK | SW_TX_PD_MASK | SW_PD_PLL_MASK,
			   SW_TX_IDLE(0x3ff) | SW_TX_PD(0x3ff) | SW_PD_PLL);

	regmap_update_bits(rk628->regmap, GRF_POST_PROC_CON,
			   SW_TXPHY_REFCLK_SEL_MASK, SW_TXPHY_REFCLK_SEL(1));

	val = (rk628->version == RK628F_VERSION) ?
	      TX_COM_VOLT_ADJ(3) : TX_COM_VOLT_ADJ(0);
	regmap_update_bits(rk628->regmap, COMBTXPHY_CON7,
			   SW_TX_RTERM_MASK | SW_TX_MODE_MASK |
			   BYPASS_095V_LDO_MASK | TX_COM_VOLT_ADJ_MASK,
			   SW_TX_RTERM(6) | SW_TX_MODE(3) |
			   BYPASS_095V_LDO(1) | val);

	regmap_write(rk628->regmap, COMBTXPHY_CON10, TX7_CKDRV_EN | TX2_CKDRV_EN);
	regmap_update_bits(rk628->regmap, COMBTXPHY_CON0,
			   SW_BUS_WIDTH_MASK | SW_GVI_LVDS_EN_MASK |
			   SW_MIPI_DSI_EN_MASK | SW_MODULEA_EN_MASK |
			   SW_MODULEB_EN_MASK,
			   SW_BUS_WIDTH_7BIT | SW_GVI_LVDS_EN | phy_mod);

	/*
	 * SW_TXPHY_REFCLK_SEL(1) feeds the unhalved pixel clock (sclk_vop =
	 * dst_mode.clock) to COMBTXPHY with fixed SW_REF_DIV(0) (ref_div = 1)
	 * and SW_PLL_FB_DIV(14) (fb_div = 14). Even in dual-link LVDS mode
	 * (where the PHY splits odd/even pixels across Module A and Module B),
	 * the PLL VCO locks against the full sclk_vop reference, so rate_div
	 * must be selected from dst_mode.clock * 7 rather than halved.
	 */
	if (rate_khz < 500000U)
		rate_div = 4;
	else if (rate_khz < 1000000U)
		rate_div = 2;
	else
		rate_div = 1;

	regmap_write(rk628->regmap, COMBTXPHY_CON5,
		     SW_REF_DIV(0) | SW_PLL_FB_DIV(14) |
		     SW_PLL_FRAC_DIV(0) | SW_RATE(rate_div / 2));

	regmap_update_bits(rk628->regmap, COMBTXPHY_CON0, SW_PD_PLL_MASK, 0);

	ret = regmap_read_poll_timeout(rk628->regmap, GRF_DPHY0_STATUS, status,
				       status & DPHY_PHYLOCK, 50, 2000);
	if (ret)
		dev_err(rk628->dev, "COMBTXPHY LVDS PLL failed to lock\n");

	usleep_range(100, 200);
	regmap_update_bits(rk628->regmap, COMBTXPHY_CON0,
			   SW_TX_IDLE_MASK | SW_TX_PD_MASK, 0);
}

static void rk628_lvds_disable(struct rk628 *rk628)
{
	regmap_update_bits(rk628->regmap, COMBTXPHY_CON0,
			   SW_TX_IDLE_MASK | SW_TX_PD_MASK | SW_PD_PLL_MASK |
			   SW_MODULEB_EN_MASK | SW_MODULEA_EN_MASK,
			   SW_TX_IDLE(0x3ff) | SW_TX_PD(0x3ff) | SW_PD_PLL);
}

/* --- DRM Bridge Callbacks --- */

static int rk628_bridge_attach(struct drm_bridge *bridge,
			       struct drm_encoder *encoder,
			       enum drm_bridge_attach_flags flags)
{
	struct rk628 *rk628 = bridge_to_rk628(bridge);

	if (!(flags & DRM_BRIDGE_ATTACH_NO_CONNECTOR)) {
		dev_err(rk628->dev, "connector creation is not supported\n");
		return -EINVAL;
	}

	return drm_bridge_attach(encoder, rk628->bridge.next_bridge,
				 bridge, flags);
}

static enum drm_mode_status
rk628_bridge_mode_valid(struct drm_bridge *bridge,
			const struct drm_display_info *info,
			const struct drm_display_mode *mode)
{
	struct rk628 *rk628 = bridge_to_rk628(bridge);
	unsigned int max_lvds_clk = (rk628->lvds_link_type == LVDS_SINGLE_LINK) ?
				    RK628_MAX_LVDS_LINK_CLK_KHZ :
				    2 * RK628_MAX_LVDS_LINK_CLK_KHZ;

	if (mode->flags & (DRM_MODE_FLAG_INTERLACE | DRM_MODE_FLAG_DBLCLK))
		return MODE_BAD;

	if (mode->hdisplay < 2 || mode->vdisplay < 2)
		return MODE_BAD;

	if (mode->clock < RK628_MIN_HDMI_CLK_KHZ)
		return MODE_CLOCK_LOW;

	if (mode->clock > min(RK628_MAX_HDMI_CLK_KHZ, max_lvds_clk))
		return MODE_CLOCK_HIGH;

	return MODE_OK;
}

static u32 *
rk628_bridge_atomic_get_input_bus_fmts(struct drm_bridge *bridge,
				       struct drm_bridge_state *bridge_state,
				       struct drm_crtc_state *crtc_state,
				       struct drm_connector_state *conn_state,
				       u32 output_fmt,
				       unsigned int *num_input_fmts)
{
	u32 *input_fmts;

	*num_input_fmts = 0;

	switch (output_fmt) {
	case MEDIA_BUS_FMT_RGB888_1X7X4_SPWG:
	case MEDIA_BUS_FMT_RGB888_1X7X4_JEIDA:
	case MEDIA_BUS_FMT_RGB666_1X7X3_SPWG:
	case MEDIA_BUS_FMT_FIXED:
		break;
	default:
		return NULL;
	}

	input_fmts = kmalloc_objs(*input_fmts, 2);
	if (!input_fmts)
		return NULL;

	input_fmts[0] = MEDIA_BUS_FMT_RGB888_1X24;
	input_fmts[1] = MEDIA_BUS_FMT_YUV8_1X24;
	*num_input_fmts = 2;

	return input_fmts;
}

static int rk628_bridge_atomic_check(struct drm_bridge *bridge,
				     struct drm_bridge_state *bridge_state,
				     struct drm_crtc_state *crtc_state,
				     struct drm_connector_state *conn_state)
{
	struct rk628 *rk628 = bridge_to_rk628(bridge);
	struct drm_display_mode *adj = &crtc_state->adjusted_mode;
	unsigned int i;

	if (rk628->version != RK628D_VERSION)
		return 0;

	if (adj->clock <= 0)
		return -EINVAL;

	/*
	 * RK628D COMBRXPHY auto-CDR only locks to the discrete TMDS frequencies
	 * in rk628d_cdr_rates_khz[]. Match an exact CDR rate when within 0.5%;
	 * otherwise expand horizontal blanking to reach the next supported CDR
	 * rate while preserving the vertical refresh rate.
	 */
	for (i = 0; i < ARRAY_SIZE(rk628d_cdr_rates_khz); i++) {
		u32 r = rk628d_cdr_rates_khz[i];

		if (abs((long)adj->clock - (long)r) <= adj->clock * 5 / 1000) {
			adj->clock = r;
			return 0;
		}
	}

	for (i = 0; i < ARRAY_SIZE(rk628d_cdr_rates_khz); i++) {
		u32 r = rk628d_cdr_rates_khz[i];
		u32 new_htotal, extra_hblank;

		if (r < (u32)adj->clock)
			continue;

		new_htotal = ALIGN(DIV_ROUND_CLOSEST_ULL((u64)r * adj->htotal,
							 adj->clock), 2);
		if (new_htotal > 4094 || new_htotal < adj->htotal)
			continue;

		extra_hblank = new_htotal - adj->htotal;
		adj->clock = r;
		adj->hsync_start += extra_hblank / 2;
		adj->hsync_end += extra_hblank / 2;
		adj->htotal = new_htotal;
		adj->flags &= ~(DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_NVSYNC);
		adj->flags |= DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC;
		return 0;
	}

	return -EINVAL;
}

static const struct drm_crtc_state *
rk628_get_crtc_state(struct drm_bridge *bridge,
		     const struct drm_atomic_commit *state)
{
	const struct drm_connector_state *conn_state;
	struct drm_connector *connector;

	connector = drm_atomic_get_new_connector_for_encoder(state,
							     bridge->encoder);
	if (!connector)
		return NULL;

	conn_state = drm_atomic_get_new_connector_state(state, connector);
	if (!conn_state || !conn_state->crtc)
		return NULL;

	return drm_atomic_get_new_crtc_state(state, conn_state->crtc);
}

static void rk628_bridge_atomic_pre_enable(struct drm_bridge *bridge,
					   struct drm_atomic_commit *state)
{
	struct rk628 *rk628 = bridge_to_rk628(bridge);

	if (rk628_power_on(rk628))
		return;

	rk628_pwr_consumption_init(rk628);
	rk628_cru_init(rk628);
	rk628_hdmirx_pre_init(rk628);
}

static void rk628_bridge_atomic_enable(struct drm_bridge *bridge,
				       struct drm_atomic_commit *state)
{
	struct rk628 *rk628 = bridge_to_rk628(bridge);
	const struct drm_bridge_state *bridge_state;
	const struct drm_crtc_state *crtc_state;
	int ret;

	if (!rk628->powered)
		return;

	bridge_state = drm_atomic_get_new_bridge_state(state, bridge);
	crtc_state = rk628_get_crtc_state(bridge, state);
	if (!bridge_state || !crtc_state)
		return;

	drm_mode_copy(&rk628->dst_mode, &crtc_state->mode);
	drm_mode_copy(&rk628->src_mode, &crtc_state->adjusted_mode);

	ret = rk628_hdmirx_enable(rk628);
	if (ret)
		return;

	rk628_post_process_enable(rk628);
	rk628_lvds_enable(rk628, bridge_state);
}

static void rk628_bridge_atomic_disable(struct drm_bridge *bridge,
					struct drm_atomic_commit *state)
{
	struct rk628 *rk628 = bridge_to_rk628(bridge);

	if (!rk628->powered)
		return;

	rk628_lvds_disable(rk628);
	regmap_write(rk628->regmap, GRF_SCALER_CON0, SCL_EN(0));
	regmap_update_bits(rk628->regmap, HDMI_RX_DMI_DISABLE_IF,
			   VID_ENABLE_MASK, VID_ENABLE(0));
	rk628_hdmirx_hpd_ctrl(rk628, false);
}

static void rk628_bridge_atomic_post_disable(struct drm_bridge *bridge,
					     struct drm_atomic_commit *state)
{
	struct rk628 *rk628 = bridge_to_rk628(bridge);

	rk628_power_off(rk628);
}

static enum drm_connector_status
rk628_bridge_detect(struct drm_bridge *bridge, struct drm_connector *connector)
{
	return connector_status_connected;
}

static const struct drm_bridge_funcs rk628_bridge_funcs = {
	.attach = rk628_bridge_attach,
	.mode_valid = rk628_bridge_mode_valid,
	.atomic_check = rk628_bridge_atomic_check,
	.atomic_pre_enable = rk628_bridge_atomic_pre_enable,
	.atomic_enable = rk628_bridge_atomic_enable,
	.atomic_disable = rk628_bridge_atomic_disable,
	.atomic_post_disable = rk628_bridge_atomic_post_disable,
	.atomic_duplicate_state = drm_atomic_helper_bridge_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_bridge_destroy_state,
	.atomic_create_state = drm_atomic_helper_bridge_create_state,
	.atomic_get_input_bus_fmts = rk628_bridge_atomic_get_input_bus_fmts,
	.detect = rk628_bridge_detect,
};

static int rk628_parse_dt(struct rk628 *rk628)
{
	struct device *dev = rk628->dev;
	struct drm_bridge *next_bridge;
	int dual_order;

	struct device_node *ep0 __free(device_node) =
		of_graph_get_endpoint_by_regs(dev->of_node, 0, -1);
	if (!ep0)
		return dev_err_probe(dev, -EOPNOTSUPP,
				     "only HDMI input on port@0 is supported\n");

	struct device_node *ep3 __free(device_node) =
		of_graph_get_endpoint_by_regs(dev->of_node, 3, -1);
	if (ep3)
		return dev_err_probe(dev, -EOPNOTSUPP,
				     "HDMI TX output on port@3 is not supported\n");

	struct device_node *ep4 __free(device_node) =
		of_graph_get_endpoint_by_regs(dev->of_node, 4, -1);
	if (ep4)
		return dev_err_probe(dev, -EOPNOTSUPP,
				     "parallel RGB/BT.1120 on port@4 is not supported\n");

	struct device_node *ep1 __free(device_node) =
		of_graph_get_endpoint_by_regs(dev->of_node, 1, -1);
	if (ep1 && of_property_present(ep1, "data-lanes"))
		return dev_err_probe(dev, -EOPNOTSUPP,
				     "only LVDS output is supported on port@1\n");

	struct device_node *ep2 __free(device_node) =
		of_graph_get_endpoint_by_regs(dev->of_node, 2, -1);
	if (ep2 && of_property_present(ep2, "data-lanes"))
		return dev_err_probe(dev, -EOPNOTSUPP,
				     "only LVDS output is supported on port@2\n");

	struct device_node *port1 __free(device_node) =
		of_graph_get_port_by_id(dev->of_node, 1);
	if (!port1) {
		dev_err(dev, "missing LVDS output port@1\n");
		return -EINVAL;
	}

	struct device_node *port2 __free(device_node) =
		of_graph_get_port_by_id(dev->of_node, 2);
	if (port2) {
		dual_order = drm_of_lvds_get_dual_link_pixel_order(port1, port2);
		if (dual_order < 0)
			return dev_err_probe(dev, dual_order,
					     "invalid dual-link LVDS port configuration\n");

		rk628->lvds_link_type =
			(dual_order == DRM_LVDS_DUAL_LINK_EVEN_ODD_PIXELS) ?
			LVDS_DUAL_LINK_EVEN_ODD_PIXELS :
			LVDS_DUAL_LINK_ODD_EVEN_PIXELS;
	} else {
		rk628->lvds_link_type = LVDS_SINGLE_LINK;
	}

	next_bridge = of_drm_get_bridge_by_endpoint(dev->of_node, 1, 0);
	if (IS_ERR(next_bridge))
		return dev_err_probe(dev, PTR_ERR(next_bridge),
				     "failed to get LVDS output bridge\n");

	rk628->bridge.next_bridge = next_bridge;

	return 0;
}

static int rk628_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct rk628 *rk628;
	unsigned int i;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -ENODEV;

	rk628 = devm_drm_bridge_alloc(dev, struct rk628, bridge,
				      &rk628_bridge_funcs);
	if (IS_ERR(rk628))
		return PTR_ERR(rk628);

	rk628->dev = dev;

	ret = rk628_parse_dt(rk628);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(rk628_supply_names); i++)
		rk628->supplies[i].supply = rk628_supply_names[i];

	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(rk628->supplies),
				      rk628->supplies);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to get power regulators\n");

	rk628->ref_clk = devm_clk_get_optional(dev, NULL);
	if (IS_ERR(rk628->ref_clk))
		return dev_err_probe(dev, PTR_ERR(rk628->ref_clk),
				     "failed to get reference clock\n");

	rk628->reset_gpio = devm_gpiod_get_optional(dev, "reset",
						    GPIOD_OUT_HIGH);
	if (IS_ERR(rk628->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(rk628->reset_gpio),
				     "failed to get reset GPIO\n");

	rk628->regmap = devm_regmap_init_i2c(client, &rk628_regmap_config);
	if (IS_ERR(rk628->regmap))
		return dev_err_probe(dev, PTR_ERR(rk628->regmap),
				     "failed to initialize regmap\n");

	ret = rk628_power_on(rk628);
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(dev, rk628_power_off_action, rk628);
	if (ret)
		return ret;

	ret = regmap_read(rk628->regmap, GRF_SOC_VERSION, &rk628->version);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read SoC version\n");

	if (rk628->version != RK628D_VERSION &&
	    rk628->version != RK628F_VERSION) {
		dev_err(dev, "unsupported RK628 version: 0x%08x\n",
			rk628->version);
		return -ENODEV;
	}

	rk628_power_off(rk628);

	rk628->bridge.of_node = dev->of_node;
	rk628->bridge.ops = DRM_BRIDGE_OP_DETECT;
	rk628->bridge.type = DRM_MODE_CONNECTOR_LVDS;
	rk628->bridge.vendor = "Rockchip";
	rk628->bridge.product = (rk628->version == RK628F_VERSION) ?
				"RK628F" : "RK628D";

	return devm_drm_bridge_add(dev, &rk628->bridge);
}

static const struct i2c_device_id rk628_i2c_ids[] = {
	{ .name = "rk628d" },
	{ .name = "rk628f" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, rk628_i2c_ids);

static const struct of_device_id rk628_of_match[] = {
	{ .compatible = "rockchip,rk628d" },
	{ .compatible = "rockchip,rk628f" },
	{ }
};
MODULE_DEVICE_TABLE(of, rk628_of_match);

static struct i2c_driver rk628_driver = {
	.driver = {
		.name = "rockchip-rk628",
		.of_match_table = rk628_of_match,
	},
	.id_table = rk628_i2c_ids,
	.probe = rk628_probe,
};
module_i2c_driver(rk628_driver);

MODULE_AUTHOR("Gianfranco Mariotti <gianfranco.mariotti94@gmail.com>");
MODULE_DESCRIPTION("Rockchip RK628 HDMI to LVDS bridge driver");
MODULE_LICENSE("GPL");
