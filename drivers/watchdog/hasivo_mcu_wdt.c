// SPDX-License-Identifier: GPL-2.0-only
/*
 * Watchdog driver for the Hasivo switch management MCU
 *
 * The MCU resets the board unless the host pings it. Its firmware has no
 * public documentation. The commands below come from the stock switch
 * firmware:
 *
 *   arm:     0x4f -> reg 0x09 (unlock), then 0x4f -> reg 0x0a
 *   disarm:  0x4f -> reg 0x09 (unlock), then 0x3f -> reg 0x0a
 *   ping:    0xee -> reg 0x0b
 *
 * Copyright (C) 2026 Manuel Stocker <mensi@mensi.ch>
 * Copyright (C) 2026 Carlo Szelinsky <github@szelinsky.de>
 */

#include <linux/array_size.h>
#include <linux/bitops.h>
#include <linux/dev_printk.h>
#include <linux/device/devres.h>
#include <linux/device-id/platform.h>
#include <linux/errno.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/stringify.h>
#include <linux/types.h>
#include <linux/watchdog.h>

#define HASIVO_WDT_REG_UNLOCK		0x09
#define HASIVO_WDT_UNLOCK_MAGIC		0x4f

#define HASIVO_WDT_REG_CMD		0x0a
#define HASIVO_WDT_CMD_ARM		0x4f
#define HASIVO_WDT_CMD_DISARM		0x3f

#define HASIVO_WDT_REG_PING		0x0b
#define HASIVO_WDT_PING_MAGIC		0xee

/*
 * The MCU firmware sets its own reset time, and the host cannot change
 * it. The exact value is not known: tests showed 10 to 30 seconds on
 * some boards, and it may be shorter on others. The stock firmware pings
 * every 2 seconds.
 *
 * So tell the watchdog core that the hardware needs a ping at least
 * every 4 seconds. The core then pings the MCU every 2 seconds, like the
 * stock firmware, and provides the timeout that user space asks for.
 */
#define HASIVO_WDT_TIMEOUT		15
#define HASIVO_WDT_HW_HEARTBEAT_MS	4000

static unsigned int timeout;
module_param(timeout, uint, 0);
MODULE_PARM_DESC(timeout, "Watchdog timeout in seconds (default="
		 __stringify(HASIVO_WDT_TIMEOUT) ")");

static bool nowayout = WATCHDOG_NOWAYOUT;
module_param(nowayout, bool, 0);
MODULE_PARM_DESC(nowayout,
		 "Watchdog cannot be stopped once started (default="
		 __stringify(WATCHDOG_NOWAYOUT) ")");

struct hasivo_mcu_wdt {
	struct regmap *regmap;
	struct watchdog_device wdd;
};

static int hasivo_mcu_wdt_cmd(struct hasivo_mcu_wdt *wdt, u8 cmd)
{
	/*
	 * Write unlock and command as one regmap sequence, so that no
	 * other user of the MCU can write in between.
	 */
	const struct reg_sequence seq[] = {
		{ HASIVO_WDT_REG_UNLOCK, HASIVO_WDT_UNLOCK_MAGIC },
		{ HASIVO_WDT_REG_CMD, cmd },
	};

	return regmap_multi_reg_write(wdt->regmap, seq, ARRAY_SIZE(seq));
}

static int hasivo_mcu_wdt_ping(struct watchdog_device *wdd)
{
	struct hasivo_mcu_wdt *wdt = watchdog_get_drvdata(wdd);

	return regmap_write(wdt->regmap, HASIVO_WDT_REG_PING,
			    HASIVO_WDT_PING_MAGIC);
}

static int hasivo_mcu_wdt_start(struct watchdog_device *wdd)
{
	struct hasivo_mcu_wdt *wdt = watchdog_get_drvdata(wdd);
	int ret;

	ret = hasivo_mcu_wdt_cmd(wdt, HASIVO_WDT_CMD_ARM);
	if (ret)
		return ret;

	/*
	 * It is not known whether arming restarts the MCU timer, so ping
	 * it as well.
	 */
	return hasivo_mcu_wdt_ping(wdd);
}

