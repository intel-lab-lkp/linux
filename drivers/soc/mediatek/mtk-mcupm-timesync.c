// SPDX-License-Identifier: GPL-2.0-only
#include <clocksource/arm_arch_timer.h>
#include <linux/bitfield.h>
#include <linux/devm-helpers.h>
#include <linux/io.h>
#include <linux/mod_devicetable.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/sched/clock.h>
#include <linux/slab.h>

#define MCUPM_TICK_HI		0x00
#define MCUPM_TICK_LO		0x04
#define MCUPM_NS_HI		0x08
#define MCUPM_NS_LO		0x0c
#define MCUPM_TIME_FROZEN	BIT(31)
#define MCUPM_TIME_VERSION	GENMASK(30, 28)
#define MCUPM_TIME_HIGH_WORD	GENMASK(27, 0)

#define MCUPM_REFRESH_INTERVAL	(30 * 60 * HZ)

struct mtk_mcupm_timesync {
	void __iomem *base;
	struct delayed_work work;
	u32 version;
};

static void mtk_mcupm_publish_time(struct mtk_mcupm_timesync *sync, bool frozen)
{
	unsigned long flags;
	u64 tick, ns;
	u32 header;

	local_irq_save(flags);
	tick = arch_timer_read_counter();
	ns = sched_clock();
	local_irq_restore(flags);

	sync->version = (sync->version + 1) & FIELD_MAX(MCUPM_TIME_VERSION);
	header = FIELD_PREP(MCUPM_TIME_VERSION, sync->version);
	if (frozen)
		header |= MCUPM_TIME_FROZEN;

	/* Firmware reads the pair when the headers in both high words match. */
	writel((upper_32_bits(tick) & MCUPM_TIME_HIGH_WORD) | header,
	       sync->base + MCUPM_TICK_HI);
	writel(lower_32_bits(tick), sync->base + MCUPM_TICK_LO);
	writel(lower_32_bits(ns), sync->base + MCUPM_NS_LO);
	writel((upper_32_bits(ns) & MCUPM_TIME_HIGH_WORD) | header,
	       sync->base + MCUPM_NS_HI);
}

static void mtk_mcupm_refresh(struct mtk_mcupm_timesync *sync)
{
	mtk_mcupm_publish_time(sync, false);
	queue_delayed_work(system_freezable_wq, &sync->work, MCUPM_REFRESH_INTERVAL);
}

static void mtk_mcupm_sync_work(struct work_struct *work)
{
	struct mtk_mcupm_timesync *sync =
		container_of(to_delayed_work(work), struct mtk_mcupm_timesync, work);

	mtk_mcupm_refresh(sync);
}

static int mtk_mcupm_timesync_suspend(struct device *dev)
{
	struct mtk_mcupm_timesync *sync = dev_get_drvdata(dev);

	cancel_delayed_work_sync(&sync->work);
	mtk_mcupm_publish_time(sync, true);

	return 0;
}

static int mtk_mcupm_timesync_resume(struct device *dev)
{
	mtk_mcupm_refresh(dev_get_drvdata(dev));

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(mtk_mcupm_timesync_pm_ops,
				mtk_mcupm_timesync_suspend, mtk_mcupm_timesync_resume);

static int mtk_mcupm_timesync_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mtk_mcupm_timesync *sync;
	int ret;

	sync = devm_kzalloc_obj(dev, *sync);
	if (!sync)
		return -ENOMEM;

	sync->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(sync->base))
		return PTR_ERR(sync->base);

	ret = devm_delayed_work_autocancel(dev, &sync->work, mtk_mcupm_sync_work);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, sync);
	sync->version = FIELD_GET(MCUPM_TIME_VERSION, readl(sync->base + MCUPM_NS_HI));
	mtk_mcupm_refresh(sync);

	return 0;
}

static const struct of_device_id mtk_mcupm_timesync_of_match[] = {
	{ .compatible = "mediatek,mt6983-mcupm-timesync" },
	{ }
};

static struct platform_driver mtk_mcupm_timesync_driver = {
	.probe = mtk_mcupm_timesync_probe,
	.driver = {
		.name = "mtk-mcupm-timesync",
		.of_match_table = mtk_mcupm_timesync_of_match,
		.pm = pm_sleep_ptr(&mtk_mcupm_timesync_pm_ops),
	},
};

static int __init mtk_mcupm_timesync_init(void)
{
	return platform_driver_register(&mtk_mcupm_timesync_driver);
}

/* The firmware needs a timer reference before the PSCI cpuidle initcall. */
arch_initcall(mtk_mcupm_timesync_init);
