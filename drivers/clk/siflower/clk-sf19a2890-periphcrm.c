// SPDX-License-Identifier: GPL-2.0-only

/*
 * Siflower SF19A2890 peripheral clock and reset manager driver.
 *
 * Each managed block has three registers:
 *   RESET    at base + 0x0  - per-peripheral reset bitmasks
 *   CLK_GATE at base + 0x4  - one bit per clock gate
 *   BOE      at base + 0xc  - shared Bus Output Enable; bits [1:0] must be set
 *                             for any APB peripheral in the block to respond
 *
 * The resets are left to the reset driver, through an auxiliary device that
 * shares this driver's regmap.
 */

#include <linux/auxiliary_bus.h>
#include <linux/clk-provider.h>
#include <linux/device-id/of.h>
#include <linux/idr.h>
#include <linux/io.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#include <dt-bindings/clock/siflower,sf19a2890-periph-crm.h>

#define REG_CLK_GATE	0x4
#define REG_BOE		0xc
#define BOE_EN		GENMASK(1, 0)

struct sf19a2890_periphcrm_gate {
	const char *name;
	u8 bit;
	unsigned long flags;
};

struct sf19a2890_periphcrm_data {
	const struct sf19a2890_periphcrm_gate *gates;
	unsigned int num_gates;
};

struct sf19a2890_periphcrm {
	void __iomem *base;
	spinlock_t lock;	/* serializes gate and BOE updates */
	u32 valid_gates;	/* the gates the block has */
	struct clk_hw_onecell_data clk_data;
};

struct sf19a2890_periphclk {
	struct sf19a2890_periphcrm *crm;
	struct clk_hw hw;
	u32 idx;
};

static inline struct sf19a2890_periphclk *hw_to_periphclk(struct clk_hw *hw)
{
	return container_of(hw, struct sf19a2890_periphclk, hw);
}

static int sf19a2890_periphclk_enable(struct clk_hw *hw)
{
	struct sf19a2890_periphclk *gate = hw_to_periphclk(hw);
	struct sf19a2890_periphcrm *crm = gate->crm;
	u32 reg;

	guard(spinlock_irqsave)(&crm->lock);
	reg = readl(crm->base + REG_CLK_GATE);
	writel(reg | BIT(gate->idx), crm->base + REG_CLK_GATE);
	writel(BOE_EN, crm->base + REG_BOE);

	return 0;
}

static void sf19a2890_periphclk_disable(struct clk_hw *hw)
{
	struct sf19a2890_periphclk *gate = hw_to_periphclk(hw);
	struct sf19a2890_periphcrm *crm = gate->crm;
	u32 reg;

	guard(spinlock_irqsave)(&crm->lock);
	reg = readl(crm->base + REG_CLK_GATE);
	reg &= ~BIT(gate->idx);
	writel(reg, crm->base + REG_CLK_GATE);
	/* The bus output goes off with the block's last gate */
	if (!(reg & crm->valid_gates))
		writel(0, crm->base + REG_BOE);
}

static int sf19a2890_periphclk_is_enabled(struct clk_hw *hw)
{
	struct sf19a2890_periphclk *gate = hw_to_periphclk(hw);
	struct sf19a2890_periphcrm *crm = gate->crm;

	return !!(readl(crm->base + REG_CLK_GATE) & BIT(gate->idx));
}

static const struct clk_ops sf19a2890_periphclk_ops = {
	.enable = sf19a2890_periphclk_enable,
	.disable = sf19a2890_periphclk_disable,
	.is_enabled = sf19a2890_periphclk_is_enabled,
};

#define GATE(_name, _bit, _flags) { .name = _name, .bit = _bit, .flags = _flags }

