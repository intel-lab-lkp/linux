// SPDX-License-Identifier: GPL-2.0-only

/*
 * Siflower SF19A2890 peripheral clock and reset manager driver.
 *
 * Each managed block has three registers:
 *   RESET    at base + 0x0  - per-peripheral reset bitmasks
 *   CLK_GATE at base + 0x4  - one bit per clock gate
 *   BOE      at base + 0xc  - shared Bus Output Enable; bits [1:0] must be set
 *                             for any APB peripheral in the block to respond
 */

#include <linux/clk-provider.h>
#include <linux/device-id/of.h>
#include <linux/io.h>
#include <linux/platform_device.h>
#include <linux/reset-controller.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#include <dt-bindings/clock/siflower,sf19a2890-periph-crm.h>

#define REG_RESET	0x0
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
	const u32 *reset_masks;
	unsigned int num_resets;
};

struct sf19a2890_periphcrm {
	void __iomem *base;
	spinlock_t lock;	/* serializes all register updates */
	struct reset_controller_dev rcdev;
	const u32 *reset_masks;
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
	unsigned long flags;
	u32 reg;

	spin_lock_irqsave(&crm->lock, flags);
	reg = readl(crm->base + REG_CLK_GATE);
	writel(reg | BIT(gate->idx), crm->base + REG_CLK_GATE);
	writel(BOE_EN, crm->base + REG_BOE);
	spin_unlock_irqrestore(&crm->lock, flags);
	return 0;
}

