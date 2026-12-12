// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (c) 2025 Collabora Ltd.
 * Copyright (c) 2026 Rockchip Electronics Co., Ltd.
 *
 * A counter driver for the PWM capture function of Rockchip's PWMv4 hardware
 * block. It allows for measuring the high and low cycles of a PWM signal
 * through the generic counter framework.
 *
 * The shared registers, clocks and interrupt are owned by the PWMv4 core
 * driver; this function driver obtains them from its parent device.
 *
 * Authors:
 *     Nicolas Frattaroli <nicolas.frattaroli@collabora.com>
 *     Damon Ding <damon.ding@rock-chips.com>
 */

#include <linux/cleanup.h>
#include <linux/clk.h>
#include <linux/counter.h>
#include <linux/interrupt.h>
#include <linux/mfd/rockchip-pwm-v4.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

struct rockchip_pwm_capture {
	struct rockchip_pwm_v4 *v4;
	struct counter_device *counter;
	struct mutex lock;
	bool enabled;
};

enum rkpwmc_signal_id {
	RKPWMC_SIGNAL_CLOCK = 0,
	RKPWMC_SIGNAL_INPUT = 1,
};

static struct counter_signal rkpwmc_signals[] = {
	{
		.id = RKPWMC_SIGNAL_CLOCK,
		.name = "PWM Clock"
	},
	{
		.id = RKPWMC_SIGNAL_INPUT,
		.name = "PWM Input"
	},
};

static const enum counter_synapse_action rkpwmc_clock_actions[] = {
	COUNTER_SYNAPSE_ACTION_RISING_EDGE,
};

static const enum counter_synapse_action rkpwmc_input_actions[] = {
	COUNTER_SYNAPSE_ACTION_NONE,
};

static struct counter_synapse rkpwmc_pwm_synapses[] = {
	{
		.actions_list = rkpwmc_clock_actions,
		.num_actions = ARRAY_SIZE(rkpwmc_clock_actions),
		.signal = &rkpwmc_signals[RKPWMC_SIGNAL_CLOCK]
	},
	{
		.actions_list = rkpwmc_input_actions,
		.num_actions = ARRAY_SIZE(rkpwmc_input_actions),
		.signal = &rkpwmc_signals[RKPWMC_SIGNAL_INPUT]
	},
};

static const enum counter_function rkpwmc_functions[] = {
	COUNTER_FUNCTION_INCREASE,
};

static int rkpwmc_enable_read(struct counter_device *counter,
			      struct counter_count *count,
			      u8 *enable)
{
	struct rockchip_pwm_capture *pc = counter_priv(counter);

	guard(mutex)(&pc->lock);
	*enable = pc->enabled;

	return 0;
}

static int rkpwmc_enable_write(struct counter_device *counter,
			       struct counter_count *count,
			       u8 enable)
{
	struct rockchip_pwm_capture *pc = counter_priv(counter);
	struct rockchip_pwm_v4 *v4 = pc->v4;
	int ret;

	guard(mutex)(&pc->lock);

	if (enable == pc->enabled)
		return 0;

	if (enable) {
		/*
		 * Capture interrupts require the APB clock to stay enabled, so
		 * keep a reference for as long as capture is running.
		 */
		ret = clk_enable(v4->pclk);
		if (ret)
			return ret;

		ret = clk_enable(v4->core);
		if (ret) {
			clk_disable(v4->pclk);
			return ret;
		}

		ret = clk_rate_exclusive_get(v4->core);
		if (ret) {
			clk_disable(v4->core);
			clk_disable(v4->pclk);
			return ret;
		}

		regmap_write(v4->map, PWMV4_REG_ENABLE, PWMV4_EN(false));
		regmap_write(v4->map, PWMV4_REG_CTRL, PWMV4_CTRL_CAP_FLAGS);
		regmap_write(v4->map, PWMV4_REG_INTSTS, PWMV4_CAPTURE_INT_MASK);

		WRITE_ONCE(pc->enabled, true);

		regmap_write(v4->map, PWMV4_REG_INT_EN,
			     PWMV4_INT_LPC_W(true) | PWMV4_INT_HPC_W(true));
		regmap_write(v4->map, PWMV4_REG_ENABLE, PWMV4_EN(true) | PWMV4_CLK_EN(true));

		return 0;
	}

	WRITE_ONCE(pc->enabled, false);

	regmap_write(v4->map, PWMV4_REG_INT_EN, PWMV4_INT_LPC_W(false) | PWMV4_INT_HPC_W(false));
	regmap_write(v4->map, PWMV4_REG_ENABLE, PWMV4_EN(false) | PWMV4_CLK_EN(false));

	synchronize_irq(v4->irq);
	regmap_write(v4->map, PWMV4_REG_INTSTS, PWMV4_CAPTURE_INT_MASK);

	clk_rate_exclusive_put(v4->core);
	clk_disable(v4->core);
	clk_disable(v4->pclk);

	return 0;
}

