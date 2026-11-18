// SPDX-License-Identifier: GPL-2.0-or-later

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/slab.h>

#define ASUS_TF_DOCK_ATTACHED		0

struct asus_tf_dock_priv {
	struct i2c_adapter adap;
	struct i2c_adapter *parent;
	struct device *dev;
	struct gpio_desc *gpio;
	unsigned long state_flags;
};

static inline struct i2c_adapter *asus_tf_dock_parent(struct i2c_adapter *adap)
{
	struct asus_tf_dock_priv *priv =
		container_of(adap, struct asus_tf_dock_priv, adap);

	return priv->parent;
}

static int asus_tf_dock_master_xfer(struct i2c_adapter *adap,
				    struct i2c_msg msgs[], int num)
{
	struct i2c_adapter *parent = asus_tf_dock_parent(adap);

	return parent->algo->master_xfer(parent, msgs, num);
}

static int asus_tf_dock_smbus_xfer(struct i2c_adapter *adap, u16 addr,
				   unsigned short flags, char read_write,
				   u8 command, int protocol,
				   union i2c_smbus_data *data)
{
	struct i2c_adapter *parent = asus_tf_dock_parent(adap);

	return parent->algo->smbus_xfer(parent, addr, flags, read_write,
					command, protocol, data);
}

static u32 asus_tf_dock_functionality(struct i2c_adapter *adap)
{
	u32 parent_func = i2c_get_functionality(asus_tf_dock_parent(adap));

	return parent_func & ~I2C_FUNC_SLAVE;
}

static const struct i2c_algorithm asus_tf_dock_algo_i2c = {
	.master_xfer = asus_tf_dock_master_xfer,
	.functionality = asus_tf_dock_functionality,
};

static const struct i2c_algorithm asus_tf_dock_algo_smbus = {
	.smbus_xfer = asus_tf_dock_smbus_xfer,
	.functionality = asus_tf_dock_functionality,
};

static const struct i2c_algorithm asus_tf_dock_algo_both = {
	.master_xfer = asus_tf_dock_master_xfer,
	.smbus_xfer = asus_tf_dock_smbus_xfer,
	.functionality = asus_tf_dock_functionality,
};

static const struct i2c_algorithm *const asus_tf_dock_algo[2][2] = {
	/* non-I2C */
	{ NULL, &asus_tf_dock_algo_smbus },
	/* I2C */
	{ &asus_tf_dock_algo_i2c, &asus_tf_dock_algo_both }
};

static void asus_tf_dock_lock_bus(struct i2c_adapter *adap, unsigned int flags)
{
	i2c_lock_bus(asus_tf_dock_parent(adap), flags);
}

static int asus_tf_dock_trylock_bus(struct i2c_adapter *adap,
				    unsigned int flags)
{
	return i2c_trylock_bus(asus_tf_dock_parent(adap), flags);
}

static void asus_tf_dock_unlock_bus(struct i2c_adapter *adap,
				    unsigned int flags)
{
	i2c_unlock_bus(asus_tf_dock_parent(adap), flags);
}

static const struct i2c_lock_operations asus_tf_dock_lock_ops = {
	.lock_bus = asus_tf_dock_lock_bus,
	.trylock_bus = asus_tf_dock_trylock_bus,
	.unlock_bus = asus_tf_dock_unlock_bus,
};

static int asus_tf_dock_recover_bus(struct i2c_adapter *adap)
{
	return i2c_recover_bus(asus_tf_dock_parent(adap));
}

static struct i2c_bus_recovery_info asus_tf_dock_recovery_info = {
	.recover_bus = asus_tf_dock_recover_bus,
};

static int asus_tf_dock_activate(struct asus_tf_dock_priv *priv)
{
	int ret;

	if (test_bit(ASUS_TF_DOCK_ATTACHED, &priv->state_flags))
		return 0;

	/*
	 * Store the dev data in adapter dev, since
	 * previous i2c_del_adapter might have wiped it.
	 */
	priv->adap.dev.parent = priv->dev;
	priv->adap.dev.of_node = priv->dev->of_node;

	dev_dbg(priv->adap.dev.parent, "connection detected");

	ret = i2c_add_adapter(&priv->adap);
	if (!ret)
		set_bit(ASUS_TF_DOCK_ATTACHED, &priv->state_flags);

	return ret;
}

