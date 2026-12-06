// SPDX-License-Identifier: GPL-2.0-only
#include <linux/elf.h>
#include <linux/firmware.h>
#include <linux/ioport.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/remoteproc.h>
#include <linux/sizes.h>

#include "aspeed_ast2600_ssp_elf.h"

static int ast2600_ssp_sanity_check(struct rproc *rproc, const struct firmware *fw)
{
	return ast2600_ssp_validate_elf(fw->data, fw->size);
}

static int ast2600_ssp_prepare(struct rproc *rproc)
{
	/*
	 * SCU reset readback and the reset event log do not establish that
	 * outstanding SSP DDR transactions have drained or been canceled.
	 */
	dev_err(&rproc->dev, "SSP DDR quiescence is unverified\n");
	return -EOPNOTSUPP;
}

static int ast2600_ssp_load(struct rproc *rproc, const struct firmware *fw)
{
	return -EOPNOTSUPP;
}

static int ast2600_ssp_start(struct rproc *rproc)
{
	return -EOPNOTSUPP;
}

static const struct rproc_ops ast2600_ssp_ops = {
	.prepare = ast2600_ssp_prepare,
	.sanity_check = ast2600_ssp_sanity_check,
	/* An explicit load op keeps the core from installing default ELF ops. */
	.load = ast2600_ssp_load,
	.start = ast2600_ssp_start,
};

static int ast2600_ssp_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct resource memory;
	struct rproc *rproc;
	int ret;

	struct device_node *region __free(device_node) =
		of_parse_phandle(dev->of_node, "memory-region", 0);
	if (!region || !of_property_read_bool(region, "no-map") ||
	    of_property_read_bool(region, "reusable"))
		return dev_err_probe(dev, -EINVAL, "expected a dedicated no-map memory-region\n");

	ret = of_reserved_mem_region_to_resource(dev->of_node, 0, &memory);
	if (ret)
		return dev_err_probe(dev, ret, "could not resolve SSP memory reservation\n");

	/*
	 * SCUA04 encodes the DDR base in 1 MiB units. Use the SDK's lab
	 * window size and ensure its one-past-end limit fits in 32 bits.
	 */
	if (!IS_ALIGNED(memory.start, SZ_1M) ||
	    resource_size(&memory) != SZ_32M || memory.end >= U32_MAX)
		return dev_err_probe(dev, -EINVAL, "invalid SSP DDR window\n");

	rproc = devm_rproc_alloc(dev, dev_name(dev), &ast2600_ssp_ops,
				 "ast2600-ssp-counter.elf", 0);
	if (!rproc)
		return -ENOMEM;

	rproc->auto_boot = false;

	return devm_rproc_add(dev, rproc);
}

static const struct of_device_id ast2600_ssp_of_match[] = {
	{ .compatible = "aspeed,ast2600-ssp" },
	{}
};
MODULE_DEVICE_TABLE(of, ast2600_ssp_of_match);

static struct platform_driver ast2600_ssp_driver = {
	.probe = ast2600_ssp_probe,
	.driver = {
		.name = "ast2600-ssp-remoteproc",
		.of_match_table = ast2600_ssp_of_match,
	},
};
module_platform_driver(ast2600_ssp_driver);

MODULE_DESCRIPTION("ASPEED AST2600 SSP remoteproc bring-up driver");
MODULE_LICENSE("GPL");
