// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek MT6375 Type-C port controller (TCPCI compliant)
 *
 * Based on the MT6370 driver; vendor register setup from the MediaTek
 * downstream MT6375 TCPC driver.
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeirq.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/usb/tcpci.h>
#include <linux/usb/tcpm.h>

#define MT6375_REG_PHYCTRL1	0x80
#define MT6375_REG_PHYCTRL2	0x81
#define MT6375_REG_PHYCTRL3	0x82
#define MT6375_REG_PHYCTRL7	0x86
#define MT6375_REG_VCONCTRL3	0x8c
#define MT6375_REG_SYSCTRL1	0x8f
#define MT6375_AUTOIDLE_MASK	BIT(3)
#define MT6375_REG_PHYCTRL9	0xac
#define MT6375_REG_TCPCCTRL1	0xb1
#define MT6375_REG_TCPCCTRL2	0xb2
#define MT6375_REG_TCPCCTRL3	0xb3
#define MT6375_REG_LPWRCTRL5	0xbd
#define MT6375_REG_WATCHDOGCTRL	0xbe
#define MT6375_REG_HILOCTRL9	0xc8
#define MT6375_REG_SHIELDCTRL1	0xca

/* The alerts tcpci_irq() handles for this controller */
#define MT6375_ALERT_MASK	(TCPC_ALERT_TX_SUCCESS | TCPC_ALERT_TX_FAILED | \
				 TCPC_ALERT_TX_DISCARDED | TCPC_ALERT_RX_STATUS | \
				 TCPC_ALERT_RX_HARD_RST | TCPC_ALERT_CC_STATUS | \
				 TCPC_ALERT_FAULT | TCPC_ALERT_POWER_STATUS)

#define MT6375_VENDOR_ID	0x29cf
#define MT6375_PRODUCT_ID	0x6375

#define MT6375_REG_BC12_CTRL	0x150
#define MT6375_BC12_ENABLE	BIT(7)
#define MT6375_BC12_DCD_MASK	GENMASK(5, 4)
#define MT6375_BC12_DCD_600MS	2
#define MT6375_REG_BC12_STATUS	0x151
#define MT6375_BC12_PORT_MASK	GENMASK(3, 0)
#define MT6375_BC12_SDP		0xd
#define MT6375_BC12_CDP		0xe
#define MT6375_BC12_DCP		0xf
#define MT6375_REG_BC12_IRQ	0x1d3
#define MT6375_BC12_IRQ_DONE	BIT(7)
#define MT6375_BC12_TIMEOUT_MS	850

struct mt6375_tcpc {
	struct device *dev;
	struct regulator *vbus;
	struct phy *usb2_phy;
	int bc12_irq;
	bool bc12_done;
	struct tcpci *tcpci;
	struct tcpci_data tcpci_data;
	bool sourcing_vbus;
};

static const struct reg_sequence mt6375_tcpc_init_seq[] = {
	REG_SEQ0(MT6375_REG_TCPCCTRL1, 0x14),	/* tTCPCFilter 500 us */
	REG_SEQ0(MT6375_REG_TCPCCTRL2, 0x00),	/* DRP toggle cycle 51.2 ms */
	REG_SEQ0(MT6375_REG_TCPCCTRL3, 0x34),	/* DRP duty 308/1024 (LSB) */
	REG_SEQ0(MT6375_REG_TCPCCTRL3 + 1, 0x01),	/* (MSB) */
	REG_SEQ0(MT6375_REG_PHYCTRL1, 0x74),
	REG_SEQ0(MT6375_REG_PHYCTRL2, 0x3a),
	REG_SEQ0(MT6375_REG_PHYCTRL3, 0x82),
	REG_SEQ0(MT6375_REG_PHYCTRL7, 0x36),
	REG_SEQ0(MT6375_REG_PHYCTRL9, 0x3c),
	REG_SEQ0(MT6375_REG_VCONCTRL3, 0x11),	/* VCONN current limit, OVP */
	REG_SEQ0(MT6375_REG_LPWRCTRL5, 0x2f),	/* VBUS valid debounce 375 us */
	REG_SEQ0(MT6375_REG_HILOCTRL9, 0xaa),	/* CC filter 250 us */
	REG_SEQ(MT6375_REG_SYSCTRL1, 0xb8, 1000),	/* shipping off, autoidle */
};

static int mt6375_tcpc_init(struct tcpci *tcpci, struct tcpci_data *data)
{
	int ret;

	ret = regmap_multi_reg_write(data->regmap, mt6375_tcpc_init_seq,
				     ARRAY_SIZE(mt6375_tcpc_init_seq));
	if (ret)
		return ret;

	/* CC open for 40 ms on PMIC system undervoltage */
	ret = regmap_set_bits(data->regmap, MT6375_REG_SHIELDCTRL1, BIT(4));
	if (ret)
		return ret;

	/* Auto discharge timer */
	return regmap_set_bits(data->regmap, MT6375_REG_WATCHDOGCTRL, BIT(6));
}