static void asus_tf_dock_deactivate(struct asus_tf_dock_priv *priv)
{
	if (!test_bit(ASUS_TF_DOCK_ATTACHED, &priv->state_flags))
		return;

	dev_dbg(priv->adap.dev.parent, "disconnection detected");

	i2c_del_adapter(&priv->adap);
	clear_bit(ASUS_TF_DOCK_ATTACHED, &priv->state_flags);
}

static irqreturn_t asus_tf_dock_interrupt(int irq, void *dev_id)
{
	struct asus_tf_dock_priv *priv = dev_id;

	/* debounce */
	msleep(20);

	if (gpiod_get_value_cansleep(priv->gpio))
		asus_tf_dock_activate(priv);
	else
		asus_tf_dock_deactivate(priv);

	return IRQ_HANDLED;
}

static void wrap_i2c_put_adapter(void *adapter)
{
	i2c_put_adapter(adapter);
}

static void wrap_asus_tf_dock_deactivate(void *priv)
{
	asus_tf_dock_deactivate(priv);
}

static int asus_tf_dock_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *parent_np;
	struct i2c_adapter *parent;
	struct asus_tf_dock_priv *priv;
	bool is_i2c, is_smbus;
	int err;

	priv = devm_kzalloc_obj(dev, struct asus_tf_dock_priv);
	if (!priv)
		return -ENOMEM;

	platform_set_drvdata(pdev, priv);
	priv->dev = dev;

	parent_np = of_parse_phandle(dev->of_node, "i2c-parent", 0);
	if (IS_ERR(parent_np))
		return dev_err_probe(dev, PTR_ERR(parent_np),
				     "Failed to parse i2c-parent\n");

	parent = of_find_i2c_adapter_by_node(parent_np);
	of_node_put(parent_np);
	if (IS_ERR(parent))
		return dev_err_probe(dev, PTR_ERR(parent),
				     "Failed to get parent I2C adapter\n");
	priv->parent = parent;

	err = devm_add_action_or_reset(dev, wrap_i2c_put_adapter, parent);
	if (err)
		return err;

	priv->gpio = devm_gpiod_get(dev, "detect", GPIOD_IN);
	if (IS_ERR(priv->gpio))
		return dev_err_probe(dev, PTR_ERR(priv->gpio),
				     "Failed to get detect GPIO\n");

	is_i2c = parent->algo->master_xfer;
	is_smbus = parent->algo->smbus_xfer;

	priv->adap.algo = asus_tf_dock_algo[is_i2c][is_smbus];
	if (!priv->adap.algo)
		return -EINVAL;

	snprintf(priv->adap.name, sizeof(priv->adap.name),
		 "asus-transformer-dock (master i2c-%d)", i2c_adapter_id(parent));
	priv->adap.owner = THIS_MODULE;
	priv->adap.lock_ops = &asus_tf_dock_lock_ops;
	priv->adap.class = parent->class;
	priv->adap.retries = parent->retries;
	priv->adap.timeout = parent->timeout;
	priv->adap.quirks = parent->quirks;
	if (parent->bus_recovery_info)
		priv->adap.bus_recovery_info = &asus_tf_dock_recovery_info;

	err = devm_add_action_or_reset(dev, wrap_asus_tf_dock_deactivate, priv);
	if (err)
		return err;

	err = devm_request_threaded_irq(dev, gpiod_to_irq(priv->gpio), NULL,
					asus_tf_dock_interrupt,
					IRQF_TRIGGER_RISING |
					IRQF_TRIGGER_FALLING |
					IRQF_ONESHOT | IRQF_SHARED,
					"asus-transformer-dock", priv);
	if (err)
		return dev_err_probe(dev, err, "Failed to register IRQ %d\n",
				     gpiod_to_irq(priv->gpio));

	irq_wake_thread(gpiod_to_irq(priv->gpio), priv);

	return 0;
}

static const struct of_device_id asus_tf_dock_of_match[] = {
	{ .compatible = "asus,transformer-dock" },
	{ },
};
MODULE_DEVICE_TABLE(of, asus_tf_dock_of_match);

static struct platform_driver asus_tf_dock_driver = {
	.driver	= {
		.name = "asus-transformer-dock",
		.of_match_table = asus_tf_dock_of_match,
	},
	.probe = asus_tf_dock_probe,
};
module_platform_driver(asus_tf_dock_driver);

MODULE_DESCRIPTION("ASUS Transformer's Dock for Tegra based devices");
MODULE_AUTHOR("Michał Mirosław <mirq-linux@rere.qmqm.pl>");
MODULE_LICENSE("GPL");
