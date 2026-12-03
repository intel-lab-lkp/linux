// SPDX-License-Identifier: GPL-2.0-only
/*
 * Firmware-first CPER error source provider.
 *
 * This driver shares the GHES CPER helpers so we keep the reporting and
 * notifier behaviour identical to ACPI GHES.
 *
 * Copyright (C) 2026 ARM Ltd.
 * Author: Ahmed Tiba <ahmed.tiba@arm.com>
 */

#include <linux/bitops.h>
#include <linux/cper.h>
#include <linux/device-id/of.h>
#include <linux/idr.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/panic.h>
#include <linux/platform_device.h>
#include <linux/slab.h>

#include <acpi/ghes.h>
#include <acpi/ghes_cper.h>

static DEFINE_IDA(cper_esource_source_ids);
static DEFINE_MUTEX(cper_esource_pool_lock);
static bool cper_esource_pool_ready;

struct cper_esource_ack {
	void __iomem *addr;
	bool present;
};

struct cper_esource {
	struct device *dev;
	void __iomem *status;
	size_t status_len;

	struct cper_esource_ack ack;

	struct acpi_hest_generic generic;
	struct acpi_hest_generic_status *estatus;

	int irq;
};

static void __iomem *cper_esource_map_region(struct device *dev,
					     unsigned int index, size_t *size,
					     resource_size_t *start)
{
	resource_size_t resource_len;
	struct resource res;
	void __iomem *addr;

	if (of_reserved_mem_region_to_resource(dev->of_node, index, &res))
		return ERR_PTR(dev_err_probe(dev, -EINVAL,
					     "unable to resolve memory-region %u\n",
					     index));

	resource_len = resource_size(&res);
	if (!resource_len)
		return ERR_PTR(dev_err_probe(dev, -EINVAL,
					     "memory-region %u has zero length\n",
					     index));
	if (resource_len > SIZE_MAX)
		return ERR_PTR(dev_err_probe(dev, -EOVERFLOW,
					     "memory-region %u is too large\n",
					     index));

	*size = resource_len;
	if (start)
		*start = res.start;

	addr = devm_ioremap(dev, res.start, *size);
	if (!addr)
		return ERR_PTR(dev_err_probe(dev, -ENOMEM,
					     "failed to map memory-region %u\n",
					     index));

	return addr;
}

static void cper_esource_release_source_id(void *data)
{
	struct cper_esource *ctx = data;

	ida_free(&cper_esource_source_ids, ctx->generic.header.source_id);
}

static int cper_esource_init_pool(void)
{
	struct device_node *np;
	unsigned int count = 0;
	int rc = 0;

	mutex_lock(&cper_esource_pool_lock);
	if (cper_esource_pool_ready)
		goto out_unlock;

	for_each_compatible_node(np, NULL, "arm,ras-cper")
		if (of_device_is_available(np))
			count++;

	rc = ghes_estatus_pool_init(count ?: 1);
	if (!rc)
		cper_esource_pool_ready = true;

out_unlock:
	mutex_unlock(&cper_esource_pool_lock);
	return rc;
}

static size_t cper_esource_estatus_len(struct acpi_hest_generic_status *estatus)
{
	if (estatus->raw_data_length)
		return (size_t)estatus->raw_data_offset +
		       (size_t)estatus->raw_data_length;
	else
		return sizeof(*estatus) + (size_t)estatus->data_length;
}

static int cper_esource_get_estatus_len(struct cper_esource *ctx, size_t *len)
{
	if (!ctx->estatus->block_status)
		return -ENOENT;

	if (ctx->estatus->data_length >
	    ctx->status_len - sizeof(*ctx->estatus))
		return -EINVAL;

	if (cper_estatus_check_header(ctx->estatus))
		return -EINVAL;

	if (ctx->estatus->raw_data_length &&
	    (ctx->estatus->raw_data_offset > ctx->status_len ||
	     ctx->estatus->raw_data_length >
	     ctx->status_len - ctx->estatus->raw_data_offset))
		return -EINVAL;

	*len = cper_esource_estatus_len(ctx->estatus);
	if (*len < sizeof(*ctx->estatus) || *len > ctx->status_len)
		return -EINVAL;

	return 0;
}

static void cper_esource_ack(struct cper_esource *ctx)
{
	u32 val;

	if (!ctx->ack.present)
		return;

	val = readl(ctx->ack.addr);
	writel(val | BIT(0), ctx->ack.addr);
}

static void cper_esource_clear_status(struct cper_esource *ctx)
{
	ctx->estatus->block_status = 0;
	writel(0, ctx->status);
}

static void cper_esource_fatal(struct cper_esource *ctx)
{
	__ghes_print_estatus(KERN_EMERG, &ctx->generic, ctx->estatus);
	add_taint(TAINT_MACHINE_CHECK, LOCKDEP_STILL_OK);
	cper_esource_clear_status(ctx);
	cper_esource_ack(ctx);
	panic("GHES: fatal firmware-first CPER record from %s\n",
	      dev_name(ctx->dev));
}

