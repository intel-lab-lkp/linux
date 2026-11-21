// SPDX-License-Identifier: GPL-2.0-only
/* SiRF AT550 free-running counter and match channel 0. */
#include <linux/clk.h>
#include <linux/clockchips.h>
#include <linux/clocksource.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/sched_clock.h>

#define AT550_MATCH0	0x08
#define AT550_STATUS	0x20
#define AT550_ENABLE	0x24
#define AT550_WATCHDOG	0x28
#define AT550_DIVIDER	0x2c

static void __iomem *at550_timer;
static struct clock_event_device at550_event;

static u64 notrace at550_sched_read(void)
{
	return readl_relaxed(at550_timer);
}

static int at550_shutdown(struct clock_event_device *event)
{
	writel(0, at550_timer + AT550_ENABLE);
	return 0;
}

static int at550_next_event(unsigned long delta,
			    struct clock_event_device *event)
{
	u32 target;

	writel(0, at550_timer + AT550_ENABLE);
	target = readl(at550_timer) + delta;
	writel(target, at550_timer + AT550_MATCH0);
	writel(1, at550_timer + AT550_STATUS);
	writel(1, at550_timer + AT550_ENABLE);
	if ((s32)(target - readl(at550_timer)) <= 0) {
		writel(0, at550_timer + AT550_ENABLE);
		return -ETIME;
	}
	return 0;
}

static irqreturn_t at550_timer_interrupt(int irq, void *data)
{
	struct clock_event_device *event = data;

	if (!(readl(at550_timer + AT550_STATUS) & 1))
		return IRQ_NONE;
	writel(0, at550_timer + AT550_ENABLE);
	writel(1, at550_timer + AT550_STATUS);
	event->event_handler(event);
	return IRQ_HANDLED;
}

static int __init at550_timer_init(struct device_node *node)
{
	struct clk *clk;
	unsigned long rate;
	unsigned int irq;
	int ret;

	if (at550_timer)
		return -EINVAL;
	at550_timer = of_iomap(node, 0);
	if (!at550_timer)
		return -ENOMEM;
	clk = of_clk_get(node, 0);
	if (IS_ERR(clk)) {
		ret = PTR_ERR(clk);
		goto unmap;
	}
	ret = clk_prepare_enable(clk);
	if (ret)
		goto put_clock;
	rate = clk_get_rate(clk);
	if (!rate) {
		ret = -EINVAL;
		goto disable_clock;
	}
	/* Do not disturb a running firmware watchdog or unknown divider bits. */
	if (readl(at550_timer + AT550_WATCHDOG) ||
	    readl(at550_timer + AT550_DIVIDER) > 0xffff) {
		ret = -EBUSY;
		goto disable_clock;
	}
	irq = irq_of_parse_and_map(node, 0);
	if (!irq) {
		ret = -EINVAL;
		goto disable_clock;
	}
	writel(0, at550_timer + AT550_ENABLE);
	writel(0x3f, at550_timer + AT550_STATUS);
	at550_event.name = "at550-match0";
	at550_event.features = CLOCK_EVT_FEAT_ONESHOT;
	at550_event.rating = 200;
	at550_event.set_next_event = at550_next_event;
	at550_event.set_state_shutdown = at550_shutdown;
	at550_event.set_state_oneshot = at550_shutdown;
	at550_event.set_state_oneshot_stopped = at550_shutdown;
	at550_event.tick_resume = at550_shutdown;
	at550_event.cpumask = cpumask_of(0);
	at550_event.irq = irq;
	ret = request_irq(irq, at550_timer_interrupt, IRQF_TIMER,
			 "at550-match0", &at550_event);
	if (ret)
		goto dispose_irq;
	ret = clocksource_mmio_init(at550_timer, "at550-counter", rate, 200,
				   32, clocksource_mmio_readl_up);
	if (ret)
		goto free_irq;
	/* Firmware has configured the divider; the supplied clock is its output. */
	sched_clock_register(at550_sched_read, 32, rate);
	clockevents_config_and_register(&at550_event, rate,
					max(32UL, rate / 10000), 0x7fffffff);
	return 0;

free_irq:
	free_irq(irq, &at550_event);
dispose_irq:
	irq_dispose_mapping(irq);
disable_clock:
	clk_disable_unprepare(clk);
put_clock:
	clk_put(clk);
unmap:
	iounmap(at550_timer);
	at550_timer = NULL;
	return ret;
}
TIMER_OF_DECLARE(at550, "sirf,at550-timer", at550_timer_init);
