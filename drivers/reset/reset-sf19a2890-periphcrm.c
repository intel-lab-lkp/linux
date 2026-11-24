// SPDX-License-Identifier: GPL-2.0-only
/*
 * Siflower SF19A2890 peripheral reset driver
 *
 * The peripheral clock and reset managers keep their resets in the first
 * register of the block. Their clock driver creates an auxiliary device for
 * them and passes the mapped registers in its platform data.
 */

#include <linux/auxiliary_bus.h>
#include <linux/bits.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/reset-controller.h>
#include <linux/spinlock.h>

#include <dt-bindings/clock/siflower,sf19a2890-periph-crm.h>

#define REG_RESET	0x0

struct sf19a2890_periphrst_data {
	const u32 *masks;
	unsigned int num_resets;
};

struct sf19a2890_periphrst {
	struct reset_controller_dev rcdev;
	void __iomem *base;
	spinlock_t lock;	/* serializes reset register updates */
	const u32 *masks;
};

static inline struct sf19a2890_periphrst *
rcdev_to_periphrst(struct reset_controller_dev *rcdev)
{
	return container_of(rcdev, struct sf19a2890_periphrst, rcdev);
}

static int sf19a2890_periphrst_update(struct reset_controller_dev *rcdev,
				      unsigned long id, bool assert)
{
	struct sf19a2890_periphrst *rst = rcdev_to_periphrst(rcdev);
	u32 reg;

	guard(spinlock_irqsave)(&rst->lock);
	reg = readl(rst->base + REG_RESET);
	if (assert)
		reg |= rst->masks[id];
	else
		reg &= ~rst->masks[id];
	writel(reg, rst->base + REG_RESET);
	return 0;
}

static int sf19a2890_periphrst_assert(struct reset_controller_dev *rcdev,
				      unsigned long id)
{
	return sf19a2890_periphrst_update(rcdev, id, true);
}

static int sf19a2890_periphrst_deassert(struct reset_controller_dev *rcdev,
					unsigned long id)
{
	return sf19a2890_periphrst_update(rcdev, id, false);
}

static int sf19a2890_periphrst_status(struct reset_controller_dev *rcdev,
				      unsigned long id)
{
	struct sf19a2890_periphrst *rst = rcdev_to_periphrst(rcdev);

	return !!(readl(rst->base + REG_RESET) & rst->masks[id]);
}

static const struct reset_control_ops sf19a2890_periphrst_ops = {
	.assert = sf19a2890_periphrst_assert,
	.deassert = sf19a2890_periphrst_deassert,
	.status = sf19a2890_periphrst_status,
};

#define RST_DATA(_name)							\
	static const struct sf19a2890_periphrst_data sf19a2890_##_name##_rst = { \
		.masks = sf19a2890_##_name##_masks,			\
		.num_resets = ARRAY_SIZE(sf19a2890_##_name##_masks),	\
	}

/*
 * A reset that covers several bits drives the reset lines of all the clock
 * domains of one IP, which have to be asserted together.
 */
static const u32 sf19a2890_single_masks[] = { BIT(0) };

RST_DATA(single);

/* The two sides of an asynchronous AXI bridge */
static const u32 sf19a2890_gmac_masks[] = { [RST_GMAC] = GENMASK(1, 0) };

RST_DATA(gmac);

/* The AXI slave, AXI master and platform domains */
static const u32 sf19a2890_wlan_masks[] = { GENMASK(2, 0) };

RST_DATA(wlan);

/* The DWC2 controller's clock domains, then the PHY's */
static const u32 sf19a2890_usb_masks[] = {
	[RST_USB] = GENMASK(2, 0),
	[RST_USB_PHY_POR] = BIT(3),
	[RST_USB_PHY] = BIT(4),
};

RST_DATA(usb);

/* The PL022's PRESETn and nSSPRST */
static const u32 sf19a2890_spi_masks[] = { [RST_SPI] = GENMASK(5, 4) };

RST_DATA(spi);

/* Each PL011's PRESETn and nUARTRST */
static const u32 sf19a2890_uart_masks[] = {
	[RST_UART0] = BIT(0) | BIT(4),
	[RST_UART1] = BIT(1) | BIT(5),
	[RST_UART2] = BIT(2) | BIT(6),
};

RST_DATA(uart);

static const struct of_device_id sf19a2890_periphrst_ids[] = {
	{ .compatible = "siflower,sf19a2890-gmac-crm", .data = &sf19a2890_gmac_rst },
	{ .compatible = "siflower,sf19a2890-gpio-crm", .data = &sf19a2890_single_rst },
	{ .compatible = "siflower,sf19a2890-i2c-crm", .data = &sf19a2890_single_rst },
	{ .compatible = "siflower,sf19a2890-pwm-crm", .data = &sf19a2890_single_rst },
	{ .compatible = "siflower,sf19a2890-rf-crm", .data = &sf19a2890_wlan_rst },
	{ .compatible = "siflower,sf19a2890-spi-crm", .data = &sf19a2890_spi_rst },
	{ .compatible = "siflower,sf19a2890-timer-crm", .data = &sf19a2890_single_rst },
	{ .compatible = "siflower,sf19a2890-uart-crm", .data = &sf19a2890_uart_rst },
	{ .compatible = "siflower,sf19a2890-usb-crm", .data = &sf19a2890_usb_rst },
	{ .compatible = "siflower,sf19a2890-wdt-crm", .data = &sf19a2890_single_rst },
	{ .compatible = "siflower,sf19a2890-wlan24-crm", .data = &sf19a2890_wlan_rst },
	{ .compatible = "siflower,sf19a2890-wlan5-crm", .data = &sf19a2890_wlan_rst },
	{ /* sentinel */ }
};

static int sf19a2890_periphrst_probe(struct auxiliary_device *adev,
				     const struct auxiliary_device_id *id)
{
	const struct sf19a2890_periphrst_data *data;
	struct device *dev = &adev->dev;
	const struct of_device_id *match;
	struct sf19a2890_periphrst *rst;

	/* The OF node is the parent's, so device_get_match_data() cannot be used */
	match = of_match_node(sf19a2890_periphrst_ids, dev->of_node);
	if (!match)
		return -ENODEV;
	data = match->data;

	rst = devm_kzalloc(dev, sizeof(*rst), GFP_KERNEL);
	if (!rst)
		return -ENOMEM;

	rst->base = (void __iomem __force *)dev_get_platdata(dev);
	if (!rst->base)
		return -EINVAL;

	spin_lock_init(&rst->lock);
	rst->masks = data->masks;
	rst->rcdev.owner = THIS_MODULE;
	rst->rcdev.nr_resets = data->num_resets;
	rst->rcdev.ops = &sf19a2890_periphrst_ops;
	rst->rcdev.of_node = dev->of_node;
	rst->rcdev.dev = dev;

	return devm_reset_controller_register(dev, &rst->rcdev);
}

static const struct auxiliary_device_id sf19a2890_periphrst_aux_ids[] = {
	{ .name = "clk_sf19a2890_periphcrm.reset" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(auxiliary, sf19a2890_periphrst_aux_ids);

static struct auxiliary_driver sf19a2890_periphrst_driver = {
	.probe = sf19a2890_periphrst_probe,
	.id_table = sf19a2890_periphrst_aux_ids,
};
module_auxiliary_driver(sf19a2890_periphrst_driver);

MODULE_AUTHOR("Chuanhong Guo <gch981213@gmail.com>");
MODULE_AUTHOR("Joseph Telaak <joseph@telaak.dev>");
MODULE_DESCRIPTION("Siflower SF19A2890 peripheral reset driver");
MODULE_LICENSE("GPL");
