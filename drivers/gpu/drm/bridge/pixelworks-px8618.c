// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2026, Luca Weiss <luca.weiss@fairphone.com>
 */

#include <linux/cleanup.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_bridge.h>

struct px8618_bridge {
	struct drm_bridge bridge;
	struct device *dev;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *wakeup_gpio; /* For 1-wire GPIO control */
	struct gpio_desc *ready_gpio;
	struct regulator *vdd;
	struct clk *xin_clk;
	bool enabled;
};

static struct px8618_bridge *bridge_to_px8618_bridge(struct drm_bridge *bridge)
{
	return container_of(bridge, struct px8618_bridge, bridge);
}

static int px8618_bridge_attach(struct drm_bridge *bridge,
				struct drm_encoder *encoder,
				enum drm_bridge_attach_flags flags)
{
	if (!(flags & DRM_BRIDGE_ATTACH_NO_CONNECTOR))
		return -EINVAL;

	struct drm_bridge *next_bridge __free(drm_bridge_put) =
		of_drm_get_bridge_by_endpoint(bridge->of_node, 1, 0);
	if (IS_ERR(next_bridge))
		return PTR_ERR(next_bridge);

	return drm_bridge_attach(encoder, next_bridge, bridge,
				 DRM_BRIDGE_ATTACH_NO_CONNECTOR);
}

/*
 * Release resources taken by px8618_bridge_atomic_pre_enable().
 *
 * Invoked by px8618_bridge_atomic_post_disable() normally, or by devres after
 * px8618_bridge_remove() in case this happens before atomic_post_disable.
 */
static void px8618_bridge_release_resources(void *data)
{
	struct px8618_bridge *px = data;
	int ret;

	px->enabled = false;

	ret = gpiod_set_value_cansleep(px->reset_gpio, 1);
	if (ret)
		dev_err(px->dev, "Failed to assert reset GPIO: %d\n", ret);

	clk_disable_unprepare(px->xin_clk);

	ret = regulator_disable(px->vdd);
	if (ret)
		dev_err(px->dev, "Failed to disable regulator: %d\n", ret);
}

static void px8618_bridge_atomic_pre_enable(struct drm_bridge *bridge,
					    struct drm_atomic_commit *state)
{
	struct px8618_bridge *px = bridge_to_px8618_bridge(bridge);
	int ready_asserted;
	int ret;
	int idx;

	if (!drm_bridge_enter(bridge, &idx))
		return;

	ret = regulator_enable(px->vdd);
	if (ret) {
		dev_err(px->dev, "Failed to enable regulator: %d\n", ret);
		goto err_exit;
	}

	ret = clk_prepare_enable(px->xin_clk);
	if (ret) {
		dev_err(px->dev, "Failed to enable xin clk: %d\n", ret);
		goto err_disable_reg;
	}

	fsleep(3000);

	ret = gpiod_direction_output(px->reset_gpio, 0);
	if (ret) {
		dev_err(px->dev, "Failed to de-assert reset GPIO: %d\n", ret);
		goto err_disable_clk;
	}

	ret = readx_poll_timeout(gpiod_get_value_cansleep,
				 px->ready_gpio, ready_asserted,
				 ready_asserted != 0, 500, 20000);
	if (ready_asserted < 0) {
		dev_err(px->dev, "Failed to check for ready_gpio assertion: %d\n", ready_asserted);
		goto err_assert_reset;
	}
	if (ret) {
		dev_err(px->dev, "Waiting for ready_gpio assertion failed: %d\n", ret);
		goto err_assert_reset;
	}

	px->enabled = true;

	ret = devm_add_action_or_reset(px->dev, px8618_bridge_release_resources, px);
	if (ret)
		dev_err(px->dev, "Failed to register release action: %d\n", ret);

	drm_bridge_exit(idx);
	return;

err_assert_reset:
	gpiod_set_value_cansleep(px->reset_gpio, 1);
err_disable_clk:
	clk_disable_unprepare(px->xin_clk);
err_disable_reg:
	regulator_disable(px->vdd);
err_exit:
	drm_bridge_exit(idx);
}

static void px8618_bridge_atomic_post_disable(struct drm_bridge *bridge,
					      struct drm_atomic_commit *state)
{
	struct px8618_bridge *px = bridge_to_px8618_bridge(bridge);
	int idx;

	if (!drm_bridge_enter(bridge, &idx))
		return;

	if (px->enabled)
		devm_release_action(px->dev, px8618_bridge_release_resources, px);

	drm_bridge_exit(idx);
}

static const struct drm_bridge_funcs px8618_bridge_funcs = {
	.attach = px8618_bridge_attach,
	.atomic_pre_enable = px8618_bridge_atomic_pre_enable,
	.atomic_post_disable = px8618_bridge_atomic_post_disable,
	.atomic_duplicate_state = drm_atomic_helper_bridge_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_bridge_destroy_state,
	.atomic_create_state = drm_atomic_helper_bridge_create_state,
};

static int px8618_bridge_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct px8618_bridge *px;

	px = devm_drm_bridge_alloc(dev, struct px8618_bridge, bridge, &px8618_bridge_funcs);
	if (IS_ERR(px))
		return PTR_ERR(px);

	px->dev = dev;
	i2c_set_clientdata(client, px);

	px->xin_clk = devm_clk_get(dev, NULL);
	if (IS_ERR(px->xin_clk))
		return dev_err_probe(dev, PTR_ERR(px->xin_clk), "Failed to get xin clock\n");

	/* Don't disturb the reset, keep the continuous splash from the bootloader intact. */
	px->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_ASIS);
	if (IS_ERR(px->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(px->reset_gpio), "Failed to get reset GPIO\n");

	px->wakeup_gpio = devm_gpiod_get(dev, "wakeup", GPIOD_OUT_LOW);
	if (IS_ERR(px->wakeup_gpio))
		return dev_err_probe(dev, PTR_ERR(px->wakeup_gpio), "Failed to get wakeup GPIO\n");

	px->ready_gpio = devm_gpiod_get(dev, "ready", GPIOD_IN);
	if (IS_ERR(px->ready_gpio))
		return dev_err_probe(dev, PTR_ERR(px->ready_gpio), "Failed to get ready GPIO\n");

	px->vdd = devm_regulator_get(dev, "vdd");
	if (IS_ERR(px->vdd))
		return dev_err_probe(dev, PTR_ERR(px->vdd), "Failed to get vdd regulator\n");

	px->bridge.of_node = dev->of_node;
	px->bridge.pre_enable_prev_first = true;

	return devm_drm_bridge_add(dev, &px->bridge);
}

static void px8618_bridge_remove(struct i2c_client *client)
{
	struct px8618_bridge *px = i2c_get_clientdata(client);

	drm_bridge_unplug(&px->bridge);
}

static const struct of_device_id px8618_bridge_of_ids[] = {
	{ .compatible = "pixelworks,px8618" },
	{ /* sentinel */ }
};

MODULE_DEVICE_TABLE(of, px8618_bridge_of_ids);

static struct i2c_driver px8618_bridge_driver = {
	.driver = {
		.name = "pixelworks-px8618",
		.of_match_table = px8618_bridge_of_ids,
	},
	.probe = px8618_bridge_probe,
	.remove = px8618_bridge_remove,
};
module_i2c_driver(px8618_bridge_driver);

MODULE_AUTHOR("Luca Weiss <luca.weiss@fairphone.com>");
MODULE_DESCRIPTION("Pixelworks PX8618 bridge driver");
MODULE_LICENSE("GPL");
