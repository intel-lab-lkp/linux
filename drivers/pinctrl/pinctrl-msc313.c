// SPDX-License-Identifier: GPL-2.0-only
/*
 * MStar/SigmaStar pin controller
 *
 * The CHIPTOP block routes each peripheral to one of a few sets of pads.
 * Every peripheral has a mode field: 0 leaves its pads to the GPIO
 * controller, any other value selects one set of pads. A function here
 * is one mode field, and a group is one value of that field.
 *
 * The registers are 16 bits wide, at a 4 byte stride.
 */

#include <linux/array_size.h>
#include <linux/bitops.h>
#include <linux/cleanup.h>
#include <linux/io.h>
#include <linux/limits.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/spinlock.h>
#include <linux/string.h>

#include <linux/pinctrl/pinconf-generic.h>
#include <linux/pinctrl/pinctrl.h>
#include <linux/pinctrl/pinmux.h>

#include "pinctrl-utils.h"

struct msc313_group {
	struct pingroup grp;
	u8 mode;
};

struct msc313_function {
	struct pinfunction func;
	u16 reg;
	u16 mask;
};

struct msc313_pinctrl_data {
	const struct pinctrl_pin_desc *pins;
	unsigned int npins;
	const struct msc313_group *groups;
	unsigned int ngroups;
	const struct msc313_function *functions;
	unsigned int nfunctions;
};

struct msc313_pinctrl {
	void __iomem *base;
	const struct msc313_pinctrl_data *data;
	struct pinctrl_desc desc;
	/* Index of the function of each group */
	u8 *group_func;
	/* Several mode fields share one register */
	spinlock_t lock;
};

#define MSC313_GROUP(_name, _pins, _mode)					\
	{									\
		.grp = PINCTRL_PINGROUP(_name, _pins, ARRAY_SIZE(_pins)),	\
		.mode = _mode,							\
	}

#define MSC313_FUNCTION(_name, _groups, _reg, _hi, _lo)				\
	{									\
		.func = PINCTRL_PINFUNCTION(_name, _groups,			\
					    ARRAY_SIZE(_groups)),		\
		.reg = _reg,							\
		.mask = GENMASK(_hi, _lo),					\
	}

/* SigmaStar SSD201 and SSD202D */

enum ssd20xd_pin {
	SSD20XD_FUART_RX,
	SSD20XD_FUART_TX,
	SSD20XD_FUART_CTS,
	SSD20XD_FUART_RTS,
	SSD20XD_SD_CLK,
	SSD20XD_SD_CMD,
	SSD20XD_SD_D0,
	SSD20XD_SD_D1,
	SSD20XD_SD_D2,
	SSD20XD_SD_D3,
	SSD20XD_UART0_RX,
	SSD20XD_UART0_TX,
	SSD20XD_UART1_RX,
	SSD20XD_UART1_TX,
	SSD20XD_TTL0,
	SSD20XD_TTL1,
	SSD20XD_TTL2,
	SSD20XD_TTL3,
	SSD20XD_TTL4,
	SSD20XD_TTL5,
	SSD20XD_TTL6,
	SSD20XD_TTL7,
	SSD20XD_TTL8,
	SSD20XD_TTL9,
	SSD20XD_TTL10,
	SSD20XD_TTL11,
	SSD20XD_TTL12,
	SSD20XD_TTL13,
	SSD20XD_TTL14,
	SSD20XD_TTL15,
	SSD20XD_TTL16,
	SSD20XD_TTL17,
	SSD20XD_TTL18,
	SSD20XD_TTL19,
	SSD20XD_TTL20,
	SSD20XD_TTL21,
	SSD20XD_TTL22,
	SSD20XD_TTL23,
	SSD20XD_TTL24,
	SSD20XD_TTL25,
	SSD20XD_TTL26,
	SSD20XD_TTL27,
	SSD20XD_GPIO0,
	SSD20XD_GPIO1,
	SSD20XD_GPIO2,
	SSD20XD_GPIO3,
	SSD20XD_GPIO4,
	SSD20XD_GPIO5,
	SSD20XD_GPIO6,
	SSD20XD_GPIO7,
	SSD20XD_GPIO10,
	SSD20XD_GPIO11,
	SSD20XD_GPIO12,
	SSD20XD_GPIO13,
	SSD20XD_GPIO14,
	SSD20XD_GPIO85,
	SSD20XD_GPIO86,
	SSD20XD_GPIO90,
	SSD20XD_UART2_RX,
	SSD20XD_UART2_TX,
};

static const struct pinctrl_pin_desc ssd20xd_pins[] = {
	PINCTRL_PIN(SSD20XD_FUART_RX, "fuart_rx"),
	PINCTRL_PIN(SSD20XD_FUART_TX, "fuart_tx"),
	PINCTRL_PIN(SSD20XD_FUART_CTS, "fuart_cts"),
	PINCTRL_PIN(SSD20XD_FUART_RTS, "fuart_rts"),
	PINCTRL_PIN(SSD20XD_SD_CLK, "sd_clk"),
	PINCTRL_PIN(SSD20XD_SD_CMD, "sd_cmd"),
	PINCTRL_PIN(SSD20XD_SD_D0, "sd_d0"),
	PINCTRL_PIN(SSD20XD_SD_D1, "sd_d1"),
	PINCTRL_PIN(SSD20XD_SD_D2, "sd_d2"),
	PINCTRL_PIN(SSD20XD_SD_D3, "sd_d3"),
	PINCTRL_PIN(SSD20XD_UART0_RX, "uart0_rx"),
	PINCTRL_PIN(SSD20XD_UART0_TX, "uart0_tx"),
	PINCTRL_PIN(SSD20XD_UART1_RX, "uart1_rx"),
	PINCTRL_PIN(SSD20XD_UART1_TX, "uart1_tx"),
	PINCTRL_PIN(SSD20XD_TTL0, "ttl0"),
	PINCTRL_PIN(SSD20XD_TTL1, "ttl1"),
	PINCTRL_PIN(SSD20XD_TTL2, "ttl2"),
	PINCTRL_PIN(SSD20XD_TTL3, "ttl3"),
	PINCTRL_PIN(SSD20XD_TTL4, "ttl4"),
	PINCTRL_PIN(SSD20XD_TTL5, "ttl5"),
	PINCTRL_PIN(SSD20XD_TTL6, "ttl6"),
	PINCTRL_PIN(SSD20XD_TTL7, "ttl7"),
	PINCTRL_PIN(SSD20XD_TTL8, "ttl8"),
	PINCTRL_PIN(SSD20XD_TTL9, "ttl9"),
	PINCTRL_PIN(SSD20XD_TTL10, "ttl10"),
	PINCTRL_PIN(SSD20XD_TTL11, "ttl11"),
	PINCTRL_PIN(SSD20XD_TTL12, "ttl12"),
	PINCTRL_PIN(SSD20XD_TTL13, "ttl13"),
	PINCTRL_PIN(SSD20XD_TTL14, "ttl14"),
	PINCTRL_PIN(SSD20XD_TTL15, "ttl15"),
	PINCTRL_PIN(SSD20XD_TTL16, "ttl16"),
	PINCTRL_PIN(SSD20XD_TTL17, "ttl17"),
	PINCTRL_PIN(SSD20XD_TTL18, "ttl18"),
	PINCTRL_PIN(SSD20XD_TTL19, "ttl19"),
	PINCTRL_PIN(SSD20XD_TTL20, "ttl20"),
	PINCTRL_PIN(SSD20XD_TTL21, "ttl21"),
	PINCTRL_PIN(SSD20XD_TTL22, "ttl22"),
	PINCTRL_PIN(SSD20XD_TTL23, "ttl23"),
	PINCTRL_PIN(SSD20XD_TTL24, "ttl24"),
	PINCTRL_PIN(SSD20XD_TTL25, "ttl25"),
	PINCTRL_PIN(SSD20XD_TTL26, "ttl26"),
	PINCTRL_PIN(SSD20XD_TTL27, "ttl27"),
	PINCTRL_PIN(SSD20XD_GPIO0, "gpio0"),
	PINCTRL_PIN(SSD20XD_GPIO1, "gpio1"),
	PINCTRL_PIN(SSD20XD_GPIO2, "gpio2"),
	PINCTRL_PIN(SSD20XD_GPIO3, "gpio3"),
	PINCTRL_PIN(SSD20XD_GPIO4, "gpio4"),
	PINCTRL_PIN(SSD20XD_GPIO5, "gpio5"),
	PINCTRL_PIN(SSD20XD_GPIO6, "gpio6"),
	PINCTRL_PIN(SSD20XD_GPIO7, "gpio7"),
	PINCTRL_PIN(SSD20XD_GPIO10, "gpio10"),
	PINCTRL_PIN(SSD20XD_GPIO11, "gpio11"),
	PINCTRL_PIN(SSD20XD_GPIO12, "gpio12"),
	PINCTRL_PIN(SSD20XD_GPIO13, "gpio13"),
	PINCTRL_PIN(SSD20XD_GPIO14, "gpio14"),
	PINCTRL_PIN(SSD20XD_GPIO85, "gpio85"),
	PINCTRL_PIN(SSD20XD_GPIO86, "gpio86"),
	PINCTRL_PIN(SSD20XD_GPIO90, "gpio90"),
	PINCTRL_PIN(SSD20XD_UART2_RX, "uart2_rx"),
	PINCTRL_PIN(SSD20XD_UART2_TX, "uart2_tx"),
};