#define CRM_DATA(_g)							\
	{								\
		.gates = sf19a2890_##_g##_gates,			\
		.num_gates = ARRAY_SIZE(sf19a2890_##_g##_gates),	\
	}

static const struct sf19a2890_periphcrm_gate sf19a2890_gmac_gates[] = {
	[CLK_GMAC_BUS] = GATE("gate_gmac", 0, 0),
	[CLK_GMAC_REG] = GATE("gate_gmac_pclk", 1, 0),
	[CLK_GMAC_TX_REF] = GATE("gate_gmac_byp_ref", 2, 0),
	[CLK_GMAC_TSU] = GATE("gate_ethtsu", 3, 0),
};

static const struct sf19a2890_periphcrm_data sf19a2890_gmac_crm =
	CRM_DATA(gmac);

static const struct sf19a2890_periphcrm_gate sf19a2890_wlan24_gates[] = {
	[CLK_WLAN24_AXIS] = GATE("gate_wlan24_axis", 0, 0),
	[CLK_WLAN24_AXIM] = GATE("gate_wlan24_axim", 1, 0),
	[CLK_WLAN24_PLF] = GATE("gate_wlan24_plf", 2, 0),
};

static const struct sf19a2890_periphcrm_gate sf19a2890_wlan5_gates[] = {
	[CLK_WLAN5_AXIS] = GATE("gate_wlan5_axis", 0, 0),
	[CLK_WLAN5_AXIM] = GATE("gate_wlan5_axim", 1, 0),
	[CLK_WLAN5_PLF] = GATE("gate_wlan5_plf", 2, 0),
};

static const struct sf19a2890_periphcrm_data sf19a2890_wlan24_crm =
	CRM_DATA(wlan24);

static const struct sf19a2890_periphcrm_data sf19a2890_wlan5_crm =
	CRM_DATA(wlan5);

static const struct sf19a2890_periphcrm_gate sf19a2890_rf_gates[] = {
	[CLK_RF_TEST] = GATE("gate_rf_dft", 0, 0),
	[CLK_RF_AXIS] = GATE("gate_rf_axis", 1, 0),
	[CLK_RF_BOOT] = GATE("gate_rf_boot", 2, 0),
	[CLK_RF_LP] = GATE("gate_rf_lp", 3, 0),
};

static const struct sf19a2890_periphcrm_data sf19a2890_rf_crm =
	CRM_DATA(rf);

/*
 * The dwc2 binding has no clock for the controller's AXI master port, so
 * nothing would keep usb_axim on, and gating it while the controller is busy
 * stalls the bus and hangs the SoC. It can stop being critical once the
 * binding takes that clock.
 */
static const struct sf19a2890_periphcrm_gate sf19a2890_usb_gates[] = {
	[CLK_USB] = GATE("gate_usb", 0, 0),
	[CLK_USB_AXIM] = GATE("gate_usb_axim", 2, CLK_IS_CRITICAL),
	[CLK_USB_PHY_REF] = GATE("gate_usbphy_ref", 3, 0),
};

static const struct sf19a2890_periphcrm_data sf19a2890_usb_crm =
	CRM_DATA(usb);

static const struct sf19a2890_periphcrm_gate sf19a2890_spi_gates[] = {
	[CLK_SPI_APB] = GATE("gate_spi_apb", 4, 0),
	[CLK_SPI_SSP] = GATE("gate_spi_ssp", 5, 0),
};

static const struct sf19a2890_periphcrm_data sf19a2890_spi_crm =
	CRM_DATA(spi);

/* UART0 carries the console from the bootloader on */
static const struct sf19a2890_periphcrm_gate sf19a2890_uart_gates[] = {
	[CLK_UART0_APB] = GATE("gate_uart0_apb", 0, CLK_IS_CRITICAL),
	[CLK_UART1_APB] = GATE("gate_uart1_apb", 1, 0),
	[CLK_UART2_APB] = GATE("gate_uart2_apb", 2, 0),
	[CLK_UART0] = GATE("gate_uart0", 4, CLK_IS_CRITICAL),
	[CLK_UART1] = GATE("gate_uart1", 5, 0),
	[CLK_UART2] = GATE("gate_uart2", 6, 0),
};

static const struct sf19a2890_periphcrm_data sf19a2890_uart_crm =
	CRM_DATA(uart);

#define SINGLE_CRM(_name)						\
	static const struct sf19a2890_periphcrm_gate sf19a2890_##_name##_gates[] = { \
		GATE("gate_" #_name, 0, 0),				\
	};								\
	static const struct sf19a2890_periphcrm_data sf19a2890_##_name##_crm = \
		CRM_DATA(_name)

SINGLE_CRM(i2c0);
SINGLE_CRM(pwm);
SINGLE_CRM(timer);
SINGLE_CRM(wdt);
SINGLE_CRM(gpio);

static const struct regmap_config sf19a2890_periphcrm_regmap_config = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = 4,
	.max_register = REG_BOE,
};

static DEFINE_IDA(sf19a2890_periphcrm_ida);

static void sf19a2890_periphcrm_ida_free(void *data)
{
	ida_free(&sf19a2890_periphcrm_ida, (uintptr_t)data);
}

