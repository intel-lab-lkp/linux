// SPDX-License-Identifier: GPL-2.0-only
/*
 * SpacemiT K3 read-only eFuse driver
 *
 * Copyright (c) 2026 Spacemit Co. Ltd.
 */

#include <linux/array_size.h>
#include <linux/clk.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/nvmem-provider.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#define K3_EFUSE_REG_SIZE		0x400
#define K3_EFUSE_BANK_SIZE		0x20
#define K3_EFUSE_BANK0_OFFSET	0x104
#define K3_EFUSE_BANK7_OFFSET	0x190

static const unsigned int k3_efuse_bank_offsets[] = {
	K3_EFUSE_BANK0_OFFSET,
	K3_EFUSE_BANK7_OFFSET,
};

static const struct nvmem_keepout k3_efuse_keepouts[] = {
	{
		.start = 0,
		.end = K3_EFUSE_BANK0_OFFSET,
	}, {
		.start = K3_EFUSE_BANK0_OFFSET + K3_EFUSE_BANK_SIZE,
		.end = K3_EFUSE_BANK7_OFFSET,
	}, {
		.start = K3_EFUSE_BANK7_OFFSET + K3_EFUSE_BANK_SIZE,
		.end = K3_EFUSE_REG_SIZE,
	},
};

struct k3_efuse {
	u8 data[ARRAY_SIZE(k3_efuse_bank_offsets)][K3_EFUSE_BANK_SIZE];
};

static int k3_efuse_read(void *context, unsigned int offset, void *val,
			 size_t bytes)
{
	struct k3_efuse *efuse = context;
	unsigned int bank, index;

	for (bank = 0; bank < ARRAY_SIZE(k3_efuse_bank_offsets); bank++) {
		if (offset < k3_efuse_bank_offsets[bank])
			continue;

		index = offset - k3_efuse_bank_offsets[bank];
		if (index >= K3_EFUSE_BANK_SIZE || bytes > K3_EFUSE_BANK_SIZE - index)
			continue;

		memcpy(val, efuse->data[bank] + index, bytes);
		return 0;
	}

	return -EINVAL;
}

static int k3_efuse_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct nvmem_config config = {
		.dev = dev,
		.name = dev_name(dev),
		.id = NVMEM_DEVID_NONE,
		.owner = THIS_MODULE,
		.type = NVMEM_TYPE_OTP,
		.read_only = true,
		.root_only = true,
		.reg_read = k3_efuse_read,
		.word_size = 1,
		.stride = 1,
		.size = K3_EFUSE_REG_SIZE,
		.keepout = k3_efuse_keepouts,
		.nkeepout = ARRAY_SIZE(k3_efuse_keepouts),
	};
	struct reset_control *reset;
	struct nvmem_device *nvmem;
	struct k3_efuse *efuse;
	struct resource *res;
	void __iomem *base;
	struct clk *clk;
	unsigned int bank, i;

	base = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
	if (IS_ERR(base))
		return PTR_ERR(base);

	if (resource_size(res) != K3_EFUSE_REG_SIZE ||
	    res->start % sizeof(u32))
		return dev_err_probe(dev, -EINVAL, "Invalid register window\n");

	efuse = devm_kzalloc(dev, sizeof(*efuse), GFP_KERNEL);
	if (!efuse)
		return -ENOMEM;

	clk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "Failed to enable clock\n");

	reset = devm_reset_control_get_shared_deasserted(dev, NULL);
	if (IS_ERR(reset))
		return dev_err_probe(dev, PTR_ERR(reset), "Failed to deassert reset\n");

	for (bank = 0; bank < ARRAY_SIZE(k3_efuse_bank_offsets); bank++) {
		for (i = 0; i < K3_EFUSE_BANK_SIZE; i += sizeof(u32)) {
			u32 val = readl(base + k3_efuse_bank_offsets[bank] + i);

			put_unaligned_le32(val, efuse->data[bank] + i);
		}
	}

	config.priv = efuse;

	nvmem = devm_nvmem_register(dev, &config);
	if (IS_ERR(nvmem))
		return dev_err_probe(dev, PTR_ERR(nvmem), "Failed to register NVMEM\n");

	return 0;
}

static const struct of_device_id k3_efuse_of_match[] = {
	{ .compatible = "spacemit,k3-efuse" },
	{ }
};
MODULE_DEVICE_TABLE(of, k3_efuse_of_match);

static struct platform_driver k3_efuse_driver = {
	.probe = k3_efuse_probe,
	.driver = {
		.name = "spacemit-k3-efuse",
		.of_match_table = k3_efuse_of_match,
	},
};
module_platform_driver(k3_efuse_driver);

MODULE_AUTHOR("Jiayu Du <duge1256@gmail.com>");
MODULE_DESCRIPTION("SpacemiT K3 read-only eFuse driver");
MODULE_LICENSE("GPL");