static const unsigned int ssd20xd_fuart_mode1_pins[] = {
	SSD20XD_FUART_RX, SSD20XD_FUART_TX, SSD20XD_FUART_CTS, SSD20XD_FUART_RTS,
};

static const unsigned int ssd20xd_fuart_mode2_pins[] = { SSD20XD_FUART_RX, SSD20XD_FUART_TX };
static const unsigned int ssd20xd_fuart_mode3_pins[] = { SSD20XD_TTL0, SSD20XD_TTL1 };
static const unsigned int ssd20xd_fuart_mode4_pins[] = { SSD20XD_TTL20, SSD20XD_TTL21 };
static const unsigned int ssd20xd_fuart_mode5_pins[] = {
	SSD20XD_GPIO0, SSD20XD_GPIO1, SSD20XD_GPIO2, SSD20XD_GPIO3,
};

static const unsigned int ssd20xd_fuart_mode6_pins[] = {
	SSD20XD_GPIO4, SSD20XD_GPIO5, SSD20XD_TTL16,
};

static const unsigned int ssd20xd_fuart_mode7_pins[] = { SSD20XD_SD_D0, SSD20XD_SD_D1 };
static const unsigned int ssd20xd_uart0_mode1_pins[] = { SSD20XD_UART0_RX, SSD20XD_UART0_TX };
static const unsigned int ssd20xd_uart0_mode2_pins[] = { SSD20XD_FUART_CTS, SSD20XD_FUART_RTS };
static const unsigned int ssd20xd_uart0_mode3_pins[] = { SSD20XD_TTL12, SSD20XD_TTL13 };
static const unsigned int ssd20xd_uart0_mode4_pins[] = { SSD20XD_UART2_RX, SSD20XD_UART2_TX };
static const unsigned int ssd20xd_uart1_mode1_pins[] = { SSD20XD_UART1_RX, SSD20XD_UART1_TX };
static const unsigned int ssd20xd_uart1_mode2_pins[] = { SSD20XD_TTL14, SSD20XD_TTL15 };
static const unsigned int ssd20xd_uart1_mode3_pins[] = { SSD20XD_GPIO13, SSD20XD_GPIO14 };
static const unsigned int ssd20xd_uart1_mode4_pins[] = { SSD20XD_GPIO10, SSD20XD_GPIO11 };
static const unsigned int ssd20xd_uart2_mode1_pins[] = { SSD20XD_FUART_RX, SSD20XD_FUART_TX };
static const unsigned int ssd20xd_uart2_mode2_pins[] = { SSD20XD_UART2_RX, SSD20XD_UART2_TX };
static const unsigned int ssd20xd_uart2_mode4_pins[] = { SSD20XD_SD_D2, SSD20XD_SD_D3 };
static const unsigned int ssd20xd_pwm0_mode1_pins[] = { SSD20XD_GPIO0 };
static const unsigned int ssd20xd_pwm0_mode2_pins[] = { SSD20XD_TTL23 };
static const unsigned int ssd20xd_pwm0_mode3_pins[] = { SSD20XD_GPIO4 };
static const unsigned int ssd20xd_pwm0_mode4_pins[] = { SSD20XD_GPIO14 };
static const unsigned int ssd20xd_pwm0_mode5_pins[] = { SSD20XD_TTL0 };
static const unsigned int ssd20xd_pwm1_mode1_pins[] = { SSD20XD_GPIO1 };
static const unsigned int ssd20xd_pwm1_mode2_pins[] = { SSD20XD_TTL12 };
static const unsigned int ssd20xd_pwm1_mode3_pins[] = { SSD20XD_TTL22 };
static const unsigned int ssd20xd_pwm1_mode4_pins[] = { SSD20XD_GPIO5 };
static const unsigned int ssd20xd_pwm2_mode1_pins[] = { SSD20XD_GPIO2 };
static const unsigned int ssd20xd_pwm2_mode2_pins[] = { SSD20XD_GPIO11 };
static const unsigned int ssd20xd_pwm2_mode4_pins[] = { SSD20XD_TTL21 };
static const unsigned int ssd20xd_pwm2_mode5_pins[] = { SSD20XD_FUART_TX };
static const unsigned int ssd20xd_pwm2_mode6_pins[] = { SSD20XD_SD_D1 };
static const unsigned int ssd20xd_pwm3_mode1_pins[] = { SSD20XD_GPIO3 };
static const unsigned int ssd20xd_pwm3_mode2_pins[] = { SSD20XD_GPIO7 };
static const unsigned int ssd20xd_pwm3_mode3_pins[] = { SSD20XD_GPIO12 };
static const unsigned int ssd20xd_pwm3_mode4_pins[] = { SSD20XD_TTL20 };
static const unsigned int ssd20xd_pwm3_mode5_pins[] = { SSD20XD_FUART_RX };
static const unsigned int ssd20xd_sdio_mode1_pins[] = {
	SSD20XD_SD_CLK, SSD20XD_SD_CMD, SSD20XD_SD_D0, SSD20XD_SD_D1, SSD20XD_SD_D2,
	SSD20XD_SD_D3,
};

