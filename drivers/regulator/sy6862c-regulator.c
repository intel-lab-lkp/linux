// SPDX-License-Identifier: GPL-2.0-only
//
// Regulator driver for the Silergy SY6862C USB Type-C power path switch
//
// Copyright (c) 2026 Utsav Balar

#include <linux/bitfield.h>
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/of_regulator.h>

#define SY6862C_STATUS			0x00

#define SY6862C_CTRL1			0x01
#define SY6862C_CTRL1_POWER_ENB		BIT(7)
#define SY6862C_CTRL1_HV_DR		BIT(2)
#define SY6862C_CTRL1_CH_SEL		BIT(1)
#define SY6862C_CTRL1_PATH		\
	(SY6862C_CTRL1_POWER_ENB | SY6862C_CTRL1_HV_DR | SY6862C_CTRL1_CH_SEL)
#define SY6862C_CTRL1_PATH_SOURCE	SY6862C_CTRL1_HV_DR
#define SY6862C_CTRL1_PATH_SINK		SY6862C_CTRL1_CH_SEL

#define SY6862C_CTRL3			0x03
#define SY6862C_CTRL3_BUSY		BIT(7)
#define SY6862C_CTRL3_OVP_SET		GENMASK(6, 4)

#define SY6862C_CTRL4			0x04
#define SY6862C_CTRL4_CC_BPS		GENMASK(7, 6)
#define SY6862C_CTRL4_VCONN		GENMASK(5, 4)

#define SY6862C_BUSY_POLL_US		500
#define SY6862C_BUSY_TIMEOUT_US		400000
#define SY6862C_ENABLE_DELAY_US		10000
#define SY6862C_VCONN_SETTLE_US		150

/* Trip points selected by SY6862C_CTRL3_OVP_SET, in microvolts */
static const u32 sy6862c_ovp_limits[] = {
	6000000, 8400000, 11100000, 12100000,
	14200000, 17900000, 21600000, 23700000,
};

struct sy6862c {
	struct regmap *regmap;
	/* Protects CTRL1, which both paths share */
	struct mutex lock;
};

static int sy6862c_wait_ready(struct regmap *regmap)
{
	unsigned int ctrl3;
	int ret, err;

	/* Keep polling through bus errors while the switch is busy */
	err = read_poll_timeout(regmap_read, ret,
				!ret && !(ctrl3 & SY6862C_CTRL3_BUSY),
				SY6862C_BUSY_POLL_US, SY6862C_BUSY_TIMEOUT_US,
				false, regmap, SY6862C_CTRL3, &ctrl3);

	return err ? ret ?: err : 0;
}

/*
 * The switch ignores writes to CTRL1 and CTRL3 while it is BUSY, and writes to
 * CTRL1 after a fault until STATUS was read. It acknowledges them all the same,
 * so check that the value landed.
 */
static int sy6862c_update_bits(struct regmap *regmap, unsigned int reg,
			       unsigned int mask, unsigned int val)
{
	unsigned int tmp;
	int ret, err;

	ret = sy6862c_wait_ready(regmap);
	if (ret)
		return ret;

	if (reg == SY6862C_CTRL1) {
		ret = regmap_read(regmap, SY6862C_STATUS, &tmp);
		if (ret)
			return ret;
	}

	ret = regmap_update_bits(regmap, reg, mask, val);
	if (ret)
		return ret;

	/* A change of the path can make it busy again */
	err = read_poll_timeout(regmap_read, ret, !ret,
				SY6862C_BUSY_POLL_US, SY6862C_BUSY_TIMEOUT_US,
				false, regmap, reg, &tmp);
	if (err)
		return ret ?: err;

	return (tmp & mask) == val ? 0 : -EIO;
}

/* Only one path conducts at a time, this opens whichever it is */
static int sy6862c_open_paths(struct regmap *regmap)
{
	return sy6862c_update_bits(regmap, SY6862C_CTRL1,
				   SY6862C_CTRL1_POWER_ENB,
				   SY6862C_CTRL1_POWER_ENB);
}

