// SPDX-License-Identifier: GPL-2.0-only
/*
 * Sophgo SG2042 shared timer
 *
 * On a dual-socket SG2042 system, each socket has its own CLINT timer that
 * provides the TIME counter of its harts. The SoC also has a DesignWare APB
 * timer that all harts of both sockets read at the same address. Use it as
 * the clocksource and sched_clock, so that timekeeping uses one counter.
 */

#include <linux/clk.h>
#include <linux/clocksource.h>
#include <linux/dw_apb_timer.h>
#include <linux/io.h>
#include <linux/mod_devicetable.h>
#include <linux/platform_device.h>
#include <linux/sched_clock.h>
#include <linux/slab.h>

/* Higher than the rating of the RISC-V timer clocksource */
#define SG2042_TIMER_RATING	450

#define SG2042_TIMER_CURRENT_VALUE	0x04

static void __iomem *sg2042_timer_base;

/* The counter counts down. */
static u64 notrace sg2042_timer_sched_clock(void)
{
	return ~readl_relaxed(sg2042_timer_base + SG2042_TIMER_CURRENT_VALUE);
}

static int sg2042_timer_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct dw_apb_clocksource *cs;
	void __iomem *base;
	unsigned long rate;
	struct clk *clk;
	int ret;

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	clk = devm_clk_get_enabled(dev, "pclk");
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "failed to enable the APB clock\n");

	clk = devm_clk_get_enabled(dev, "timer");
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "failed to enable the timer clock\n");

	ret = devm_clk_rate_exclusive_get(dev, clk);
	if (ret)
		return dev_err_probe(dev, ret, "failed to lock the timer clock rate\n");

	rate = clk_get_rate(clk);
	if (!rate)
		return dev_err_probe(dev, -EINVAL, "the timer clock has no rate\n");

	cs = dw_apb_clocksource_init(SG2042_TIMER_RATING, "sg2042-timer", base, rate);
	if (!cs)
		return -ENOMEM;

	dw_apb_clocksource_start(cs);

	ret = clocksource_register_hz(&cs->cs, rate);
	if (ret) {
		kfree(cs);
		return ret;
	}

	sg2042_timer_base = base;
	sched_clock_register(sg2042_timer_sched_clock, 32, rate);

	return 0;
}

static const struct of_device_id sg2042_timer_of_match[] = {
	{ .compatible = "sophgo,sg2042-timer" },
	{ }
};

static struct platform_driver sg2042_timer_driver = {
	.probe = sg2042_timer_probe,
	.driver = {
		.name = "sg2042-timer",
		.of_match_table = sg2042_timer_of_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(sg2042_timer_driver);