static const unsigned int ssd20xd_sdio_mode2_pins[] = {
	SSD20XD_GPIO4, SSD20XD_GPIO5, SSD20XD_GPIO6, SSD20XD_GPIO7, SSD20XD_UART2_RX,
	SSD20XD_UART2_TX,
};

static const unsigned int ssd20xd_i2c0_mode2_pins[] = { SSD20XD_TTL1, SSD20XD_TTL2 };
static const unsigned int ssd20xd_i2c0_mode3_pins[] = { SSD20XD_TTL14, SSD20XD_TTL15 };
static const unsigned int ssd20xd_i2c0_mode4_pins[] = { SSD20XD_GPIO6, SSD20XD_GPIO7 };
static const unsigned int ssd20xd_i2c1_mode1_pins[] = { SSD20XD_GPIO2, SSD20XD_GPIO3 };
static const unsigned int ssd20xd_i2c1_mode3_pins[] = { SSD20XD_FUART_CTS, SSD20XD_FUART_RTS };
static const unsigned int ssd20xd_i2c1_mode4_pins[] = { SSD20XD_TTL22, SSD20XD_TTL23 };
static const unsigned int ssd20xd_i2c1_mode5_pins[] = { SSD20XD_SD_CLK, SSD20XD_SD_CMD };
static const unsigned int ssd20xd_pm_spicz2_mode1_pins[] = { SSD20XD_GPIO4 };
static const unsigned int ssd20xd_pm_spicz2_mode2_pins[] = { SSD20XD_FUART_RTS };
static const unsigned int ssd20xd_spi0_mode1_pins[] = {
	SSD20XD_SD_CLK, SSD20XD_SD_CMD, SSD20XD_SD_D0, SSD20XD_SD_D1,
};

static const unsigned int ssd20xd_spi0_mode2_pins[] = {
	SSD20XD_TTL16, SSD20XD_TTL17, SSD20XD_TTL18, SSD20XD_TTL19,
};

static const unsigned int ssd20xd_spi0_mode3_pins[] = {
	SSD20XD_GPIO4, SSD20XD_GPIO5, SSD20XD_GPIO6, SSD20XD_GPIO7,
};

static const unsigned int ssd20xd_spi0_mode4_pins[] = {
	SSD20XD_FUART_RX, SSD20XD_FUART_TX, SSD20XD_FUART_CTS, SSD20XD_FUART_RTS,
};

static const unsigned int ssd20xd_spi0_mode5_pins[] = {
	SSD20XD_UART2_RX, SSD20XD_UART2_TX, SSD20XD_GPIO10, SSD20XD_GPIO11,
};

static const unsigned int ssd20xd_spi0_mode6_pins[] = {
	SSD20XD_GPIO0, SSD20XD_GPIO1, SSD20XD_GPIO2, SSD20XD_GPIO3,
};

static const unsigned int ssd20xd_bt1120_mode1_pins[] = {
	SSD20XD_TTL6, SSD20XD_TTL7, SSD20XD_TTL8, SSD20XD_TTL9, SSD20XD_TTL10,
	SSD20XD_TTL11, SSD20XD_TTL12, SSD20XD_TTL13, SSD20XD_TTL14, SSD20XD_TTL15,
	SSD20XD_TTL16, SSD20XD_TTL17, SSD20XD_TTL18, SSD20XD_TTL19, SSD20XD_TTL20,
	SSD20XD_TTL21, SSD20XD_TTL25,
};

static const unsigned int ssd20xd_bt1120_mode2_pins[] = {
	SSD20XD_TTL6, SSD20XD_TTL7, SSD20XD_TTL8, SSD20XD_TTL9, SSD20XD_TTL10,
	SSD20XD_TTL11, SSD20XD_TTL12, SSD20XD_TTL13, SSD20XD_TTL25,
};

static const unsigned int ssd20xd_ttl_mode1_pins[] = {
	SSD20XD_TTL0, SSD20XD_TTL1, SSD20XD_TTL2, SSD20XD_TTL3, SSD20XD_TTL4,
	SSD20XD_TTL5, SSD20XD_TTL6, SSD20XD_TTL7, SSD20XD_TTL8, SSD20XD_TTL9,
	SSD20XD_TTL10, SSD20XD_TTL11, SSD20XD_TTL12, SSD20XD_TTL13, SSD20XD_TTL14,
	SSD20XD_TTL15, SSD20XD_TTL16, SSD20XD_TTL17, SSD20XD_TTL18, SSD20XD_TTL19,
	SSD20XD_TTL20, SSD20XD_TTL21, SSD20XD_TTL22, SSD20XD_TTL23, SSD20XD_TTL24,
	SSD20XD_TTL25, SSD20XD_TTL26, SSD20XD_TTL27,
};

static const unsigned int ssd20xd_ttl_mode2_pins[] = {
	SSD20XD_TTL3, SSD20XD_TTL4, SSD20XD_TTL5, SSD20XD_TTL6, SSD20XD_TTL7,
	SSD20XD_TTL10, SSD20XD_TTL11, SSD20XD_TTL12, SSD20XD_TTL13, SSD20XD_TTL14,
	SSD20XD_TTL15, SSD20XD_TTL19, SSD20XD_TTL20, SSD20XD_TTL21, SSD20XD_TTL22,
	SSD20XD_TTL23, SSD20XD_TTL24, SSD20XD_TTL25, SSD20XD_TTL26, SSD20XD_TTL27,
};

static const unsigned int ssd20xd_ttl_mode3_pins[] = {
	SSD20XD_TTL0, SSD20XD_TTL1, SSD20XD_TTL2, SSD20XD_TTL3, SSD20XD_TTL4,
	SSD20XD_TTL5, SSD20XD_TTL6, SSD20XD_TTL7, SSD20XD_TTL8, SSD20XD_TTL9,
	SSD20XD_TTL10, SSD20XD_TTL11, SSD20XD_TTL12, SSD20XD_TTL13, SSD20XD_TTL14,
	SSD20XD_TTL15, SSD20XD_TTL24, SSD20XD_TTL25, SSD20XD_TTL26, SSD20XD_TTL27,
};

static const unsigned int ssd20xd_ttl_mode4_pins[] = {
	SSD20XD_TTL0, SSD20XD_TTL1, SSD20XD_TTL2, SSD20XD_TTL3, SSD20XD_TTL4,
	SSD20XD_TTL5, SSD20XD_TTL6, SSD20XD_TTL7, SSD20XD_TTL8, SSD20XD_TTL9,
	SSD20XD_TTL10, SSD20XD_TTL11, SSD20XD_TTL12, SSD20XD_TTL13, SSD20XD_TTL14,
	SSD20XD_TTL15, SSD20XD_TTL16, SSD20XD_TTL17, SSD20XD_TTL24, SSD20XD_TTL25,
	SSD20XD_TTL26, SSD20XD_TTL27,
};

