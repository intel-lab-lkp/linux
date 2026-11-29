// SPDX-License-Identifier: GPL-2.0-only
/*
 * SpacemiT K3 read-only eFuse driver
 *
 * Copyright (c) 2026 Spacemit Co. Ltd.
 */

#include <linux/array_size.h>
#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/nvmem-provider.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include <linux/slab.h>
#include <linux/string.h>

#include <asm/byteorder.h>

#define K3_EFUSE_NR_BANKS		16
#define K3_EFUSE_BANK_SIZE		0x20
#define K3_EFUSE_NVMEM_SIZE		(K3_EFUSE_NR_BANKS * K3_EFUSE_BANK_SIZE)
#define K3_EFUSE_BANK7_OFFSET		(7 * K3_EFUSE_BANK_SIZE)
#define K3_EFUSE_CONFIG			0x004
#define K3_EFUSE_SOFTWARE_RESET		BIT(22)
#define K3_EFUSE_BANK0_REG		0x104
#define K3_EFUSE_STATUS			0x184
#define K3_EFUSE_READY			BIT(1)
#define K3_EFUSE_BANK7_REG		0x190
#define K3_EFUSE_RELOAD_PULSE_US	1
#define K3_EFUSE_POLL_INTERVAL_US	1
#define K3_EFUSE_POLL_TIMEOUT_US	10000

static const struct {
	unsigned int reg;
	unsigned int offset;
} k3_efuse_banks[] = {
	{
		.reg = K3_EFUSE_BANK0_REG,
		.offset = 0,
	}, {
		.reg = K3_EFUSE_BANK7_REG,
		.offset = K3_EFUSE_BANK7_OFFSET,
	},
};

/* Only expose banks 0 and 7. Banks 1 and 2 contain the root key and SSK. */
static const struct nvmem_keepout k3_efuse_keepouts[] = {
	{
		.start = K3_EFUSE_BANK_SIZE,
		.end = K3_EFUSE_BANK7_OFFSET,
	}, {
		.start = K3_EFUSE_BANK7_OFFSET + K3_EFUSE_BANK_SIZE,
		.end = K3_EFUSE_NVMEM_SIZE,
	},
};

struct k3_efuse {
	__le32 data[ARRAY_SIZE(k3_efuse_banks)][K3_EFUSE_BANK_SIZE / sizeof(u32)];
};

static int k3_efuse_read(void *context, unsigned int offset, void *val,
			 size_t bytes)
{
	struct k3_efuse *efuse = context;
	unsigned int bank, index;

	for (bank = 0; bank < ARRAY_SIZE(k3_efuse_banks); bank++) {
		if (offset < k3_efuse_banks[bank].offset)
			continue;

		index = offset - k3_efuse_banks[bank].offset;
		if (index >= K3_EFUSE_BANK_SIZE ||
		    bytes > K3_EFUSE_BANK_SIZE - index)
			continue;

		memcpy(val, (u8 *)efuse->data[bank] + index, bytes);
		return 0;
	}

	return -EINVAL;
}

static int k3_efuse_reload_shadows(void __iomem *base)
{
	u32 val;

	val = readl(base + K3_EFUSE_CONFIG);
	writel(val | K3_EFUSE_SOFTWARE_RESET, base + K3_EFUSE_CONFIG);
	readl(base + K3_EFUSE_CONFIG);
	udelay(K3_EFUSE_RELOAD_PULSE_US);
	val = readl(base + K3_EFUSE_CONFIG);
	writel(val & ~K3_EFUSE_SOFTWARE_RESET, base + K3_EFUSE_CONFIG);

	return readl_poll_timeout(base + K3_EFUSE_STATUS, val,
				  val & K3_EFUSE_READY,
				  K3_EFUSE_POLL_INTERVAL_US,
				  K3_EFUSE_POLL_TIMEOUT_US);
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
		.size = K3_EFUSE_NVMEM_SIZE,
		.keepout = k3_efuse_keepouts,
		.nkeepout = ARRAY_SIZE(k3_efuse_keepouts),
	};
	struct reset_control *reset;
	struct nvmem_device *nvmem;
	struct k3_efuse *efuse;
	void __iomem *base;
	struct clk *clk;
	unsigned int bank, i;
	int ret;

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	efuse = devm_kzalloc(dev, sizeof(*efuse), GFP_KERNEL);
	if (!efuse)
		return -ENOMEM;

	clk = devm_clk_get(dev, NULL);
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk),
				     "Failed to get clock\n");

	ret = clk_prepare_enable(clk);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to enable clock\n");

	reset = devm_reset_control_get_exclusive_deasserted(dev, NULL);
	if (IS_ERR(reset)) {
		ret = dev_err_probe(dev, PTR_ERR(reset),
				    "Failed to get and deassert reset\n");
		goto disable_clk;
	}

	ret = k3_efuse_reload_shadows(base);
	if (ret) {
		dev_err_probe(dev, ret, "Timed out waiting for shadow reload\n");
		goto disable_clk;
	}

	for (bank = 0; bank < ARRAY_SIZE(k3_efuse_banks); bank++) {
		for (i = 0; i < ARRAY_SIZE(efuse->data[bank]); i++) {
			u32 val = readl(base + k3_efuse_banks[bank].reg +
					i * sizeof(u32));

			efuse->data[bank][i] = cpu_to_le32(val);
		}
	}

	clk_disable_unprepare(clk);

	config.priv = efuse;

	nvmem = devm_nvmem_register(dev, &config);
	if (IS_ERR(nvmem))
		return dev_err_probe(dev, PTR_ERR(nvmem),
				     "Failed to register NVMEM\n");

	return 0;

disable_clk:
	clk_disable_unprepare(clk);
	return ret;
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