static int sf19a2890_periphcrm_probe(struct platform_device *pdev)
{
	const struct sf19a2890_periphcrm_data *data;
	struct sf19a2890_periphclk *gates;
	struct sf19a2890_periphcrm *crm;
	struct device *dev = &pdev->dev;
	struct auxiliary_device *adev;
	struct regmap *regmap;
	unsigned int i;
	int ret, id;

	data = device_get_match_data(dev);
	if (!data)
		return -EINVAL;

	crm = devm_kzalloc_flex(dev, *crm, clk_data.hws, data->num_gates);
	if (!crm)
		return -ENOMEM;

	crm->clk_data.num = data->num_gates;

	gates = devm_kzalloc_objs(dev, *gates, data->num_gates);
	if (!gates)
		return -ENOMEM;

	crm->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(crm->base))
		return PTR_ERR(crm->base);

	/* For the reset driver, which finds it with dev_get_regmap() */
	regmap = devm_regmap_init_mmio(dev, crm->base,
				       &sf19a2890_periphcrm_regmap_config);
	if (IS_ERR(regmap))
		return PTR_ERR(regmap);

	spin_lock_init(&crm->lock);

	for (i = 0; i < data->num_gates; i++)
		crm->valid_gates |= BIT(data->gates[i].bit);

	for (i = 0; i < data->num_gates; i++) {
		const struct clk_parent_data parent = { .index = i };
		struct clk_init_data init = {
			.name = data->gates[i].name,
			.ops = &sf19a2890_periphclk_ops,
			.parent_data = &parent,
			.num_parents = 1,
			.flags = data->gates[i].flags,
		};

		gates[i].crm = crm;
		gates[i].idx = data->gates[i].bit;
		gates[i].hw.init = &init;
		crm->clk_data.hws[i] = &gates[i].hw;

		ret = devm_clk_hw_register(dev, &gates[i].hw);
		if (ret)
			return dev_err_probe(dev, ret,
					     "failed to register gate %u\n", i);
	}

	ret = devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get,
					  &crm->clk_data);
	if (ret)
		return ret;

	/* Each block gets a reset device of its own, so they need distinct IDs */
	id = ida_alloc(&sf19a2890_periphcrm_ida, GFP_KERNEL);
	if (id < 0)
		return id;

	ret = devm_add_action_or_reset(dev, sf19a2890_periphcrm_ida_free,
				       (void *)(uintptr_t)id);
	if (ret)
		return ret;

	adev = __devm_auxiliary_device_create(dev, KBUILD_MODNAME, "reset",
					      NULL, id);
	if (!adev)
		return dev_err_probe(dev, -ENODEV, "failed to create the reset device\n");

	return 0;
}

static const struct of_device_id sf19a2890_periphcrm_dt_ids[] = {
	{ .compatible = "siflower,sf19a2890-gmac-crm", .data = &sf19a2890_gmac_crm },
	{ .compatible = "siflower,sf19a2890-gpio-crm", .data = &sf19a2890_gpio_crm },
	{ .compatible = "siflower,sf19a2890-i2c-crm", .data = &sf19a2890_i2c0_crm },
	{ .compatible = "siflower,sf19a2890-pwm-crm", .data = &sf19a2890_pwm_crm },
	{ .compatible = "siflower,sf19a2890-rf-crm", .data = &sf19a2890_rf_crm },
	{ .compatible = "siflower,sf19a2890-spi-crm", .data = &sf19a2890_spi_crm },
	{ .compatible = "siflower,sf19a2890-timer-crm", .data = &sf19a2890_timer_crm },
	{ .compatible = "siflower,sf19a2890-uart-crm", .data = &sf19a2890_uart_crm },
	{ .compatible = "siflower,sf19a2890-usb-crm", .data = &sf19a2890_usb_crm },
	{ .compatible = "siflower,sf19a2890-wdt-crm", .data = &sf19a2890_wdt_crm },
	{ .compatible = "siflower,sf19a2890-wlan24-crm", .data = &sf19a2890_wlan24_crm },
	{ .compatible = "siflower,sf19a2890-wlan5-crm", .data = &sf19a2890_wlan5_crm },
	{ /* sentinel */ }
};

static struct platform_driver sf19a2890_periphcrm_driver = {
	.probe	= sf19a2890_periphcrm_probe,
	.driver = {
		.name			= "sf19a2890-periph-crm",
		.of_match_table		= sf19a2890_periphcrm_dt_ids,
		.suppress_bind_attrs	= true,
	},
};
builtin_platform_driver(sf19a2890_periphcrm_driver);