static const unsigned int ssd20xd_ttl_mode5_pins[] = {
	SSD20XD_TTL6, SSD20XD_TTL7, SSD20XD_TTL8, SSD20XD_TTL9, SSD20XD_TTL10,
	SSD20XD_TTL11, SSD20XD_TTL12, SSD20XD_TTL13, SSD20XD_TTL14, SSD20XD_TTL15,
	SSD20XD_TTL16, SSD20XD_TTL17, SSD20XD_TTL18, SSD20XD_TTL19, SSD20XD_TTL20,
	SSD20XD_TTL21, SSD20XD_TTL24, SSD20XD_TTL25, SSD20XD_TTL26, SSD20XD_TTL27,
};

static const unsigned int ssd20xd_ttl_mode6_pins[] = {
	SSD20XD_FUART_RX, SSD20XD_FUART_TX, SSD20XD_FUART_CTS, SSD20XD_FUART_RTS,
	SSD20XD_TTL6, SSD20XD_TTL7, SSD20XD_TTL8, SSD20XD_TTL9, SSD20XD_TTL10,
	SSD20XD_TTL11, SSD20XD_TTL12, SSD20XD_TTL13, SSD20XD_TTL14, SSD20XD_TTL15,
	SSD20XD_TTL16, SSD20XD_TTL17, SSD20XD_TTL18, SSD20XD_TTL19, SSD20XD_TTL20,
	SSD20XD_TTL21,
};

static const unsigned int ssd20xd_ttl_mode7_pins[] = {
	SSD20XD_TTL0, SSD20XD_TTL1, SSD20XD_TTL2, SSD20XD_TTL3, SSD20XD_TTL4,
	SSD20XD_TTL5, SSD20XD_TTL6, SSD20XD_TTL7, SSD20XD_TTL8, SSD20XD_TTL9,
	SSD20XD_TTL10, SSD20XD_TTL11, SSD20XD_TTL12, SSD20XD_TTL13, SSD20XD_TTL14,
	SSD20XD_TTL15, SSD20XD_TTL16, SSD20XD_TTL17, SSD20XD_TTL18, SSD20XD_TTL19,
	SSD20XD_TTL20, SSD20XD_TTL21, SSD20XD_TTL22, SSD20XD_TTL23, SSD20XD_TTL24,
	SSD20XD_TTL25, SSD20XD_TTL26, SSD20XD_TTL27,
};

static const unsigned int ssd20xd_ttl_mode8_pins[] = {
	SSD20XD_TTL0, SSD20XD_TTL1, SSD20XD_TTL2, SSD20XD_TTL3, SSD20XD_TTL7,
	SSD20XD_TTL8, SSD20XD_TTL9, SSD20XD_TTL10, SSD20XD_TTL11, SSD20XD_TTL14,
	SSD20XD_TTL15, SSD20XD_TTL16, SSD20XD_TTL17, SSD20XD_TTL18, SSD20XD_TTL19,
	SSD20XD_TTL23, SSD20XD_TTL24, SSD20XD_TTL25, SSD20XD_TTL26, SSD20XD_TTL27,
};

static const unsigned int ssd20xd_ttl_mode9_pins[] = {
	SSD20XD_TTL0, SSD20XD_TTL1, SSD20XD_TTL2, SSD20XD_TTL4, SSD20XD_TTL5,
	SSD20XD_TTL6, SSD20XD_TTL7, SSD20XD_TTL8, SSD20XD_TTL9, SSD20XD_TTL10,
	SSD20XD_TTL11, SSD20XD_TTL12, SSD20XD_TTL13, SSD20XD_TTL14, SSD20XD_TTL15,
	SSD20XD_TTL16, SSD20XD_TTL17, SSD20XD_TTL18, SSD20XD_TTL19, SSD20XD_TTL20,
	SSD20XD_TTL21, SSD20XD_TTL22, SSD20XD_TTL23, SSD20XD_TTL24, SSD20XD_TTL25,
	SSD20XD_TTL26, SSD20XD_TTL27,
};

static const unsigned int ssd20xd_ttl_mode10_pins[] = {
	SSD20XD_TTL0, SSD20XD_TTL1, SSD20XD_TTL2, SSD20XD_TTL3, SSD20XD_TTL4,
	SSD20XD_TTL5, SSD20XD_TTL6, SSD20XD_TTL7, SSD20XD_TTL8, SSD20XD_TTL9,
	SSD20XD_TTL10, SSD20XD_TTL11, SSD20XD_TTL12, SSD20XD_TTL13, SSD20XD_TTL14,
	SSD20XD_TTL15, SSD20XD_TTL16, SSD20XD_TTL17, SSD20XD_TTL18, SSD20XD_TTL19,
};

static const unsigned int ssd20xd_ttl_mode11_pins[] = {
	SSD20XD_TTL0, SSD20XD_TTL1, SSD20XD_TTL2, SSD20XD_TTL3, SSD20XD_TTL4,
	SSD20XD_TTL5, SSD20XD_TTL6, SSD20XD_TTL7, SSD20XD_TTL8, SSD20XD_TTL9,
	SSD20XD_TTL10, SSD20XD_TTL11, SSD20XD_TTL12, SSD20XD_TTL13, SSD20XD_TTL14,
	SSD20XD_TTL15, SSD20XD_TTL16, SSD20XD_TTL17, SSD20XD_TTL18, SSD20XD_TTL19,
	SSD20XD_TTL20, SSD20XD_TTL21,
};

static const unsigned int ssd20xd_ttl_mode12_pins[] = {
	SSD20XD_FUART_RX, SSD20XD_FUART_TX, SSD20XD_FUART_CTS, SSD20XD_FUART_RTS,
	SSD20XD_TTL0, SSD20XD_TTL1, SSD20XD_TTL2, SSD20XD_TTL6, SSD20XD_TTL7,
	SSD20XD_TTL8, SSD20XD_TTL9, SSD20XD_TTL10, SSD20XD_TTL11, SSD20XD_TTL12,
	SSD20XD_TTL13, SSD20XD_TTL14, SSD20XD_TTL15, SSD20XD_TTL16, SSD20XD_TTL17,
	SSD20XD_TTL18, SSD20XD_TTL19, SSD20XD_TTL20, SSD20XD_TTL21, SSD20XD_TTL22,
	SSD20XD_TTL23, SSD20XD_TTL24, SSD20XD_TTL25, SSD20XD_UART1_TX,
};

static const unsigned int ssd20xd_ttl_mode13_pins[] = {
	SSD20XD_FUART_RX, SSD20XD_FUART_TX, SSD20XD_FUART_CTS, SSD20XD_FUART_RTS,
	SSD20XD_TTL0, SSD20XD_TTL1, SSD20XD_TTL2, SSD20XD_TTL6, SSD20XD_TTL7,
	SSD20XD_TTL8, SSD20XD_TTL9, SSD20XD_TTL10, SSD20XD_TTL11, SSD20XD_TTL12,
	SSD20XD_TTL13, SSD20XD_TTL14, SSD20XD_TTL15, SSD20XD_TTL16, SSD20XD_TTL17,
	SSD20XD_UART1_TX,
};

static const unsigned int ssd20xd_tx_mipi_mode1_pins[] = {
	SSD20XD_TTL6, SSD20XD_TTL7, SSD20XD_TTL8, SSD20XD_TTL9, SSD20XD_TTL10,
	SSD20XD_TTL11, SSD20XD_TTL12, SSD20XD_TTL13, SSD20XD_TTL14, SSD20XD_TTL15,
};