static struct counter_comp rkpwmc_ext[] = {
	COUNTER_COMP_ENABLE(rkpwmc_enable_read, rkpwmc_enable_write),
};

enum rkpwmc_count_id {
	COUNT_LPC = 0,
	COUNT_HPC = 1,
};

static struct counter_count rkpwmc_counts[] = {
	{
		.id = COUNT_LPC,
		.name = "Low Polarity Capture",
		.functions_list = rkpwmc_functions,
		.num_functions = ARRAY_SIZE(rkpwmc_functions),
		.synapses = rkpwmc_pwm_synapses,
		.num_synapses = ARRAY_SIZE(rkpwmc_pwm_synapses),
		.ext = rkpwmc_ext,
		.num_ext = ARRAY_SIZE(rkpwmc_ext),
	},
	{
		.id = COUNT_HPC,
		.name = "High Polarity Capture",
		.functions_list = rkpwmc_functions,
		.num_functions = ARRAY_SIZE(rkpwmc_functions),
		.synapses = rkpwmc_pwm_synapses,
		.num_synapses = ARRAY_SIZE(rkpwmc_pwm_synapses),
		.ext = rkpwmc_ext,
		.num_ext = ARRAY_SIZE(rkpwmc_ext),
	},
};

static int rkpwmc_count_read(struct counter_device *counter,
			     struct counter_count *count, u64 *value)
{
	struct rockchip_pwm_capture *pc = counter_priv(counter);
	struct rockchip_pwm_v4 *v4 = pc->v4;
	u32 val;
	int ret;

	if (!READ_ONCE(pc->enabled)) {
		*value = 0;
		return 0;
	}

	switch (count->id) {
	case COUNT_LPC:
		ret = regmap_read(v4->map, PWMV4_REG_LPC, &val);
		break;
	case COUNT_HPC:
		ret = regmap_read(v4->map, PWMV4_REG_HPC, &val);
		break;
	default:
		return -EINVAL;
	}

	if (ret)
		return ret;

	*value = val;

	return 0;
}

static int rkpwmc_action_read(struct counter_device *counter, struct counter_count *count,
			      struct counter_synapse *synapse, enum counter_synapse_action *action)
{
	if (synapse->signal->id == RKPWMC_SIGNAL_CLOCK)
		*action = COUNTER_SYNAPSE_ACTION_RISING_EDGE;
	else
		*action = COUNTER_SYNAPSE_ACTION_NONE;

	return 0;
}

static int rkpwmc_function_read(struct counter_device *counter,
				struct counter_count *count,
				enum counter_function *function)
{
	*function = COUNTER_FUNCTION_INCREASE;

	return 0;
}

static int rkpwmc_watch_validate(struct counter_device *counter, const struct counter_watch *watch)
{
	if (watch->event != COUNTER_EVENT_CAPTURE)
		return -EINVAL;

	if (watch->channel >= ARRAY_SIZE(rkpwmc_counts))
		return -EINVAL;

	return 0;
}

static const struct counter_ops rkpwmc_ops = {
	.function_read = rkpwmc_function_read,
	.action_read = rkpwmc_action_read,
	.count_read = rkpwmc_count_read,
	.watch_validate = rkpwmc_watch_validate,
};

