// SPDX-License-Identifier: BSD-3-Clause OR GPL-2.0
/*
 * Regmap I2C mux driver
 *
 * Copyright (C) 2026 Nvidia Technologies Ltd.
 */

#include <linux/i2c.h>
#include <linux/i2c-mux.h>
#include <linux/module.h>
#include <linux/platform_data/i2c-mux-regmap.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/regmap.h>

struct i2c_mux_regmap {
	struct regmap *regmap;
	unsigned int sel_reg_addr;
	u32 idle;
	bool idle_in_use;
};

static int i2c_mux_regmap_write(struct i2c_mux_regmap *mux, u32 val)
{
	return regmap_write(mux->regmap, mux->sel_reg_addr, val);
}

static int i2c_mux_regmap_select_chan(struct i2c_mux_core *muxc, u32 chan)
{
	struct i2c_mux_regmap *mux = i2c_mux_priv(muxc);

	return i2c_mux_regmap_write(mux, chan);
}

static int i2c_mux_regmap_deselect(struct i2c_mux_core *muxc, u32 chan)
{
	struct i2c_mux_regmap *mux = i2c_mux_priv(muxc);

	return i2c_mux_regmap_write(mux, mux->idle);
}

static int i2c_mux_regmap_resume(struct device *dev)
{
	struct i2c_mux_core *muxc = dev_get_drvdata(dev);
	struct i2c_mux_regmap *mux = i2c_mux_priv(muxc);
	int ret;

	if (!mux->idle_in_use)
		return 0;

	/*
	 * Child adapters are children of the parent I2C adapter and can
	 * resume asynchronously. Hold the same segment lock select() runs
	 * under so this write cannot land in the middle of a transfer.
	 */
	i2c_lock_bus(muxc->parent, I2C_LOCK_SEGMENT);
	ret = i2c_mux_regmap_write(mux, mux->idle);
	i2c_unlock_bus(muxc->parent, I2C_LOCK_SEGMENT);

	return ret;
}

static int i2c_mux_regmap_probe(struct platform_device *pdev)
{
	struct i2c_mux_regmap_platform_data *pdata;
	struct i2c_adapter *parent;
	struct i2c_mux_core *muxc;
	struct i2c_mux_regmap *mux;
	bool notified = false;
	unsigned int flags;
	unsigned int i;
	int ret;

	pdata = dev_get_platdata(&pdev->dev);
	if (!pdata || !pdata->regmap || !pdata->chan_ids || !pdata->num_adaps)
		return -EINVAL;

	parent = i2c_get_adapter(pdata->parent);
	if (!parent)
		return -EPROBE_DEFER;

	/*
	 * A sleeping regmap cannot serve the atomic transfers the mux core
	 * would otherwise copy from the parent adapter.
	 */
	flags = 0;
	if (regmap_might_sleep(pdata->regmap))
		flags |= I2C_MUX_NO_ATOMIC;

	muxc = i2c_mux_alloc(parent, &pdev->dev, pdata->num_adaps,
			     sizeof(*mux), flags, i2c_mux_regmap_select_chan,
			     NULL);
	if (!muxc) {
		ret = -ENOMEM;
		goto err_put_parent;
	}

	mux = i2c_mux_priv(muxc);
	mux->regmap = pdata->regmap;
	mux->sel_reg_addr = pdata->sel_reg_addr;
	mux->idle = pdata->idle;
	mux->idle_in_use = pdata->idle_in_use;
	platform_set_drvdata(pdev, muxc);
	if (mux->idle_in_use)
		muxc->deselect = i2c_mux_regmap_deselect;

	/*
	 * Program idle before any child adapter exists. Client probes run
	 * from i2c_mux_add_adapter() and can already transfer.
	 */
	if (mux->idle_in_use) {
		ret = i2c_mux_regmap_write(mux, mux->idle);
		if (ret)
			goto err_put_parent;
	}

	for (i = 0; i < pdata->num_adaps; i++) {
		ret = i2c_mux_add_adapter(muxc, 0, pdata->chan_ids[i]);
		if (ret)
			goto err_del_adapters;
	}

	if (pdata->completion_notify) {
		notified = true;
		ret = pdata->completion_notify(pdata->handle, parent,
					       muxc->adapter);
		if (ret)
			goto err_del_adapters;
	}

	return 0;

err_del_adapters:
	i2c_mux_del_adapters(muxc);
err_put_parent:
	/*
	 * -EPROBE_DEFER retries probe. Skip the callback so a waiter is
	 * not told that this attempt has finished.
	 */
	if (!notified && ret != -EPROBE_DEFER && pdata->completion_notify)
		pdata->completion_notify(pdata->handle, parent, NULL);
	i2c_put_adapter(parent);

	return ret;
}

static void i2c_mux_regmap_remove(struct platform_device *pdev)
{
	struct i2c_mux_core *muxc = platform_get_drvdata(pdev);

	i2c_mux_del_adapters(muxc);
	i2c_put_adapter(muxc->parent);
}

static DEFINE_SIMPLE_DEV_PM_OPS(i2c_mux_regmap_pm_ops, NULL,
			       i2c_mux_regmap_resume);

static struct platform_driver i2c_mux_regmap_driver = {
	.driver = {
		.name = "i2c-mux-regmap",
		.pm = pm_sleep_ptr(&i2c_mux_regmap_pm_ops),
		.probe_type = PROBE_FORCE_SYNCHRONOUS,
	},
	.probe = i2c_mux_regmap_probe,
	.remove = i2c_mux_regmap_remove,
};

module_platform_driver(i2c_mux_regmap_driver);

MODULE_AUTHOR("Vadim Pasternak <vadimp@nvidia.com>");
MODULE_DESCRIPTION("Regmap I2C multiplexer driver");
MODULE_LICENSE("Dual BSD/GPL");
MODULE_ALIAS("platform:i2c-mux-regmap");
