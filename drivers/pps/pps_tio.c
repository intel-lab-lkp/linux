// SPDX-License-Identifier: GPL-2.0-only
/*
 * Intel Timed I/O PPS Hardware Driver
 *
 * Copyright (C) 2026 Intel Corporation
 */

#include <linux/acpi.h>
#include <linux/auxiliary_bus.h>
#include <linux/idr.h>
#include <linux/module.h>
#include <linux/platform_device.h>

#include <asm/cpu_device_id.h>

#include "pps_tio.h"

static DEFINE_IDA(pps_tio_ida);

void pps_tio_disable(struct pps_tio *tio)
{
	u32 ctrl = readl(tio->base + TIOCTL);

	hi_lo_writeq(0, tio->base + TIOCOMPV);
	writel(ctrl & ~TIOCTL_EN, tio->base + TIOCTL);
	tio->state = TIO_IDLE;
}
EXPORT_SYMBOL_NS_GPL(pps_tio_disable, "PPS_TIO");

void pps_tio_configure(struct pps_tio *tio, enum tio_state state)
{
	u32 ctrl;

	/* Clear the compare value before enabling the device. */
	pps_tio_disable(tio);
	ctrl = readl(tio->base + TIOCTL);
	ctrl &= ~(TIOCTL_DIR | TIOCTL_EP);
	if (state == TIO_GENERATING)
		ctrl |= TIOCTL_EP_TOGGLE_EDGE;
	else
		ctrl |= TIOCTL_DIR | (tio->capture_falling ? TIOCTL_EP_FALLING_EDGE :
							       TIOCTL_EP_RISING_EDGE);
	writel(ctrl, tio->base + TIOCTL);
	writel(ctrl | TIOCTL_EN, tio->base + TIOCTL);
	tio->state = state;
}
EXPORT_SYMBOL_NS_GPL(pps_tio_configure, "PPS_TIO");

static void pps_tio_aux_release(struct device *dev)
{
	struct auxiliary_device *aux = container_of(dev, struct auxiliary_device, dev);

	kfree(aux);
}

static struct auxiliary_device *pps_tio_add_aux(struct pps_tio *tio,
						const char *name)
{
	struct auxiliary_device *aux;
	int ret;

	aux = kzalloc_obj(*aux);
	if (!aux)
		return ERR_PTR(-ENOMEM);

	aux->name = name;
	aux->id = tio->id;
	aux->dev.parent = tio->dev;
	aux->dev.platform_data = tio;
	aux->dev.release = pps_tio_aux_release;
	ret = auxiliary_device_init(aux);
	if (ret) {
		kfree(aux);
		return ERR_PTR(ret);
	}
	ret = auxiliary_device_add(aux);
	if (ret) {
		auxiliary_device_uninit(aux);
		return ERR_PTR(ret);
	}
	return aux;
}

static void pps_tio_del_aux(struct auxiliary_device *aux)
{
	auxiliary_device_delete(aux);
	auxiliary_device_uninit(aux);
}

static int pps_tio_probe(struct platform_device *pdev)
{
	struct pps_tio *tio;
	int ret;

	if (!(cpu_feature_enabled(X86_FEATURE_TSC_KNOWN_FREQ) &&
	      cpu_feature_enabled(X86_FEATURE_ART)))
		return dev_err_probe(&pdev->dev, -ENODEV, "TSC/ART is not enabled\n");

	tio = devm_kzalloc(&pdev->dev, sizeof(*tio), GFP_KERNEL);
	if (!tio)
		return -ENOMEM;
	tio->dev = &pdev->dev;
	tio->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(tio->base))
		return PTR_ERR(tio->base);
	mutex_init(&tio->mutex);
	spin_lock_init(&tio->lock);
	platform_set_drvdata(pdev, tio);
	pps_tio_disable(tio);

	ret = ida_alloc(&pps_tio_ida, GFP_KERNEL);
	if (ret < 0)
		return ret;
	tio->id = ret;
	tio->generator = pps_tio_add_aux(tio, "generator");
	if (IS_ERR(tio->generator)) {
		ret = PTR_ERR(tio->generator);
		goto free_id;
	}
	tio->capture = pps_tio_add_aux(tio, "client");
	if (IS_ERR(tio->capture)) {
		ret = PTR_ERR(tio->capture);
		goto del_generator;
	}
	return 0;

del_generator:
	pps_tio_del_aux(tio->generator);
free_id:
	ida_free(&pps_tio_ida, tio->id);
	return ret;
}

static void pps_tio_remove(struct platform_device *pdev)
{
	struct pps_tio *tio = platform_get_drvdata(pdev);

	mutex_lock(&tio->mutex);
	tio->removing = true;
	mutex_unlock(&tio->mutex);
	pps_tio_del_aux(tio->capture);
	pps_tio_del_aux(tio->generator);
	ida_free(&pps_tio_ida, tio->id);
}

static const struct acpi_device_id pps_tio_acpi_match[] = {
	{ "INTC1021" },
	{ "INTC1022" },
	{ "INTC1023" },
	{ "INTC1024" },
	{ }
};
MODULE_DEVICE_TABLE(acpi, pps_tio_acpi_match);

static struct platform_driver pps_tio_driver = {
	.probe = pps_tio_probe,
	.remove = pps_tio_remove,
	.driver = {
		.name = "intel-pps-gen-tio",
		.acpi_match_table = pps_tio_acpi_match,
	},
};
module_platform_driver(pps_tio_driver);

MODULE_AUTHOR("Voon Weifeng <weifeng.voon@intel.com>");
MODULE_DESCRIPTION("Intel Timed I/O PPS hardware driver");
MODULE_LICENSE("GPL");