static const unsigned int ssd20xd_tx_mipi_mode2_pins[] = {
	SSD20XD_TTL6, SSD20XD_TTL7, SSD20XD_TTL8, SSD20XD_TTL9, SSD20XD_TTL10,
	SSD20XD_TTL11,
};

static const unsigned int ssd20xd_eth0_mode1_pins[] = {
	SSD20XD_TTL16, SSD20XD_TTL17, SSD20XD_TTL18, SSD20XD_TTL19, SSD20XD_TTL20,
	SSD20XD_TTL21, SSD20XD_TTL22, SSD20XD_TTL23, SSD20XD_TTL24,
};

static const unsigned int ssd20xd_eth1_mode1_pins[] = {
	SSD20XD_TTL16, SSD20XD_TTL17, SSD20XD_TTL18, SSD20XD_TTL19, SSD20XD_TTL20,
	SSD20XD_TTL21, SSD20XD_TTL22, SSD20XD_TTL23, SSD20XD_TTL24,
};

static const unsigned int ssd20xd_eth1_mode2_pins[] = {
	SSD20XD_TTL16, SSD20XD_TTL17, SSD20XD_TTL18, SSD20XD_TTL19, SSD20XD_TTL20,
	SSD20XD_TTL21, SSD20XD_TTL22, SSD20XD_TTL23, SSD20XD_TTL24,
};

static const unsigned int ssd20xd_eth1_mode3_pins[] = {
	SSD20XD_TTL16, SSD20XD_TTL17, SSD20XD_TTL18, SSD20XD_TTL19, SSD20XD_TTL20,
	SSD20XD_TTL21, SSD20XD_TTL22, SSD20XD_TTL23, SSD20XD_TTL24,
};

static const unsigned int ssd20xd_eth1_mode4_pins[] = {
	SSD20XD_GPIO0, SSD20XD_GPIO1, SSD20XD_TTL17, SSD20XD_TTL18, SSD20XD_TTL19,
	SSD20XD_TTL20, SSD20XD_TTL21, SSD20XD_TTL22, SSD20XD_TTL23,
};

static const unsigned int ssd20xd_eth1_mode5_pins[] = {
	SSD20XD_GPIO0, SSD20XD_GPIO1, SSD20XD_TTL21, SSD20XD_TTL22, SSD20XD_TTL23,
	SSD20XD_TTL24, SSD20XD_TTL25, SSD20XD_TTL26, SSD20XD_TTL27,
};

static const unsigned int ssd20xd_eth1_mode6_pins[] = { SSD20XD_TTL22, SSD20XD_TTL23 };
static const unsigned int ssd20xd_eth1_mode7_pins[] = { SSD20XD_TTL1, SSD20XD_TTL2 };
static const unsigned int ssd20xd_eth1_mode8_pins[] = { SSD20XD_GPIO0, SSD20XD_GPIO1 };
static const unsigned int ssd20xd_eth1_mode9_pins[] = { SSD20XD_UART0_RX, SSD20XD_UART0_TX };
static const unsigned int ssd20xd_ej_mode1_pins[] = {
	SSD20XD_FUART_RX, SSD20XD_FUART_TX, SSD20XD_FUART_CTS, SSD20XD_FUART_RTS,
};

static const unsigned int ssd20xd_ej_mode2_pins[] = {
	SSD20XD_TTL12, SSD20XD_TTL13, SSD20XD_TTL14, SSD20XD_TTL15,
};

static const unsigned int ssd20xd_ej_mode3_pins[] = {
	SSD20XD_GPIO4, SSD20XD_GPIO5, SSD20XD_GPIO6, SSD20XD_GPIO7,
};

static const unsigned int ssd20xd_dmic_mode1_pins[] = { SSD20XD_TTL0, SSD20XD_TTL1, SSD20XD_TTL2 };
static const unsigned int ssd20xd_dmic_mode3_pins[] = {
	SSD20XD_GPIO4, SSD20XD_GPIO5, SSD20XD_GPIO6,
};

static const unsigned int ssd20xd_dmic_mode4_pins[] = { SSD20XD_UART1_RX, SSD20XD_UART1_TX };
static const unsigned int ssd20xd_i2s_mode1_pins[] = {
	SSD20XD_GPIO0, SSD20XD_GPIO1, SSD20XD_GPIO2, SSD20XD_GPIO3,
};

static const unsigned int ssd20xd_i2s_mode2_pins[] = {
	SSD20XD_TTL12, SSD20XD_TTL13, SSD20XD_TTL14, SSD20XD_TTL15,
};

static const unsigned int ssd20xd_i2s_mode3_pins[] = {
	SSD20XD_SD_CLK, SSD20XD_SD_CMD, SSD20XD_SD_D0, SSD20XD_SD_D3,
};