/*
 * The port controller reaches the CC lines through the switch, which powers up
 * with this path open and its own Rd on the connector. VCONN has to be on for
 * the switch to drop that Rd and hand the lines over.
 */
static int sy6862c_enable_cc_bypass(struct regmap *regmap)
{
	int ret, err;

	ret = regmap_set_bits(regmap, SY6862C_CTRL4, SY6862C_CTRL4_VCONN);
	if (!ret) {
		fsleep(SY6862C_VCONN_SETTLE_US);
		ret = regmap_set_bits(regmap, SY6862C_CTRL4,
				      SY6862C_CTRL4_CC_BPS);
		fsleep(SY6862C_VCONN_SETTLE_US);
	}

	/* A failed write may have reached the switch, so always clear VCONN */
	err = regmap_clear_bits(regmap, SY6862C_CTRL4, SY6862C_CTRL4_VCONN);

	return ret ?: err;
}

static int sy6862c_enable(struct regulator_dev *rdev)
{
	struct sy6862c *sy = rdev_get_drvdata(rdev);
	int ret;

	guard(mutex)(&sy->lock);

	ret = sy6862c_update_bits(sy->regmap, SY6862C_CTRL1,
				  rdev->desc->enable_mask,
				  rdev->desc->enable_val);
	/* A failed write may have reached the switch */
	if (ret)
		sy6862c_open_paths(sy->regmap);

	return ret;
}

static int sy6862c_disable(struct regulator_dev *rdev)
{
	struct sy6862c *sy = rdev_get_drvdata(rdev);
	unsigned int ctrl1;
	int ret;

	guard(mutex)(&sy->lock);

	/* The other path may have been closed since, leave that one alone */
	ret = regmap_read(sy->regmap, SY6862C_CTRL1, &ctrl1);
	if (!ret && (ctrl1 & rdev->desc->enable_mask) != rdev->desc->enable_val)
		return 0;

	return sy6862c_open_paths(sy->regmap);
}

static int sy6862c_set_ovp_limit(struct regmap *regmap, u32 lim_uV)
{
	unsigned int sel;

	for (sel = 0; sel < ARRAY_SIZE(sy6862c_ovp_limits); sel++)
		if (sy6862c_ovp_limits[sel] == lim_uV)
			return sy6862c_update_bits(regmap, SY6862C_CTRL3,
						   SY6862C_CTRL3_OVP_SET,
						   FIELD_PREP(SY6862C_CTRL3_OVP_SET, sel));

	return -EINVAL;
}

static const struct regulator_ops sy6862c_ops = {
	.enable = sy6862c_enable,
	.disable = sy6862c_disable,
	.is_enabled = regulator_is_enabled_regmap,
};

static const struct regulator_desc sy6862c_vbus_desc = {
	.name = "vbus",
	.supply_name = "vin",
	.ops = &sy6862c_ops,
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
	.n_voltages = 1,
	.fixed_uV = 5000000,
	.enable_reg = SY6862C_CTRL1,
	.enable_mask = SY6862C_CTRL1_PATH,
	.enable_val = SY6862C_CTRL1_PATH_SOURCE,
};

static const struct regulator_desc sy6862c_vchg_desc = {
	.name = "vchg",
	.of_match = "vchg",
	.ops = &sy6862c_ops,
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
	.enable_reg = SY6862C_CTRL1,
	.enable_mask = SY6862C_CTRL1_PATH,
	.enable_val = SY6862C_CTRL1_PATH_SINK,
};

/* Reading STATUS clears the latched faults */
static bool sy6862c_precious_reg(struct device *dev, unsigned int reg)
{
	return reg == SY6862C_STATUS;
}

static const struct regmap_config sy6862c_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = SY6862C_CTRL4,
	.precious_reg = sy6862c_precious_reg,
};

