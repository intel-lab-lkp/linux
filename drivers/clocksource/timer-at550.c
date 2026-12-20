// SPDX-License-Identifier: GPL-2.0-only
/*
 * SiRF AT550 system timer
 *
 * A free-running counter behind a divider, with six 32-bit match
 * channels. The low 32 bits of the counter are used as clocksource and
 * sched_clock, match channel 0 as a one-shot clock event device.
 */

#define pr_fmt(fmt) "at550-timer: " fmt

#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/clockchips.h>
#include <linux/clocksource.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/sched_clock.h>

#define AT550_COUNTER		0x00
#define AT550_MATCH0		0x08
#define AT550_STATUS		0x20
#define AT550_ENABLE		0x24
#define AT550_WATCHDOG		0x28
#define AT550_DIVIDER		0x2c

#define AT550_STATUS_MATCH0	BIT(0)
#define AT550_STATUS_ALL	GENMASK(5, 0)
#define AT550_ENABLE_MATCH0	BIT(0)
#define AT550_DIVIDER_MASK	GENMASK(15, 0)

static void __iomem *at550_timer;

static u64 notrace at550_sched_read(void)
{
	return readl_relaxed(at550_timer + AT550_COUNTER);
}

static int at550_shutdown(struct clock_event_device *evt)
{
	writel(0, at550_timer + AT550_ENABLE);

	return 0;
}

static int at550_next_event(unsigned long delta, struct clock_event_device *evt)
{
	u32 target;

	writel(0, at550_timer + AT550_ENABLE);

	/* Update MATCH0 first, so that a match on the old value is not left pending */
	target = readl(at550_timer + AT550_COUNTER) + delta;
	writel(target, at550_timer + AT550_MATCH0);
	writel(AT550_STATUS_MATCH0, at550_timer + AT550_STATUS);

	writel(AT550_ENABLE_MATCH0, at550_timer + AT550_ENABLE);

	return 0;
}

static struct clock_event_device at550_event = {
	.name				= "at550-match0",
	.features			= CLOCK_EVT_FEAT_ONESHOT,
	.rating				= 200,
	.set_next_event			= at550_next_event,
	.set_state_shutdown		= at550_shutdown,
	.set_state_oneshot		= at550_shutdown,
	.set_state_oneshot_stopped	= at550_shutdown,
	.tick_resume			= at550_shutdown,
};

static irqreturn_t at550_timer_interrupt(int irq, void *dev_id)
{
	struct clock_event_device *evt = dev_id;

	if (!(readl(at550_timer + AT550_STATUS) & AT550_STATUS_MATCH0))
		return IRQ_NONE;

	writel(0, at550_timer + AT550_ENABLE);
	writel(AT550_STATUS_MATCH0, at550_timer + AT550_STATUS);

	evt->event_handler(evt);

	return IRQ_HANDLED;
}

static int __init at550_timer_init(struct device_node *node)
{
	unsigned long rate;
	unsigned int irq;
	struct clk *clk;
	int ret;

	if (at550_timer)
		return -EINVAL;

	at550_timer = of_iomap(node, 0);
	if (!at550_timer)
		return -ENOMEM;

	clk = of_clk_get(node, 0);
	if (IS_ERR(clk)) {
		ret = PTR_ERR(clk);
		goto err_unmap;
	}

	ret = clk_prepare_enable(clk);
	if (ret)
		goto err_put_clk;

	/* The counter clock is the divider output, as set up by the firmware */
	rate = clk_get_rate(clk);
	if (!rate) {
		ret = -EINVAL;
		goto err_disable_clk;
	}

	/*
	 * Leave the block alone if the firmware left the watchdog running,
	 * nothing in Linux would service it. The divider is not reprogrammed.
	 */
	if (readl(at550_timer + AT550_WATCHDOG) ||
	    (readl(at550_timer + AT550_DIVIDER) & ~AT550_DIVIDER_MASK)) {
		pr_err("Watchdog running or unexpected divider setting\n");
		ret = -EBUSY;
		goto err_disable_clk;
	}

	irq = irq_of_parse_and_map(node, 0);
	if (!irq) {
		ret = -EINVAL;
		goto err_disable_clk;
	}

	writel(0, at550_timer + AT550_ENABLE);
	writel(AT550_STATUS_ALL, at550_timer + AT550_STATUS);

	at550_event.cpumask = cpumask_of(0);
	at550_event.irq = irq;

	ret = request_irq(irq, at550_timer_interrupt, IRQF_TIMER,
			  "at550-match0", &at550_event);
	if (ret)
		goto err_dispose_irq;

	ret = clocksource_mmio_init(at550_timer + AT550_COUNTER, "at550-counter",
				    rate, 200, 32, clocksource_mmio_readl_up);
	if (ret)
		goto err_free_irq;

	sched_clock_register(at550_sched_read, 32, rate);
	clockevents_config_and_register(&at550_event, rate,
					max(32UL, rate / 10000), 0x7fffffff);

	return 0;

err_free_irq:
	free_irq(irq, &at550_event);
err_dispose_irq:
	irq_dispose_mapping(irq);
err_disable_clk:
	clk_disable_unprepare(clk);
err_put_clk:
	clk_put(clk);
err_unmap:
	iounmap(at550_timer);
	at550_timer = NULL;

	return ret;
}
TIMER_OF_DECLARE(at550, "sirf,at550-timer", at550_timer_init);