static int hasivo_mcu_wdt_stop(struct watchdog_device *wdd)
{
	struct hasivo_mcu_wdt *wdt = watchdog_get_drvdata(wdd);

	return hasivo_mcu_wdt_cmd(wdt, HASIVO_WDT_CMD_DISARM);
}

static void hasivo_mcu_wdt_disarm(void *data)
{
	struct hasivo_mcu_wdt *wdt = data;
	int ret;

	/* nowayout may also have been set at run time, through sysfs */
	if (test_bit(WDOG_NO_WAY_OUT, &wdt->wdd.status))
		return;

	/* If disarming fails, the board will reset soon, so say why */
	ret = hasivo_mcu_wdt_cmd(wdt, HASIVO_WDT_CMD_DISARM);
	if (ret)
		dev_warn(wdt->wdd.parent, "failed to disarm watchdog: %d\n",
			 ret);
}

static const struct watchdog_info hasivo_mcu_wdt_info = {
	.identity	= "Hasivo MCU Watchdog",
	.options	= WDIOF_SETTIMEOUT | WDIOF_KEEPALIVEPING |
			  WDIOF_MAGICCLOSE,
};

static const struct watchdog_ops hasivo_mcu_wdt_ops = {
	.owner		= THIS_MODULE,
	.start		= hasivo_mcu_wdt_start,
	.stop		= hasivo_mcu_wdt_stop,
	.ping		= hasivo_mcu_wdt_ping,
};

static int hasivo_mcu_wdt_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct hasivo_mcu_wdt *wdt;
	int ret;

	wdt = devm_kzalloc_obj(dev, *wdt);
	if (!wdt)
		return -ENOMEM;

	wdt->regmap = dev_get_regmap(dev->parent, NULL);
	if (!wdt->regmap)
		return dev_err_probe(dev, -ENODEV, "no parent regmap\n");

	wdt->wdd.info = &hasivo_mcu_wdt_info;
	wdt->wdd.ops = &hasivo_mcu_wdt_ops;
	wdt->wdd.parent = dev;
	wdt->wdd.timeout = HASIVO_WDT_TIMEOUT;
	wdt->wdd.max_hw_heartbeat_ms = HASIVO_WDT_HW_HEARTBEAT_MS;
	watchdog_init_timeout(&wdt->wdd, timeout, dev);
	watchdog_set_drvdata(&wdt->wdd, wdt);
	watchdog_set_nowayout(&wdt->wdd, nowayout);
	watchdog_stop_on_reboot(&wdt->wdd);
	watchdog_stop_on_unregister(&wdt->wdd);

	/*
	 * Once the driver is gone, nothing pings the MCU any more. So unless
	 * nowayout is set, disarm it when the driver is unbound or when probe
	 * fails after arming. Otherwise the board would reset.
	 */
	ret = devm_add_action(dev, hasivo_mcu_wdt_disarm, wdt);
	if (ret)
		return ret;

	/*
	 * The MCU is normally already armed when Linux starts, but it cannot
	 * tell us whether it is. So arm it here, to be sure. Then mark it as
	 * running, so the watchdog core pings it until user space opens the
	 * device. If it were only marked as running, nothing would ever arm
	 * it.
	 */
	ret = hasivo_mcu_wdt_start(&wdt->wdd);
	if (ret)
		return dev_err_probe(dev, ret, "failed to arm watchdog\n");

	set_bit(WDOG_HW_RUNNING, &wdt->wdd.status);

	return devm_watchdog_register_device(dev, &wdt->wdd);
}

static const struct platform_device_id hasivo_mcu_wdt_id[] = {
	{ .name = "hasivo-mcu-wdt" },
	{ }
};
MODULE_DEVICE_TABLE(platform, hasivo_mcu_wdt_id);

static struct platform_driver hasivo_mcu_wdt_driver = {
	.driver = {
		.name = "hasivo-mcu-wdt",
	},
	.probe = hasivo_mcu_wdt_probe,
	.id_table = hasivo_mcu_wdt_id,
};
module_platform_driver(hasivo_mcu_wdt_driver);

MODULE_AUTHOR("Manuel Stocker <mensi@mensi.ch>");
MODULE_AUTHOR("Carlo Szelinsky <github@szelinsky.de>");
MODULE_DESCRIPTION("Hasivo switch management MCU watchdog driver");
MODULE_LICENSE("GPL");
