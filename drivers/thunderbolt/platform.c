// SPDX-License-Identifier: GPL-2.0
/*
 * Thunderbolt driver - NHI driver (Platform bus specific implementation)
 *
 * Author: Chunfeng Yun <chunfeng.yun@mediatek.com>
 */

#include <linux/acpi.h>
#include <linux/interrupt.h>
#include <linux/errno.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/pm_wakeirq.h>
#include <linux/slab.h>

#include "nhi.h"
#include "tb.h"

/**
 * struct tb_nhi_platform - NHI device connected over platform bus
 * @nhi: Thunderbolt native host interface.
 * @wake_irq: Optional dedicated wakeup interrupt.
 */
struct tb_nhi_platform {
	struct tb_nhi nhi;
	int wake_irq;
};

static inline struct tb_nhi_platform *nhi_to_platform(struct tb_nhi *nhi)
{
	return container_of(nhi, struct tb_nhi_platform, nhi);
}

static int nhi_platform_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct tb_nhi_platform *nhi_plat;
	struct tb_nhi *nhi;
	int ret;

	nhi_plat = devm_kzalloc_obj(dev, *nhi_plat);
	if (!nhi_plat)
		return -ENOMEM;

	nhi = &nhi_plat->nhi;
	nhi->dev = dev;

	nhi->iobase = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(nhi->iobase))
		return PTR_ERR(nhi->iobase);

	ret = platform_get_irq(pdev, 0);
	if (ret < 0)
		return ret;

	nhi->irq = ret;

	/*
	 * Since the wake interrupt is implementation specific, make it
	 * optional.
	 */
	ret = platform_get_irq_optional(pdev, 1);
	if (ret < 0 && ret != -ENXIO)
		return dev_err_probe(dev, ret, "failed to get wake IRQ\n");
	if (ret > 0)
		nhi_plat->wake_irq = ret;

	pm_runtime_set_active(dev);
	pm_runtime_get_noresume(dev);
	pm_runtime_enable(dev);

	/* Enable system wakeup capability */
	device_set_wakeup_capable(dev, true);

	if (nhi_plat->wake_irq) {
		ret = dev_pm_set_dedicated_wake_irq(dev, nhi_plat->wake_irq);
		if (ret) {
			dev_err_probe(dev, ret,
				      "failed to set wake interrupt %d\n",
				      nhi_plat->wake_irq);
			goto wake_irq_err;
		}
	}

	ret = tb_nhi_probe(nhi);
	if (ret)
		goto probe_err;

	device_enable_async_suspend(dev);

	return 0;

probe_err:
	if (nhi_plat->wake_irq)
		dev_pm_clear_wake_irq(dev);

wake_irq_err:
	device_set_wakeup_capable(dev, false);
	pm_runtime_put_noidle(dev);
	pm_runtime_disable(dev);
	pm_runtime_set_suspended(dev);
	return ret;
}

static void nhi_platform_do_remove(struct platform_device *pdev, bool reset)
{
	struct tb *tb = platform_get_drvdata(pdev);
	struct device *dev = &pdev->dev;
	struct tb_nhi *nhi = tb->nhi;
	struct tb_nhi_platform *nhi_plat = nhi_to_platform(nhi);

	tb_nhi_remove(nhi, reset);

	if (nhi_plat->wake_irq)
		dev_pm_clear_wake_irq(dev);

	device_set_wakeup_capable(dev, false);
	pm_runtime_put_noidle(dev);
	pm_runtime_disable(dev);
	pm_runtime_set_suspended(dev);
}

static void nhi_platform_remove(struct platform_device *pdev)
{
	nhi_platform_do_remove(pdev, false);
}

static void nhi_platform_shutdown(struct platform_device *pdev)
{
	nhi_platform_do_remove(pdev, true);
}

#ifdef CONFIG_ACPI
static const struct acpi_device_id nhi_platform_acpi_match[] = {
	{ "ACPI0015", 0 },
	{ }
};
MODULE_DEVICE_TABLE(acpi, nhi_platform_acpi_match);
#endif

static struct platform_driver nhi_platform_driver = {
	.probe = nhi_platform_probe,
	.remove = nhi_platform_remove,
	.shutdown = nhi_platform_shutdown,
	.driver = {
		.name = "thunderbolt",
		.acpi_match_table = ACPI_PTR(nhi_platform_acpi_match),
		.pm = &tb_nhi_pm_ops,
	},
};

module_platform_driver(nhi_platform_driver);
MODULE_ALIAS("platform:thunderbolt");
MODULE_DESCRIPTION("Thunderbolt/USB4 platform host interface driver");
MODULE_LICENSE("GPL");