static const struct msc313_group ssd20xd_groups[] = {
	MSC313_GROUP("fuart_mode1", ssd20xd_fuart_mode1_pins, 1),
	MSC313_GROUP("fuart_mode2", ssd20xd_fuart_mode2_pins, 2),
	MSC313_GROUP("fuart_mode3", ssd20xd_fuart_mode3_pins, 3),
	MSC313_GROUP("fuart_mode4", ssd20xd_fuart_mode4_pins, 4),
	MSC313_GROUP("fuart_mode5", ssd20xd_fuart_mode5_pins, 5),
	MSC313_GROUP("fuart_mode6", ssd20xd_fuart_mode6_pins, 6),
	MSC313_GROUP("fuart_mode7", ssd20xd_fuart_mode7_pins, 7),
	MSC313_GROUP("uart0_mode1", ssd20xd_uart0_mode1_pins, 1),
	MSC313_GROUP("uart0_mode2", ssd20xd_uart0_mode2_pins, 2),
	MSC313_GROUP("uart0_mode3", ssd20xd_uart0_mode3_pins, 3),
	MSC313_GROUP("uart0_mode4", ssd20xd_uart0_mode4_pins, 4),
	MSC313_GROUP("uart1_mode1", ssd20xd_uart1_mode1_pins, 1),
	MSC313_GROUP("uart1_mode2", ssd20xd_uart1_mode2_pins, 2),
	MSC313_GROUP("uart1_mode3", ssd20xd_uart1_mode3_pins, 3),
	MSC313_GROUP("uart1_mode4", ssd20xd_uart1_mode4_pins, 4),
	MSC313_GROUP("uart2_mode1", ssd20xd_uart2_mode1_pins, 1),
	MSC313_GROUP("uart2_mode2", ssd20xd_uart2_mode2_pins, 2),
	MSC313_GROUP("uart2_mode4", ssd20xd_uart2_mode4_pins, 4),
	MSC313_GROUP("pwm0_mode1", ssd20xd_pwm0_mode1_pins, 1),
	MSC313_GROUP("pwm0_mode2", ssd20xd_pwm0_mode2_pins, 2),
	MSC313_GROUP("pwm0_mode3", ssd20xd_pwm0_mode3_pins, 3),
	MSC313_GROUP("pwm0_mode4", ssd20xd_pwm0_mode4_pins, 4),
	MSC313_GROUP("pwm0_mode5", ssd20xd_pwm0_mode5_pins, 5),
	MSC313_GROUP("pwm1_mode1", ssd20xd_pwm1_mode1_pins, 1),
	MSC313_GROUP("pwm1_mode2", ssd20xd_pwm1_mode2_pins, 2),
	MSC313_GROUP("pwm1_mode3", ssd20xd_pwm1_mode3_pins, 3),
	MSC313_GROUP("pwm1_mode4", ssd20xd_pwm1_mode4_pins, 4),
	MSC313_GROUP("pwm2_mode1", ssd20xd_pwm2_mode1_pins, 1),
	MSC313_GROUP("pwm2_mode2", ssd20xd_pwm2_mode2_pins, 2),
	MSC313_GROUP("pwm2_mode4", ssd20xd_pwm2_mode4_pins, 4),
	MSC313_GROUP("pwm2_mode5", ssd20xd_pwm2_mode5_pins, 5),
	MSC313_GROUP("pwm2_mode6", ssd20xd_pwm2_mode6_pins, 6),
	MSC313_GROUP("pwm3_mode1", ssd20xd_pwm3_mode1_pins, 1),
	MSC313_GROUP("pwm3_mode2", ssd20xd_pwm3_mode2_pins, 2),
	MSC313_GROUP("pwm3_mode3", ssd20xd_pwm3_mode3_pins, 3),
	MSC313_GROUP("pwm3_mode4", ssd20xd_pwm3_mode4_pins, 4),
	MSC313_GROUP("pwm3_mode5", ssd20xd_pwm3_mode5_pins, 5),
	MSC313_GROUP("sdio_mode1", ssd20xd_sdio_mode1_pins, 1),
	MSC313_GROUP("sdio_mode2", ssd20xd_sdio_mode2_pins, 2),
	MSC313_GROUP("i2c0_mode2", ssd20xd_i2c0_mode2_pins, 2),
	MSC313_GROUP("i2c0_mode3", ssd20xd_i2c0_mode3_pins, 3),
	MSC313_GROUP("i2c0_mode4", ssd20xd_i2c0_mode4_pins, 4),
	MSC313_GROUP("i2c1_mode1", ssd20xd_i2c1_mode1_pins, 1),
	MSC313_GROUP("i2c1_mode3", ssd20xd_i2c1_mode3_pins, 3),
	MSC313_GROUP("i2c1_mode4", ssd20xd_i2c1_mode4_pins, 4),
	MSC313_GROUP("i2c1_mode5", ssd20xd_i2c1_mode5_pins, 5),
	MSC313_GROUP("pm_spicz2_mode1", ssd20xd_pm_spicz2_mode1_pins, 1),
	MSC313_GROUP("pm_spicz2_mode2", ssd20xd_pm_spicz2_mode2_pins, 2),
	MSC313_GROUP("spi0_mode1", ssd20xd_spi0_mode1_pins, 1),
	MSC313_GROUP("spi0_mode2", ssd20xd_spi0_mode2_pins, 2),
	MSC313_GROUP("spi0_mode3", ssd20xd_spi0_mode3_pins, 3),
	MSC313_GROUP("spi0_mode4", ssd20xd_spi0_mode4_pins, 4),
	MSC313_GROUP("spi0_mode5", ssd20xd_spi0_mode5_pins, 5),
	MSC313_GROUP("spi0_mode6", ssd20xd_spi0_mode6_pins, 6),
	MSC313_GROUP("bt1120_mode1", ssd20xd_bt1120_mode1_pins, 1),
	MSC313_GROUP("bt1120_mode2", ssd20xd_bt1120_mode2_pins, 2),
	MSC313_GROUP("ttl_mode1", ssd20xd_ttl_mode1_pins, 1),
	MSC313_GROUP("ttl_mode2", ssd20xd_ttl_mode2_pins, 2),
	MSC313_GROUP("ttl_mode3", ssd20xd_ttl_mode3_pins, 3),
	MSC313_GROUP("ttl_mode4", ssd20xd_ttl_mode4_pins, 4),
	MSC313_GROUP("ttl_mode5", ssd20xd_ttl_mode5_pins, 5),
	MSC313_GROUP("ttl_mode6", ssd20xd_ttl_mode6_pins, 6),
	MSC313_GROUP("ttl_mode7", ssd20xd_ttl_mode7_pins, 7),
	MSC313_GROUP("ttl_mode8", ssd20xd_ttl_mode8_pins, 8),
	MSC313_GROUP("ttl_mode9", ssd20xd_ttl_mode9_pins, 9),
	MSC313_GROUP("ttl_mode10", ssd20xd_ttl_mode10_pins, 10),
	MSC313_GROUP("ttl_mode11", ssd20xd_ttl_mode11_pins, 11),
	MSC313_GROUP("ttl_mode12", ssd20xd_ttl_mode12_pins, 12),
	MSC313_GROUP("ttl_mode13", ssd20xd_ttl_mode13_pins, 13),
	MSC313_GROUP("tx_mipi_mode1", ssd20xd_tx_mipi_mode1_pins, 1),
	MSC313_GROUP("tx_mipi_mode2", ssd20xd_tx_mipi_mode2_pins, 2),
	MSC313_GROUP("eth0_mode1", ssd20xd_eth0_mode1_pins, 1),
	MSC313_GROUP("eth1_mode1", ssd20xd_eth1_mode1_pins, 1),
	MSC313_GROUP("eth1_mode2", ssd20xd_eth1_mode2_pins, 2),
	MSC313_GROUP("eth1_mode3", ssd20xd_eth1_mode3_pins, 3),
	MSC313_GROUP("eth1_mode4", ssd20xd_eth1_mode4_pins, 4),
	MSC313_GROUP("eth1_mode5", ssd20xd_eth1_mode5_pins, 5),
	MSC313_GROUP("eth1_mode6", ssd20xd_eth1_mode6_pins, 6),
	MSC313_GROUP("eth1_mode7", ssd20xd_eth1_mode7_pins, 7),
	MSC313_GROUP("eth1_mode8", ssd20xd_eth1_mode8_pins, 8),
	MSC313_GROUP("eth1_mode9", ssd20xd_eth1_mode9_pins, 9),
	MSC313_GROUP("ej_mode1", ssd20xd_ej_mode1_pins, 1),
	MSC313_GROUP("ej_mode2", ssd20xd_ej_mode2_pins, 2),
	MSC313_GROUP("ej_mode3", ssd20xd_ej_mode3_pins, 3),
	MSC313_GROUP("dmic_mode1", ssd20xd_dmic_mode1_pins, 1),
	MSC313_GROUP("dmic_mode3", ssd20xd_dmic_mode3_pins, 3),
	MSC313_GROUP("dmic_mode4", ssd20xd_dmic_mode4_pins, 4),
	MSC313_GROUP("i2s_mode1", ssd20xd_i2s_mode1_pins, 1),
	MSC313_GROUP("i2s_mode2", ssd20xd_i2s_mode2_pins, 2),
	MSC313_GROUP("i2s_mode3", ssd20xd_i2s_mode3_pins, 3),
};