static irqreturn_t rkpwmc_irq_handler(int irq, void *data)
{
	struct rockchip_pwm_capture *pc = data;
	u32 intsts;
	u32 inten;
	u32 clr = 0;
	int ret;

	ret = regmap_read(pc->v4->map, PWMV4_REG_INTSTS, &intsts);
	if (ret)
		return IRQ_NONE;

	ret = regmap_read(pc->v4->map, PWMV4_REG_INT_EN, &inten);
	if (ret)
		return IRQ_NONE;

	intsts &= inten & PWMV4_CAPTURE_INT_MASK;
	if (!intsts)
		return IRQ_NONE;

	if (intsts & PWMV4_INT_LPC) {
		clr |= PWMV4_INT_LPC;
		counter_push_event(pc->counter, COUNTER_EVENT_CAPTURE, 0);
	}

	if (intsts & PWMV4_INT_HPC) {
		clr |= PWMV4_INT_HPC;
		counter_push_event(pc->counter, COUNTER_EVENT_CAPTURE, 1);
	}

	if (clr)
		regmap_write(pc->v4->map, PWMV4_REG_INTSTS, clr);

	return IRQ_HANDLED;
}

static int rockchip_pwm_capture_probe(struct platform_device *pdev)
{
	struct rockchip_pwm_capture *pc;
	struct rockchip_pwm_v4 *v4;
	struct counter_device *counter;
	struct device *dev = &pdev->dev;
	int ret;

	counter = devm_counter_alloc(dev, sizeof(*pc));
	if (!counter)
		return -ENOMEM;

	pc = counter_priv(counter);
	pc->counter = counter;
	mutex_init(&pc->lock);

	v4 = dev_get_drvdata(dev->parent);
	if (!v4)
		return dev_err_probe(dev, -ENODEV, "missing parent PWMv4 core data\n");

	pc->v4 = v4;

	counter->parent = dev;
	counter->name = pdev->name;
	counter->signals = rkpwmc_signals;
	counter->num_signals = ARRAY_SIZE(rkpwmc_signals);
	counter->ops = &rkpwmc_ops;
	counter->counts = rkpwmc_counts;
	counter->num_counts = ARRAY_SIZE(rkpwmc_counts);

	platform_set_drvdata(pdev, pc);

	regmap_write(v4->map, PWMV4_REG_INT_EN, PWMV4_INT_LPC_W(false) | PWMV4_INT_HPC_W(false));
	regmap_write(v4->map, PWMV4_REG_ENABLE, PWMV4_EN(false) | PWMV4_CLK_EN(false));
	regmap_write(v4->map, PWMV4_REG_INTSTS, PWMV4_CAPTURE_INT_MASK);

	ret = devm_request_irq(dev, v4->irq, rkpwmc_irq_handler, IRQF_SHARED, pdev->name, pc);
	if (ret)
		return ret;

	ret = counter_add(counter);
	if (ret) {
		dev_err_probe(dev, ret, "Failed to add counter\n");
		return ret;
	}

	return 0;
}

static void rockchip_pwm_capture_remove(struct platform_device *pdev)
{
	struct rockchip_pwm_capture *pc = platform_get_drvdata(pdev);
	struct rockchip_pwm_v4 *v4 = pc->v4;
	bool was_enabled;

	mutex_lock(&pc->lock);

	was_enabled = pc->enabled;
	WRITE_ONCE(pc->enabled, false);

	/* Deassert the shared interrupt line before freeing the IRQ. */
	regmap_write(v4->map, PWMV4_REG_INT_EN, PWMV4_INT_LPC_W(false) | PWMV4_INT_HPC_W(false));
	regmap_write(v4->map, PWMV4_REG_ENABLE, PWMV4_EN(false) | PWMV4_CLK_EN(false));
	regmap_write(v4->map, PWMV4_REG_INTSTS, PWMV4_CAPTURE_INT_MASK);

	mutex_unlock(&pc->lock);

	devm_free_irq(&pdev->dev, v4->irq, pc);
	counter_unregister(pc->counter);

	if (was_enabled) {
		clk_rate_exclusive_put(v4->core);
		clk_disable(v4->core);
		clk_disable(v4->pclk);
	}
}

static struct platform_driver rockchip_pwm_capture_driver = {
	.probe = rockchip_pwm_capture_probe,
	.remove = rockchip_pwm_capture_remove,
	.driver = {
		.name = "rockchip-pwm-v4-capture",
	},
};
module_platform_driver(rockchip_pwm_capture_driver);
MODULE_ALIAS("platform:rockchip-pwm-v4-capture");

MODULE_AUTHOR("Nicolas Frattaroli <nicolas.frattaroli@collabora.com>");
MODULE_AUTHOR("Damon Ding <damon.ding@rock-chips.com>");
MODULE_DESCRIPTION("Rockchip PWM Counter Capture Driver");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("COUNTER");
