// SPDX-License-Identifier: GPL-2.0

#include <linux/bitfield.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>

#define SWIP_CORE_VERSION_OFFSET		0x0000
#define SWIP_CORE_VERSION_VERSION_MASK		GENMASK(31, 24)
#define SWIP_CORE_VERSION_SUBVERSION_MASK	GENMASK(23, 16)
#define SWIP_CORE_VERSION_REVISION_MASK		GENMASK(15, 0)
#define SWIP_MIN_CORE_VERSION			0x24
#define SWIP_MIN_CORE_SUBVERSION		0x01

static int swip_check_version(struct device *dev, void __iomem *base)
{
	u8 subversion;
	u16 revision;
	u8 version;
	u32 regval;

	regval = readl(base + SWIP_CORE_VERSION_OFFSET);
	version = FIELD_GET(SWIP_CORE_VERSION_VERSION_MASK, regval);
	subversion = FIELD_GET(SWIP_CORE_VERSION_SUBVERSION_MASK, regval);
	revision = FIELD_GET(SWIP_CORE_VERSION_REVISION_MASK, regval);
	if (version < SWIP_MIN_CORE_VERSION ||
	    (version == SWIP_MIN_CORE_VERSION &&
	     subversion < SWIP_MIN_CORE_SUBVERSION))
		return dev_err_probe(dev, -ENODEV,
				     "unsupported core version %02x.%02x.%04x\n",
				     version, subversion, revision);

	dev_info(dev, "SoC-e IP core version %02x.%02x.%04x detected\n",
		 version, subversion, revision);

	return 0;
}

static int swip_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct resource *res;
	void __iomem *base;
	int ret;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || resource_size(res) < sizeof(u32))
		return -EINVAL;
	base = devm_ioremap(dev, res->start, sizeof(u32));
	if (!base)
		return -ENOMEM;
	ret = swip_check_version(dev, base);
	if (ret)
		return ret;

	return devm_of_platform_populate(dev);
}

static const struct of_device_id swip_of_match[] = {
	{ .compatible = "soce,swip" },
	{ }
};
MODULE_DEVICE_TABLE(of, swip_of_match);

static struct platform_driver swip_driver = {
	.probe = swip_probe,
	.driver = {
		.name = "soce-swip",
		.of_match_table = swip_of_match,
	},
};
module_platform_driver(swip_driver);

MODULE_DESCRIPTION("SoC-e multifunction switch IP device driver");
MODULE_LICENSE("GPL");