static void sf19a2890_periphclk_disable(struct clk_hw *hw)
{
	struct sf19a2890_periphclk *gate = hw_to_periphclk(hw);
	struct sf19a2890_periphcrm *crm = gate->crm;
	unsigned long flags;
	u32 reg;

	spin_lock_irqsave(&crm->lock, flags);
	reg = readl(crm->base + REG_CLK_GATE);
	reg &= ~BIT(gate->idx);
	writel(reg, crm->base + REG_CLK_GATE);
	if (reg == 0)
		writel(0, crm->base + REG_BOE);
	spin_unlock_irqrestore(&crm->lock, flags);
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

static inline struct sf19a2890_periphcrm *
rcdev_to_periphcrm(struct reset_controller_dev *rcdev)
{
	return container_of(rcdev, struct sf19a2890_periphcrm, rcdev);
}

static int sf19a2890_periphcrm_reset_update(struct reset_controller_dev *rcdev,
					    unsigned long id, bool assert)
{
	struct sf19a2890_periphcrm *crm = rcdev_to_periphcrm(rcdev);
	unsigned long flags;
	u32 reg;

	spin_lock_irqsave(&crm->lock, flags);
	reg = readl(crm->base + REG_RESET);
	if (assert)
		reg |= crm->reset_masks[id];
	else
		reg &= ~crm->reset_masks[id];
	writel(reg, crm->base + REG_RESET);
	spin_unlock_irqrestore(&crm->lock, flags);
	return 0;
}

static int sf19a2890_periphcrm_reset_assert(struct reset_controller_dev *rcdev,
					    unsigned long id)
{
	return sf19a2890_periphcrm_reset_update(rcdev, id, true);
}

static int
sf19a2890_periphcrm_reset_deassert(struct reset_controller_dev *rcdev,
				   unsigned long id)
{
	return sf19a2890_periphcrm_reset_update(rcdev, id, false);
}

static int sf19a2890_periphcrm_reset_status(struct reset_controller_dev *rcdev,
					    unsigned long id)
{
	struct sf19a2890_periphcrm *crm = rcdev_to_periphcrm(rcdev);

	return !!(readl(crm->base + REG_RESET) & crm->reset_masks[id]);
}

static const struct reset_control_ops sf19a2890_periphcrm_reset_ops = {
	.assert = sf19a2890_periphcrm_reset_assert,
	.deassert = sf19a2890_periphcrm_reset_deassert,
	.status = sf19a2890_periphcrm_reset_status,
};

#define GATE(_name, _bit, _flags) { .name = _name, .bit = _bit, .flags = _flags }

#define CRM_DATA(_g, _r)						\
	{								\
		.gates = sf19a2890_##_g##_gates,			\
		.num_gates = ARRAY_SIZE(sf19a2890_##_g##_gates),	\
		.reset_masks = sf19a2890_##_r##_resets,			\
		.num_resets = ARRAY_SIZE(sf19a2890_##_r##_resets),	\
	}

static const u32 sf19a2890_single_resets[] = { BIT(0) };

static const struct sf19a2890_periphcrm_gate sf19a2890_gmac_gates[] = {
	[CLK_GMAC_BUS] = GATE("gmac", 0, 0),
	[CLK_GMAC_REG] = GATE("gmac_pclk", 1, 0),
	[CLK_GMAC_TX_REF] = GATE("gmac_byp_ref", 2, 0),
	[CLK_GMAC_TSU] = GATE("ethtsu", 3, 0),
};

static const u32 sf19a2890_gmac_resets[] = { [RST_GMAC] = GENMASK(1, 0) };

static const struct sf19a2890_periphcrm_data sf19a2890_gmac_crm =
	CRM_DATA(gmac, gmac);

static const struct sf19a2890_periphcrm_gate sf19a2890_wlan24_gates[] = {
	[CLK_WLAN24_AXIS] = GATE("wlan24_axis", 0, 0),
	[CLK_WLAN24_AXIM] = GATE("wlan24_axim", 1, 0),
	[CLK_WLAN24_PLF] = GATE("wlan24_plf", 2, 0),
};

static const struct sf19a2890_periphcrm_gate sf19a2890_wlan5_gates[] = {
	[CLK_WLAN5_AXIS] = GATE("wlan5_axis", 0, 0),
	[CLK_WLAN5_AXIM] = GATE("wlan5_axim", 1, 0),
	[CLK_WLAN5_PLF] = GATE("wlan5_plf", 2, 0),
};

static const u32 sf19a2890_wlan_resets[] = { GENMASK(2, 0) };

static const struct sf19a2890_periphcrm_data sf19a2890_wlan24_crm =
	CRM_DATA(wlan24, wlan);

static const struct sf19a2890_periphcrm_data sf19a2890_wlan5_crm =
	CRM_DATA(wlan5, wlan);

static const struct sf19a2890_periphcrm_gate sf19a2890_rf_gates[] = {
	[CLK_RF_TEST] = GATE("rf_dft", 0, 0),
	[CLK_RF_AXIS] = GATE("rf_axis", 1, 0),
	[CLK_RF_BOOT] = GATE("rf_boot", 2, 0),
	[CLK_RF_LP] = GATE("rf_lp", 3, 0),
};

static const struct sf19a2890_periphcrm_data sf19a2890_rf_crm =
	CRM_DATA(rf, wlan);

/* Nothing describes a consumer of usb_axim, and gating it is not safe */
static const struct sf19a2890_periphcrm_gate sf19a2890_usb_gates[] = {
	[CLK_USB] = GATE("usb", 0, 0),
	[CLK_USB_AXIM] = GATE("usb_axim", 2, CLK_IS_CRITICAL),
	[CLK_USB_PHY_REF] = GATE("usbphy_ref", 3, 0),
};

static const u32 sf19a2890_usb_resets[] = {
	[RST_USB] = GENMASK(2, 0),
	[RST_USB_PHY_POR] = BIT(3),
	[RST_USB_PHY] = BIT(4),
};

static const struct sf19a2890_periphcrm_data sf19a2890_usb_crm =
	CRM_DATA(usb, usb);

static const struct sf19a2890_periphcrm_gate sf19a2890_spi_gates[] = {
	[CLK_SPI_APB] = GATE("spi_apb", 4, 0),
	[CLK_SPI_SSP] = GATE("spi_ssp", 5, 0),
};

static const u32 sf19a2890_spi_resets[] = { [RST_SPI] = GENMASK(5, 4) };

static const struct sf19a2890_periphcrm_data sf19a2890_spi_crm =
	CRM_DATA(spi, spi);

/* UART0 carries the console from the bootloader on */
static const struct sf19a2890_periphcrm_gate sf19a2890_uart_gates[] = {
	[CLK_UART0_APB] = GATE("uart0_apb", 0, CLK_IS_CRITICAL),
	[CLK_UART1_APB] = GATE("uart1_apb", 1, 0),
	[CLK_UART2_APB] = GATE("uart2_apb", 2, 0),
	[CLK_UART0] = GATE("uart0", 4, CLK_IS_CRITICAL),
	[CLK_UART1] = GATE("uart1", 5, 0),
	[CLK_UART2] = GATE("uart2", 6, 0),
};

static const u32 sf19a2890_uart_resets[] = {
	[RST_UART0] = BIT(0) | BIT(4),
	[RST_UART1] = BIT(1) | BIT(5),
	[RST_UART2] = BIT(2) | BIT(6),
};

static const struct sf19a2890_periphcrm_data sf19a2890_uart_crm =
	CRM_DATA(uart, uart);

#define SINGLE_CRM(_name)						\
	static const struct sf19a2890_periphcrm_gate sf19a2890_##_name##_gates[] = { \
		GATE(#_name, 0, 0),					\
	};								\
	static const struct sf19a2890_periphcrm_data sf19a2890_##_name##_crm = \
		CRM_DATA(_name, single)

SINGLE_CRM(i2c0);
SINGLE_CRM(pwm);
SINGLE_CRM(timer);
SINGLE_CRM(wdt);
SINGLE_CRM(gpio);

static int sf19a2890_periphcrm_probe(struct platform_device *pdev)
{
	const struct sf19a2890_periphcrm_data *data;
	struct device *dev = &pdev->dev;
	struct sf19a2890_periphclk *gates;
	struct sf19a2890_periphcrm *crm;
	u32 valid_gates = 0;
	unsigned int i;
	int ret;
	u32 reg;

	data = device_get_match_data(dev);
	if (!data)
		return -EINVAL;

	crm = devm_kzalloc(dev, struct_size(crm, clk_data.hws, data->num_gates),
			   GFP_KERNEL);
	if (!crm)
		return -ENOMEM;

	crm->clk_data.num = data->num_gates;

	gates = devm_kcalloc(dev, data->num_gates, sizeof(*gates), GFP_KERNEL);
	if (!gates)
		return -ENOMEM;

	crm->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(crm->base))
		return PTR_ERR(crm->base);

	spin_lock_init(&crm->lock);

	crm->reset_masks = data->reset_masks;
	crm->rcdev.owner = THIS_MODULE;
	crm->rcdev.nr_resets = data->num_resets;
	crm->rcdev.ops = &sf19a2890_periphcrm_reset_ops;
	crm->rcdev.of_node = dev->of_node;

	ret = devm_reset_controller_register(dev, &crm->rcdev);
	if (ret)
		return ret;

	/*
	 * Clear any stale bits outside the block's gates so the BOE-disable
	 * check in periphclk_disable() works correctly.
	 */
	for (i = 0; i < data->num_gates; i++)
		valid_gates |= BIT(data->gates[i].bit);
	reg = readl(crm->base + REG_CLK_GATE) & valid_gates;
	writel(reg, crm->base + REG_CLK_GATE);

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

		ret = devm_clk_hw_register(dev, &gates[i].hw);
		if (ret)
			return dev_err_probe(dev, ret,
					     "failed to register gate %u\n", i);

		crm->clk_data.hws[i] = &gates[i].hw;
	}

	return devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get,
					   &crm->clk_data);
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
		.name		= "sf19a2890-periph-crm",
		.of_match_table	= sf19a2890_periphcrm_dt_ids,
	},
};
builtin_platform_driver(sf19a2890_periphcrm_driver);