static const char * const ssd20xd_fuart_groups[] = {
	"fuart_mode1", "fuart_mode2", "fuart_mode3", "fuart_mode4", "fuart_mode5",
	"fuart_mode6", "fuart_mode7",
};

static const char * const ssd20xd_uart0_groups[] = {
	"uart0_mode1", "uart0_mode2", "uart0_mode3", "uart0_mode4",
};

static const char * const ssd20xd_uart1_groups[] = {
	"uart1_mode1", "uart1_mode2", "uart1_mode3", "uart1_mode4",
};

static const char * const ssd20xd_uart2_groups[] = { "uart2_mode1", "uart2_mode2", "uart2_mode4" };
static const char * const ssd20xd_pwm0_groups[] = {
	"pwm0_mode1", "pwm0_mode2", "pwm0_mode3", "pwm0_mode4", "pwm0_mode5",
};

static const char * const ssd20xd_pwm1_groups[] = {
	"pwm1_mode1", "pwm1_mode2", "pwm1_mode3", "pwm1_mode4",
};

static const char * const ssd20xd_pwm2_groups[] = {
	"pwm2_mode1", "pwm2_mode2", "pwm2_mode4", "pwm2_mode5", "pwm2_mode6",
};

static const char * const ssd20xd_pwm3_groups[] = {
	"pwm3_mode1", "pwm3_mode2", "pwm3_mode3", "pwm3_mode4", "pwm3_mode5",
};

static const char * const ssd20xd_sdio_groups[] = { "sdio_mode1", "sdio_mode2" };
static const char * const ssd20xd_i2c0_groups[] = { "i2c0_mode2", "i2c0_mode3", "i2c0_mode4" };
static const char * const ssd20xd_i2c1_groups[] = {
	"i2c1_mode1", "i2c1_mode3", "i2c1_mode4", "i2c1_mode5",
};

static const char * const ssd20xd_pm_spicz2_groups[] = { "pm_spicz2_mode1", "pm_spicz2_mode2" };
static const char * const ssd20xd_spi0_groups[] = {
	"spi0_mode1", "spi0_mode2", "spi0_mode3", "spi0_mode4", "spi0_mode5",
	"spi0_mode6",
};

static const char * const ssd20xd_bt1120_groups[] = { "bt1120_mode1", "bt1120_mode2" };
static const char * const ssd20xd_ttl_groups[] = {
	"ttl_mode1", "ttl_mode2", "ttl_mode3", "ttl_mode4", "ttl_mode5", "ttl_mode6",
	"ttl_mode7", "ttl_mode8", "ttl_mode9", "ttl_mode10", "ttl_mode11",
	"ttl_mode12", "ttl_mode13",
};

static const char * const ssd20xd_tx_mipi_groups[] = { "tx_mipi_mode1", "tx_mipi_mode2" };
static const char * const ssd20xd_eth0_groups[] = { "eth0_mode1" };
static const char * const ssd20xd_eth1_groups[] = {
	"eth1_mode1", "eth1_mode2", "eth1_mode3", "eth1_mode4", "eth1_mode5",
	"eth1_mode6", "eth1_mode7", "eth1_mode8", "eth1_mode9",
};

static const char * const ssd20xd_ej_groups[] = { "ej_mode1", "ej_mode2", "ej_mode3" };
static const char * const ssd20xd_dmic_groups[] = { "dmic_mode1", "dmic_mode3", "dmic_mode4" };
static const char * const ssd20xd_i2s_groups[] = { "i2s_mode1", "i2s_mode2", "i2s_mode3" };

static const struct msc313_function ssd20xd_functions[] = {
	MSC313_FUNCTION("fuart", ssd20xd_fuart_groups, 0x0c, 2, 0),
	MSC313_FUNCTION("uart0", ssd20xd_uart0_groups, 0x0c, 6, 4),
	MSC313_FUNCTION("uart1", ssd20xd_uart1_groups, 0x0c, 10, 8),
	MSC313_FUNCTION("uart2", ssd20xd_uart2_groups, 0x0c, 14, 12),
	MSC313_FUNCTION("pwm0", ssd20xd_pwm0_groups, 0x1c, 2, 0),
	MSC313_FUNCTION("pwm1", ssd20xd_pwm1_groups, 0x1c, 5, 3),
	MSC313_FUNCTION("pwm2", ssd20xd_pwm2_groups, 0x1c, 8, 6),
	MSC313_FUNCTION("pwm3", ssd20xd_pwm3_groups, 0x1c, 11, 9),
	MSC313_FUNCTION("sdio", ssd20xd_sdio_groups, 0x20, 9, 8),
	MSC313_FUNCTION("i2c0", ssd20xd_i2c0_groups, 0x24, 2, 0),
	MSC313_FUNCTION("i2c1", ssd20xd_i2c1_groups, 0x24, 6, 4),
	MSC313_FUNCTION("pm_spicz2", ssd20xd_pm_spicz2_groups, 0x28, 5, 4),
	MSC313_FUNCTION("spi0", ssd20xd_spi0_groups, 0x30, 2, 0),
	MSC313_FUNCTION("bt1120", ssd20xd_bt1120_groups, 0x34, 1, 0),
	MSC313_FUNCTION("ttl", ssd20xd_ttl_groups, 0x34, 11, 8),
	MSC313_FUNCTION("tx_mipi", ssd20xd_tx_mipi_groups, 0x34, 13, 12),
	MSC313_FUNCTION("eth0", ssd20xd_eth0_groups, 0x38, 0, 0),
	MSC313_FUNCTION("eth1", ssd20xd_eth1_groups, 0x38, 11, 8),
	MSC313_FUNCTION("ej", ssd20xd_ej_groups, 0x3c, 1, 0),
	MSC313_FUNCTION("dmic", ssd20xd_dmic_groups, 0x3c, 10, 8),
	MSC313_FUNCTION("i2s", ssd20xd_i2s_groups, 0x3c, 13, 12),
};

static const struct msc313_pinctrl_data ssd20xd_data = {
	.pins = ssd20xd_pins,
	.npins = ARRAY_SIZE(ssd20xd_pins),
	.groups = ssd20xd_groups,
	.ngroups = ARRAY_SIZE(ssd20xd_groups),
	.functions = ssd20xd_functions,
	.nfunctions = ARRAY_SIZE(ssd20xd_functions),
};

static int msc313_get_groups_count(struct pinctrl_dev *pctldev)
{
	struct msc313_pinctrl *pctl = pinctrl_dev_get_drvdata(pctldev);

	return pctl->data->ngroups;
}

static const char *msc313_get_group_name(struct pinctrl_dev *pctldev,
					 unsigned int selector)
{
	struct msc313_pinctrl *pctl = pinctrl_dev_get_drvdata(pctldev);

	return pctl->data->groups[selector].grp.name;
}

static int msc313_get_group_pins(struct pinctrl_dev *pctldev,
				 unsigned int selector,
				 const unsigned int **pins,
				 unsigned int *npins)
{
	struct msc313_pinctrl *pctl = pinctrl_dev_get_drvdata(pctldev);

	*pins = pctl->data->groups[selector].grp.pins;
	*npins = pctl->data->groups[selector].grp.npins;

	return 0;
}