static int mt6375_tcpc_set_vconn(struct tcpci *tcpci, struct tcpci_data *data,
				 bool enable)
{
	return regmap_update_bits(data->regmap, MT6375_REG_SYSCTRL1,
				  MT6375_AUTOIDLE_MASK,
				  enable ? 0 : MT6375_AUTOIDLE_MASK);
}

static int mt6375_tcpc_set_vbus(struct tcpci *tcpci, struct tcpci_data *data,
				bool source, bool sink)
{
	struct mt6375_tcpc *priv = container_of(data, struct mt6375_tcpc,
						tcpci_data);
	int ret;

	if (source == priv->sourcing_vbus)
		return 0;

	if (source)
		ret = regulator_enable(priv->vbus);
	else
		ret = regulator_disable(priv->vbus);
	if (ret)
		return ret;

	priv->sourcing_vbus = source;
	return 0;
}

static irqreturn_t mt6375_tcpc_bc12_irq(int irq, void *dev_id)
{
	struct mt6375_tcpc *priv = dev_id;

	WRITE_ONCE(priv->bc12_done, true);

	return IRQ_HANDLED;
}

static int mt6375_tcpc_start_bc12(struct tcpci *tcpci, struct tcpci_data *data)
{
	struct mt6375_tcpc *priv = container_of(data, struct mt6375_tcpc,
						tcpci_data);
	struct regmap *regmap = data->regmap;
	int ret;

	ret = regmap_clear_bits(regmap, MT6375_REG_BC12_CTRL,
				MT6375_BC12_ENABLE);
	if (ret)
		return ret;

	/* Ignore a result left by the previous attachment or bootloader. */
	ret = regmap_write(regmap, MT6375_REG_BC12_IRQ, MT6375_BC12_IRQ_DONE);
	if (ret)
		return ret;

	/* The PHY may not be in use by the USB controller yet */
	ret = phy_init(priv->usb2_phy);
	if (ret)
		return ret;

	ret = phy_set_mode_ext(priv->usb2_phy, PHY_MODE_USB_DEVICE,
			       PHY_USB_DEVICE_BC12);
	if (ret) {
		phy_exit(priv->usb2_phy);
		return ret;
	}

	WRITE_ONCE(priv->bc12_done, false);
	enable_irq(priv->bc12_irq);
	ret = regmap_update_bits(regmap, MT6375_REG_BC12_CTRL,
				 MT6375_BC12_ENABLE | MT6375_BC12_DCD_MASK,
				 MT6375_BC12_ENABLE |
				 FIELD_PREP(MT6375_BC12_DCD_MASK, MT6375_BC12_DCD_600MS));
	if (ret) {
		disable_irq(priv->bc12_irq);
		regmap_clear_bits(regmap, MT6375_REG_BC12_CTRL, MT6375_BC12_ENABLE);
		phy_exit(priv->usb2_phy);
		return ret;
	}

	/* Allow for data contact detection and primary/secondary detection. */
	return MT6375_BC12_TIMEOUT_MS;
}

static int mt6375_tcpc_stop_bc12(struct tcpci *tcpci, struct tcpci_data *data)
{
	struct mt6375_tcpc *priv = container_of(data, struct mt6375_tcpc,
						tcpci_data);
	struct regmap *regmap = data->regmap;
	unsigned int status = 0;
	int ret;

	disable_irq(priv->bc12_irq);
	if (READ_ONCE(priv->bc12_done) &&
	    !regmap_read(regmap, MT6375_REG_BC12_STATUS, &status))
		status = FIELD_GET(MT6375_BC12_PORT_MASK, status);

	ret = regmap_clear_bits(regmap, MT6375_REG_BC12_CTRL,
				MT6375_BC12_ENABLE);
	/* The PHY gives D+/D- back to USB once the controller gets a role */
	phy_exit(priv->usb2_phy);
	if (ret) {
		dev_warn(priv->dev, "Failed to stop BC1.2: %d\n", ret);
		return ret;
	}

	switch (status) {
	case MT6375_BC12_DCP:
		return POWER_SUPPLY_USB_TYPE_DCP;
	case MT6375_BC12_CDP:
		return POWER_SUPPLY_USB_TYPE_CDP;
	case MT6375_BC12_SDP:
		return POWER_SUPPLY_USB_TYPE_SDP;
	default:
		return POWER_SUPPLY_USB_TYPE_UNKNOWN;
	}
}

static irqreturn_t mt6375_tcpc_irq(int irq, void *dev_id)
{
	struct mt6375_tcpc *priv = dev_id;

	return tcpci_irq(priv->tcpci);
}

static int mt6375_tcpc_write_alert_mask(struct mt6375_tcpc *priv, u16 mask)
{
	__le16 val = cpu_to_le16(mask);

	return regmap_raw_write(priv->tcpci_data.regmap, TCPC_ALERT_MASK,
				&val, sizeof(val));
}

