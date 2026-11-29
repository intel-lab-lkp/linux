// SPDX-License-Identifier: GPL-2.0-only
/*
 * HiSilicon SoC reset code
 *
 * Copyright (c) 2014 HiSilicon Ltd.
 * Copyright (c) 2014 Linaro Ltd.
 *
 * Author: Haojian Zhuang <haojian.zhuang@linaro.org>
 */

#include <linux/delay.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/slab.h>

#include <asm/proc-fns.h>

struct hisi_reboot {
	struct notifier_block nb;
	void __iomem *base;
	u32 offset;
};

static int hisi_restart_handler(struct notifier_block *this,
				unsigned long mode, void *cmd)
{
	struct hisi_reboot *reboot = container_of(this, struct hisi_reboot, nb);

	writel_relaxed(0xdeadbeef, reboot->base + reboot->offset);

	while (1)
		cpu_do_idle();

	return NOTIFY_DONE;
}

static int hisi_reboot_probe(struct platform_device *pdev)
{
	struct device_node *np = pdev->dev.of_node;
	struct hisi_reboot *reboot;
	int err;

	reboot = devm_kzalloc(&pdev->dev, sizeof(*reboot), GFP_KERNEL);
	if (!reboot)
		return -ENOMEM;

	reboot->base = of_iomap(np, 0);
	if (!reboot->base) {
		WARN(1, "failed to map base address");
		return -ENODEV;
	}

	if (of_property_read_u32(np, "reboot-offset", &reboot->offset) < 0) {
		pr_err("failed to find reboot-offset property\n");
		iounmap(reboot->base);
		return -EINVAL;
	}

	platform_set_drvdata(pdev, reboot);
	reboot->nb.notifier_call = hisi_restart_handler;
	reboot->nb.priority = 128;
	err = register_restart_handler(&reboot->nb);
	if (err) {
		dev_err(&pdev->dev, "cannot register restart handler (err=%d)\n",
			err);
		iounmap(reboot->base);
	}

	return err;
}

static void hisi_reboot_remove(struct platform_device *pdev)
{
	struct hisi_reboot *reboot = platform_get_drvdata(pdev);

	unregister_restart_handler(&reboot->nb);
	iounmap(reboot->base);
}

static const struct of_device_id hisi_reboot_of_match[] = {
	{ .compatible = "hisilicon,sysctrl" },
	{}
};
MODULE_DEVICE_TABLE(of, hisi_reboot_of_match);

static struct platform_driver hisi_reboot_driver = {
	.probe = hisi_reboot_probe,
	.remove = hisi_reboot_remove,
	.driver = {
		.name = "hisi-reboot",
		.of_match_table = hisi_reboot_of_match,
	},
};
module_platform_driver(hisi_reboot_driver);