static const struct pinctrl_ops msc313_pctl_ops = {
	.get_groups_count = msc313_get_groups_count,
	.get_group_name = msc313_get_group_name,
	.get_group_pins = msc313_get_group_pins,
	.dt_node_to_map = pinconf_generic_dt_node_to_map_all,
	.dt_free_map = pinctrl_utils_free_map,
};

static int msc313_get_functions_count(struct pinctrl_dev *pctldev)
{
	struct msc313_pinctrl *pctl = pinctrl_dev_get_drvdata(pctldev);

	return pctl->data->nfunctions;
}

static const char *msc313_get_function_name(struct pinctrl_dev *pctldev,
					    unsigned int selector)
{
	struct msc313_pinctrl *pctl = pinctrl_dev_get_drvdata(pctldev);

	return pctl->data->functions[selector].func.name;
}

static int msc313_get_function_groups(struct pinctrl_dev *pctldev,
				      unsigned int selector,
				      const char * const **groups,
				      unsigned int * const ngroups)
{
	struct msc313_pinctrl *pctl = pinctrl_dev_get_drvdata(pctldev);

	*groups = pctl->data->functions[selector].func.groups;
	*ngroups = pctl->data->functions[selector].func.ngroups;

	return 0;
}

static bool msc313_group_has_pins(const struct pingroup *grp,
				  const unsigned int *pins, unsigned int npins)
{
	unsigned int i, j;

	for (i = 0; i < grp->npins; i++)
		for (j = 0; j < npins; j++)
			if (grp->pins[i] == pins[j])
				return true;

	return false;
}

static unsigned int msc313_get_mode(struct msc313_pinctrl *pctl,
				    const struct msc313_function *func)
{
	return (readw(pctl->base + func->reg) & func->mask) >> __ffs(func->mask);
}

static void msc313_set_mode(struct msc313_pinctrl *pctl,
			    const struct msc313_function *func,
			    unsigned int mode)
{
	u16 val;

	val = readw(pctl->base + func->reg);
	val &= ~func->mask;
	val |= (mode << __ffs(func->mask)) & func->mask;
	writew(val, pctl->base + func->reg);
}

/*
 * Another function can still hold some of the pads, for example one set
 * by the bootloader: turn it off, as the vendor code does. Called with
 * the lock held.
 */
static void msc313_release_pins(struct msc313_pinctrl *pctl,
				const unsigned int *pins, unsigned int npins,
				unsigned int keep_func)
{
	const struct msc313_pinctrl_data *data = pctl->data;
	unsigned int i;

	for (i = 0; i < data->ngroups; i++) {
		const struct msc313_group *group = &data->groups[i];
		const struct msc313_function *func;

		if (pctl->group_func[i] == keep_func)
			continue;

		func = &data->functions[pctl->group_func[i]];
		if (msc313_get_mode(pctl, func) != group->mode ||
		    !msc313_group_has_pins(&group->grp, pins, npins))
			continue;

		msc313_set_mode(pctl, func, 0);
	}
}

static int msc313_set_mux(struct pinctrl_dev *pctldev,
			  unsigned int func_selector,
			  unsigned int group_selector)
{
	struct msc313_pinctrl *pctl = pinctrl_dev_get_drvdata(pctldev);
	const struct msc313_group *group = &pctl->data->groups[group_selector];

	guard(spinlock_irqsave)(&pctl->lock);

	msc313_release_pins(pctl, group->grp.pins, group->grp.npins, func_selector);
	msc313_set_mode(pctl, &pctl->data->functions[func_selector], group->mode);

	return 0;
}

/* A pad goes back to the GPIO controller when no function holds it */
static int msc313_gpio_request_enable(struct pinctrl_dev *pctldev,
				      struct pinctrl_gpio_range *range,
				      unsigned int offset)
{
	struct msc313_pinctrl *pctl = pinctrl_dev_get_drvdata(pctldev);

	guard(spinlock_irqsave)(&pctl->lock);

	msc313_release_pins(pctl, &offset, 1, UINT_MAX);

	return 0;
}

static const struct pinmux_ops msc313_pmx_ops = {
	.get_functions_count = msc313_get_functions_count,
	.get_function_name = msc313_get_function_name,
	.get_function_groups = msc313_get_function_groups,
	.set_mux = msc313_set_mux,
	.gpio_request_enable = msc313_gpio_request_enable,
	.strict = true,
};

static int msc313_map_groups(struct device *dev, struct msc313_pinctrl *pctl)
{
	const struct msc313_pinctrl_data *data = pctl->data;
	unsigned int f, i, g, mapped = 0;

	pctl->group_func = devm_kzalloc_objs(dev, *pctl->group_func, data->ngroups);
	if (!pctl->group_func)
		return -ENOMEM;

	for (f = 0; f < data->nfunctions; f++) {
		const struct pinfunction *func = &data->functions[f].func;

		for (i = 0; i < func->ngroups; i++) {
			for (g = 0; g < data->ngroups; g++)
				if (!strcmp(func->groups[i], data->groups[g].grp.name))
					break;

			if (g == data->ngroups)
				return -EINVAL;

			pctl->group_func[g] = f;
			mapped++;
		}
	}

	/* Every group belongs to exactly one function */
	return mapped == data->ngroups ? 0 : -EINVAL;
}

static int msc313_pinctrl_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct msc313_pinctrl *pctl;
	struct pinctrl_dev *pctldev;
	int ret;

	pctl = devm_kzalloc_obj(dev, *pctl);
	if (!pctl)
		return -ENOMEM;

	spin_lock_init(&pctl->lock);

	pctl->data = device_get_match_data(dev);
	if (!pctl->data)
		return -EINVAL;

	pctl->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(pctl->base))
		return PTR_ERR(pctl->base);

	ret = msc313_map_groups(dev, pctl);
	if (ret)
		return dev_err_probe(dev, ret, "invalid pin tables\n");

	pctl->desc.name = dev_name(dev);
	pctl->desc.pins = pctl->data->pins;
	pctl->desc.npins = pctl->data->npins;
	pctl->desc.pctlops = &msc313_pctl_ops;
	pctl->desc.pmxops = &msc313_pmx_ops;
	pctl->desc.owner = THIS_MODULE;

	/*
	 * The mode fields are left as the bootloader set them: the pads
	 * that it routed keep working until a driver selects a state.
	 * Selecting a state turns off the functions that hold its pads.
	 */
	ret = devm_pinctrl_register_and_init(dev, &pctl->desc, pctl, &pctldev);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register pinctrl\n");

	return pinctrl_enable(pctldev);
}

static const struct of_device_id msc313_pinctrl_of_match[] = {
	{ .compatible = "sstar,ssd20xd-pinctrl", .data = &ssd20xd_data },
	{ }
};

MODULE_DEVICE_TABLE(of, msc313_pinctrl_of_match);

static struct platform_driver msc313_pinctrl_driver = {
	.driver = {
		.name = "msc313-pinctrl",
		.of_match_table = msc313_pinctrl_of_match,
	},
	.probe = msc313_pinctrl_probe,
};

module_platform_driver(msc313_pinctrl_driver);

MODULE_DESCRIPTION("MStar/SigmaStar pin controller driver");
MODULE_LICENSE("GPL");
