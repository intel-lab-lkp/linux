// SPDX-License-Identifier: GPL-2.0
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/mfd/core.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

static const struct mfd_cell ep93xx_cells[] = {
	{ .name = "ep93xx-fb", },
	{ .name = "ep93xx-bl", },
};

static const struct regmap_config ep93xx_mfd_regmap_config = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = 4,
	.max_register = 0x400,
};

static int ep93xx_mfd_probe(struct platform_device *pdev)
{
	struct regmap_config const regmap_config = ep93xx_mfd_regmap_config;
	struct resource *mem_res;
	void __iomem *base;
	struct regmap *regmap;

	/* Get the MMIO resource from the platform device */
	mem_res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!mem_res)
		return -ENXIO;

	/* Reserve the MMIO resource */
	if (!devm_request_mem_region(&pdev->dev, mem_res->start,
				     resource_size(mem_res),
				     dev_name(&pdev->dev)))
		return -EBUSY;

	/* Map the MMIO resource into kernel virtual address space */
	base = devm_ioremap(&pdev->dev, mem_res->start,
			    resource_size(mem_res));
	if (!base)
		return -ENOMEM;

	/* Initialize regmap using the MMIO base address */
	regmap = devm_regmap_init_mmio(&pdev->dev, base,
				       &regmap_config);
	if (IS_ERR(regmap))
		return PTR_ERR(regmap);

	/* Spawn BOTH "ep93xx-fb" and "ep93xx-bl" platform_devices */
	return devm_mfd_add_devices(&pdev->dev, PLATFORM_DEVID_AUTO,
				    ep93xx_cells, ARRAY_SIZE(ep93xx_cells),
				    NULL, 0, NULL);
}

static struct platform_driver ep93xx_mfd = {
	.driver = {
		.name = "ep93xx_mfd",
	},
	.probe = ep93xx_mfd_probe,
};
module_platform_driver(ep93xx_mfd);

MODULE_AUTHOR("VikashKV");
MODULE_DESCRIPTION("Parent MFD driver for shared framebuffer and backlight");
MODULE_LICENSE("GPL");