static int mt6375_tcpc_check_ids(struct mt6375_tcpc *priv)
{
	struct regmap *regmap = priv->tcpci_data.regmap;
	__le16 vid, pid;
	int ret;

	ret = regmap_raw_read(regmap, TCPC_VENDOR_ID, &vid, sizeof(vid));
	if (ret)
		return ret;

	ret = regmap_raw_read(regmap, TCPC_PRODUCT_ID, &pid, sizeof(pid));
	if (ret)
		return ret;

	if (le16_to_cpu(vid) != MT6375_VENDOR_ID ||
	    le16_to_cpu(pid) != MT6375_PRODUCT_ID)
		return dev_err_probe(priv->dev, -ENODEV,
				     "Unexpected TCPC ID %04x:%04x\n",
				     le16_to_cpu(vid), le16_to_cpu(pid));

	return 0;
}

static void mt6375_tcpc_unregister(void *data)
{
	tcpci_unregister_port(data);
}

static int mt6375_tcpc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6375_tcpc *priv;
	int irq, ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;
	platform_set_drvdata(pdev, priv);
	priv->tcpci_data.regmap = dev_get_regmap(dev->parent, NULL);
	if (!priv->tcpci_data.regmap)
		return dev_err_probe(dev, -ENODEV, "No parent regmap\n");

	ret = mt6375_tcpc_check_ids(priv);
	if (ret)
		return ret;

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	/* Write the PD byte count, header and payload as one transaction. */
	priv->tcpci_data.TX_BUF_BYTE_x_hidden = 1;
	priv->tcpci_data.auto_discharge_disconnect = 1;
	priv->tcpci_data.init = mt6375_tcpc_init;
	priv->tcpci_data.set_vconn = mt6375_tcpc_set_vconn;

	priv->usb2_phy = devm_phy_optional_get(dev, "usb2");
	if (IS_ERR(priv->usb2_phy))
		return dev_err_probe(dev, PTR_ERR(priv->usb2_phy), "Failed to get USB2 PHY\n");

	if (priv->usb2_phy) {
		priv->bc12_irq = platform_get_irq_byname(pdev, "bc12-done");
		if (priv->bc12_irq < 0)
			return priv->bc12_irq;

		ret = devm_request_threaded_irq(dev, priv->bc12_irq, NULL,
						mt6375_tcpc_bc12_irq,
						IRQF_ONESHOT | IRQF_NO_AUTOEN,
						"mt6375-bc12-done", priv);
		if (ret)
			return ret;

		ret = regmap_clear_bits(priv->tcpci_data.regmap, MT6375_REG_BC12_CTRL,
					MT6375_BC12_ENABLE);
		if (ret)
			return ret;

		priv->tcpci_data.start_bc12 = mt6375_tcpc_start_bc12;
		priv->tcpci_data.stop_bc12 = mt6375_tcpc_stop_bc12;
	}

	struct device_node *connector __free(device_node) =
		of_get_child_by_name(dev->of_node, "connector");

	if (!connector)
		return dev_err_probe(dev, -EINVAL, "No connector node\n");

	priv->vbus = devm_of_regulator_get_optional(dev, connector, "vbus");
	if (IS_ERR(priv->vbus)) {
		if (PTR_ERR(priv->vbus) != -ENODEV)
			return dev_err_probe(dev, PTR_ERR(priv->vbus),
					     "Failed to get the OTG regulator\n");
	} else {
		priv->tcpci_data.set_vbus = mt6375_tcpc_set_vbus;
	}

	/* Keep the alerts masked until the handler is in place */
	ret = mt6375_tcpc_write_alert_mask(priv, 0);
	if (ret)
		return ret;

	priv->tcpci = tcpci_register_port(dev, &priv->tcpci_data);
	if (IS_ERR(priv->tcpci))
		return dev_err_probe(dev, PTR_ERR(priv->tcpci),
				     "Failed to register the TCPCI port\n");

	ret = devm_add_action_or_reset(dev, mt6375_tcpc_unregister, priv->tcpci);
	if (ret)
		return ret;

	ret = devm_request_threaded_irq(dev, irq, NULL, mt6375_tcpc_irq,
					IRQF_ONESHOT, dev_name(dev), priv);
	if (ret)
		return ret;

	ret = mt6375_tcpc_write_alert_mask(priv, MT6375_ALERT_MASK);
	if (ret)
		return ret;

	device_init_wakeup(dev, true);
	dev_pm_set_wake_irq(dev, irq);

	return 0;
}

static void mt6375_tcpc_remove(struct platform_device *pdev)
{
	struct mt6375_tcpc *priv = platform_get_drvdata(pdev);

	/* Stop the alerts before the handler and port go away */
	mt6375_tcpc_write_alert_mask(priv, 0);
	dev_pm_clear_wake_irq(&pdev->dev);
	device_init_wakeup(&pdev->dev, false);
}

static const struct of_device_id mt6375_tcpc_of_match[] = {
	{ .compatible = "mediatek,mt6375-tcpc" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6375_tcpc_of_match);

static struct platform_driver mt6375_tcpc_driver = {
	.driver = {
		.name = "mt6375-tcpc",
		.of_match_table = mt6375_tcpc_of_match,
	},
	.probe = mt6375_tcpc_probe,
	.remove = mt6375_tcpc_remove,
};
module_platform_driver(mt6375_tcpc_driver);

MODULE_DESCRIPTION("MediaTek MT6375 Type-C port controller driver");
MODULE_LICENSE("GPL");