static irqreturn_t cper_esource_process(struct cper_esource *ctx)
{
	unsigned int recovery = 0;
	size_t estatus_len, snapshot_len;
	int rc;
	int sev;

	if (!readl(ctx->status))
		return IRQ_NONE;

	memcpy_fromio(ctx->estatus, ctx->status, sizeof(*ctx->estatus));

	rc = cper_esource_get_estatus_len(ctx, &estatus_len);
	if (rc == -ENOENT)
		return IRQ_NONE;
	if (rc)
		goto invalid;

	memcpy_fromio(ctx->estatus, ctx->status, estatus_len);
	rc = cper_esource_get_estatus_len(ctx, &snapshot_len);
	if (rc || snapshot_len != estatus_len)
		goto invalid;
	if (cper_estatus_check(ctx->estatus))
		goto invalid;

	sev = ghes_severity(ctx->estatus->error_severity);
	if (sev >= GHES_SEV_PANIC)
		cper_esource_fatal(ctx);

	if (!ghes_estatus_cached(ctx->estatus) &&
	    ghes_print_estatus(NULL, &ctx->generic, ctx->estatus))
		ghes_estatus_cache_add(&ctx->generic, ctx->estatus);

	if (IS_ENABLED(CONFIG_MEMORY_FAILURE))
		recovery |= GHES_CPER_RECOVER_MEMORY;
	if (IS_ENABLED(CONFIG_PCIEAER))
		recovery |= GHES_CPER_RECOVER_PCIE;

	ghes_cper_handle_status(ctx->dev, &ctx->generic, ctx->estatus, false,
				recovery);
	cper_esource_clear_status(ctx);
	cper_esource_ack(ctx);

	return IRQ_HANDLED;

invalid:
	dev_warn_ratelimited(ctx->dev, FW_WARN GHES_PFX
			     "Invalid error status block\n");
	cper_esource_clear_status(ctx);
	cper_esource_ack(ctx);
	return IRQ_HANDLED;
}

static irqreturn_t cper_esource_irq(int irq, void *data)
{
	struct cper_esource *ctx = data;

	return cper_esource_process(ctx);
}

static int cper_esource_init_ack(struct cper_esource *ctx)
{
	struct device *dev = ctx->dev;
	resource_size_t start;
	size_t size;

	ctx->ack.addr = cper_esource_map_region(dev, 1, &size, &start);
	if (IS_ERR(ctx->ack.addr))
		return PTR_ERR(ctx->ack.addr);

	if (size < sizeof(u32))
		return dev_err_probe(dev, -EINVAL,
				     "ack resource is smaller than 4 bytes\n");
	if (!IS_ALIGNED(start, sizeof(u32)))
		return dev_err_probe(dev, -EINVAL,
				     "ack resource is not naturally aligned\n");

	ctx->ack.present = true;
	return 0;
}

static int cper_esource_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct cper_esource *ctx;
	resource_size_t status_start;
	size_t size;
	int source_id;
	int rc;

	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->dev = dev;

	ctx->status = cper_esource_map_region(dev, 0, &size, &status_start);
	if (IS_ERR(ctx->status))
		return PTR_ERR(ctx->status);

	if (!IS_ALIGNED(status_start, sizeof(ctx->estatus->block_status)))
		return dev_err_probe(dev, -EINVAL,
				     "status resource is not naturally aligned\n");

	ctx->status_len = min_t(size_t, size, GHES_ESTATUS_MAX_SIZE);
	if (size > ctx->status_len)
		dev_warn(dev, "using the first %zu bytes of the status region\n",
			 ctx->status_len);
	if (ctx->status_len < sizeof(*ctx->estatus))
		return dev_err_probe(dev, -EINVAL,
				     "status region is smaller than a CPER header\n");

	rc = cper_esource_init_ack(ctx);
	if (rc)
		return rc;

	rc = cper_esource_init_pool();
	if (rc)
		return rc;

	ctx->estatus = devm_kzalloc(dev, ctx->status_len, GFP_KERNEL);
	if (!ctx->estatus)
		return -ENOMEM;

	/* Keep source_id 0 unused so a zeroed header is never treated as valid. */
	source_id = ida_alloc_min(&cper_esource_source_ids, 1, GFP_KERNEL);
	if (source_id < 0)
		return source_id;
	if (source_id > U16_MAX) {
		ida_free(&cper_esource_source_ids, source_id);
		return -ENOSPC;
	}

	ctx->generic.header.type = ACPI_HEST_TYPE_GENERIC_ERROR;
	ctx->generic.header.source_id = source_id;

	rc = devm_add_action_or_reset(dev, cper_esource_release_source_id,
				      ctx);
	if (rc)
		return rc;

	ctx->generic.notify.type = ACPI_HEST_NOTIFY_EXTERNAL;
	ctx->generic.error_block_length = ctx->status_len;

	ctx->irq = platform_get_irq(pdev, 0);
	if (ctx->irq < 0)
		return ctx->irq;

	rc = devm_request_irq(dev, ctx->irq, cper_esource_irq, 0,
			      dev_name(dev), ctx);
	if (rc)
		return dev_err_probe(dev, rc, "failed to request interrupt\n");

	disable_irq(ctx->irq);
	cper_esource_process(ctx);
	enable_irq(ctx->irq);

	return 0;
}

static const struct of_device_id cper_esource_of_match[] = {
	{ .compatible = "arm,ras-cper" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, cper_esource_of_match);

static struct platform_driver cper_esource_driver = {
	.driver = {
		.name = "cper-esource",
		.of_match_table = cper_esource_of_match,
	},
	.probe = cper_esource_probe,
};

module_platform_driver(cper_esource_driver);

MODULE_AUTHOR("Ahmed Tiba <ahmed.tiba@arm.com>");
MODULE_DESCRIPTION("Firmware-first CPER provider");
MODULE_LICENSE("GPL");
