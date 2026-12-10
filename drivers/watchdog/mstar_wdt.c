// SPDX-License-Identifier: GPL-2.0-only
/*
 * MStar M7642 / MediaTek MT9652 watchdog.
 *
 * The block sits at 0x1f006000 and is driven by the 12 MHz crystal:
 *
 *	0x00	byte, write 1 to load the counter
 *	0x10	u16, timeout in ticks, low half
 *	0x14	u16, timeout in ticks, high half
 *
 * There is no register that reads the remaining count back, so the driver
 * caches the timeout it programmed.  Loading the counter also starts the
 * countdown, so a "ping" simply loads it again.
 *
 * Writing a zero timeout disables it: the block treats itself as stopped while
 * both timeout halves are zero.
 */

#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/watchdog.h>

#define MSTAR_WDT_KICK		0x00
#define MSTAR_WDT_TIMEOUT_LO	0x10
#define MSTAR_WDT_TIMEOUT_HI	0x14

/* The counter runs off the 12 MHz crystal. */
#define MSTAR_WDT_TICKS_PER_MS	12000u
#define MSTAR_WDT_MAX_MS	(U32_MAX / MSTAR_WDT_TICKS_PER_MS)

struct mstar_wdt {
	void __iomem		*base;
	struct watchdog_device	wdd;
};

static inline void mstar_wdt_write_ticks(struct mstar_wdt *wdt, u32 ticks)
{
	writew(ticks & 0xffff, wdt->base + MSTAR_WDT_TIMEOUT_LO);
	writew(ticks >> 16, wdt->base + MSTAR_WDT_TIMEOUT_HI);
}

static int mstar_wdt_start(struct watchdog_device *wdd)
{
	struct mstar_wdt *wdt = watchdog_get_drvdata(wdd);

	mstar_wdt_write_ticks(wdt, wdd->timeout * MSTAR_WDT_TICKS_PER_MS);
	writeb(1, wdt->base + MSTAR_WDT_KICK);

	return 0;
}

static int mstar_wdt_stop(struct watchdog_device *wdd)
{
	struct mstar_wdt *wdt = watchdog_get_drvdata(wdd);

	mstar_wdt_write_ticks(wdt, 0);

	return 0;
}

static int mstar_wdt_ping(struct watchdog_device *wdd)
{
	struct mstar_wdt *wdt = watchdog_get_drvdata(wdd);

	writeb(1, wdt->base + MSTAR_WDT_KICK);

	return 0;
}

static int mstar_wdt_set_timeout(struct watchdog_device *wdd,
				 unsigned int timeout)
{
	struct mstar_wdt *wdt = watchdog_get_drvdata(wdd);

	wdd->timeout = timeout;

	/*
	 * Only reprogram while the watchdog is running: writing a timeout to a
	 * stopped watchdog would start it.
	 */
	if (watchdog_active(wdd))
		mstar_wdt_write_ticks(wdt, timeout * MSTAR_WDT_TICKS_PER_MS);

	return 0;
}

static bool nowayout = WATCHDOG_NOWAYOUT;
module_param(nowayout, bool, 0);
MODULE_PARM_DESC(nowayout, "Watchdog cannot be stopped once started (default="
		 __MODULE_STRING(WATCHDOG_NOWAYOUT) ")");

static const struct watchdog_info mstar_wdt_info = {
	.options	= WDIOF_SETTIMEOUT | WDIOF_KEEPALIVEPING |
			  WDIOF_MAGICCLOSE,
	.identity	= "MStar M7642 watchdog",
};

static const struct watchdog_ops mstar_wdt_ops = {
	.owner		= THIS_MODULE,
	.start		= mstar_wdt_start,
	.stop		= mstar_wdt_stop,
	.ping		= mstar_wdt_ping,
	.set_timeout	= mstar_wdt_set_timeout,
};

static int mstar_wdt_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct watchdog_device *wdd;
	struct mstar_wdt *wdt;

	wdt = devm_kzalloc(dev, sizeof(*wdt), GFP_KERNEL);
	if (!wdt)
		return -ENOMEM;

	wdt->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(wdt->base))
		return PTR_ERR(wdt->base);

	wdd = &wdt->wdd;
	wdd->info = &mstar_wdt_info;
	wdd->ops = &mstar_wdt_ops;
	wdd->parent = dev;
	wdd->min_timeout = 1;
	wdd->max_timeout = MSTAR_WDT_MAX_MS;
	wdd->timeout = 10;
	watchdog_init_timeout(wdd, 0, dev);
	watchdog_set_nowayout(wdd, nowayout);

	watchdog_set_drvdata(wdd, wdt);
	watchdog_stop_on_reboot(wdd);
	watchdog_stop_on_unregister(wdd);

	return devm_watchdog_register_device(dev, wdd);
}

static const struct of_device_id mstar_wdt_of_match[] = {
	{ .compatible = "mstar,m7642-wdt" },
	{ }
};
MODULE_DEVICE_TABLE(of, mstar_wdt_of_match);

static struct platform_driver mstar_wdt_driver = {
	.probe	= mstar_wdt_probe,
	.driver	= {
		.name		= "mstar-m7642-wdt",
		.of_match_table	= mstar_wdt_of_match,
	},
};
module_platform_driver(mstar_wdt_driver);

MODULE_AUTHOR("Emfox Zhou <emfox@debian.org>");
MODULE_DESCRIPTION("MStar M7642 watchdog");
MODULE_LICENSE("GPL");