static int sy6862c_probe(struct i2c_client *client)
{
	struct regulator_config config = { };
	struct device *dev = &client->dev;
	struct regulator_dev *rdev;
	struct device_node *vchg;
	struct gpio_desc *enable;
	struct regmap *regmap;
	struct sy6862c *sy;
	unsigned int ctrl1;
	u32 lim_uV = 6000000;
	int ret;

	sy = devm_kzalloc(dev, sizeof(*sy), GFP_KERNEL);
	if (!sy)
		return -ENOMEM;

	regmap = devm_regmap_init_i2c(client, &sy6862c_regmap_config);
	if (IS_ERR(regmap))
		return dev_err_probe(dev, PTR_ERR(regmap),
				     "failed to init regmap\n");

	sy->regmap = regmap;
	ret = devm_mutex_init(dev, &sy->lock);
	if (ret)
		return ret;

	enable = devm_gpiod_get_optional(dev, "enable", GPIOD_OUT_HIGH);
	if (IS_ERR(enable))
		return dev_err_probe(dev, PTR_ERR(enable),
				     "failed to get the enable GPIO\n");
	if (enable)
		fsleep(SY6862C_ENABLE_DELAY_US);

	ret = sy6862c_wait_ready(regmap);
	if (ret)
		return dev_err_probe(dev, ret, "no answer from the switch\n");

	ret = sy6862c_enable_cc_bypass(regmap);
	if (ret)
		return dev_err_probe(dev, ret, "failed to close the CC bypass\n");

	/*
	 * The port must not source before its controller asks for it. Leave the
	 * path to VCHG as it is: the system may run from a closed one, and
	 * closing an open one is for the port controller to decide.
	 */
	ret = regmap_read(regmap, SY6862C_CTRL1, &ctrl1);
	if (!ret && (ctrl1 & SY6862C_CTRL1_PATH) != SY6862C_CTRL1_PATH_SINK)
		ret = sy6862c_open_paths(regmap);
	if (ret)
		return dev_err_probe(dev, ret, "failed to stop sourcing\n");

	/* The limit survives a warm start, so always set it */
	vchg = of_get_child_by_name(dev->of_node, "vchg");
	of_property_read_u32(vchg, "silergy,ovp-microvolt", &lim_uV);
	of_node_put(vchg);
	ret = sy6862c_set_ovp_limit(regmap, lim_uV);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to set the over-voltage limit\n");

	config.dev = dev;
	config.regmap = regmap;
	config.driver_data = sy;
	config.of_node = dev->of_node;
	config.init_data = of_get_regulator_init_data(dev, dev->of_node,
						      &sy6862c_vbus_desc);
	if (!config.init_data)
		return -ENOMEM;

	rdev = devm_regulator_register(dev, &sy6862c_vbus_desc, &config);
	if (IS_ERR(rdev))
		return dev_err_probe(dev, PTR_ERR(rdev),
				     "failed to register the vbus regulator\n");

	/* The core takes these from the vchg node */
	config.init_data = NULL;
	config.of_node = NULL;
	rdev = devm_regulator_register(dev, &sy6862c_vchg_desc, &config);
	if (IS_ERR(rdev))
		return dev_err_probe(dev, PTR_ERR(rdev),
				     "failed to register the vchg regulator\n");

	return 0;
}

static const struct of_device_id sy6862c_of_match[] = {
	{ .compatible = "silergy,sy6862c" },
	{ }
};
MODULE_DEVICE_TABLE(of, sy6862c_of_match);

static struct i2c_driver sy6862c_driver = {
	.driver = {
		.name = "sy6862c",
		.of_match_table = sy6862c_of_match,
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
	},
	.probe = sy6862c_probe,
};
module_i2c_driver(sy6862c_driver);

MODULE_AUTHOR("Utsav Balar <utsavbalar1231@gmail.com>");
MODULE_DESCRIPTION("Silergy SY6862C USB Type-C power path switch regulator");
MODULE_LICENSE("GPL");
