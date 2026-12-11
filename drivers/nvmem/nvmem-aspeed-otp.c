// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) ASPEED Technology Inc.
 *
 * ASPEED AST2600 OTP Controller driver
 */

#include <linux/bitfield.h>
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/nvmem-provider.h>
#include <linux/platform_device.h>
#include <linux/unaligned.h>

#define AST2600_OTP_PROTECT_KEY		0x00
#define  AST2600_OTP_UNLOCK_KEY		0x349fe38a
#define AST2600_OTP_CMD			0x04
#define  AST2600_OTP_CMD_READ		0x23b1e361
#define  AST2600_OTP_CMD_WRITE_MODE	0x23b1e362
#define AST2600_OTP_ADDR			0x10
#define AST2600_OTP_STATUS		0x14
#define  AST2600_OTP_STATUS_DONE		GENMASK(2, 1)
#define AST2600_OTP_COMPARE_1		0x20
#define AST2600_OTP_COMPARE_2		0x24
#define AST2600_OTP_EXTRA_READ_PROTECT	0x54
#define  AST2600_OTP_EXTRA_READ_RANGE	GENMASK(5, 0)

/* OTP macro addresses selected through AST2600_OTP_ADDR, not MMIO offsets. */
#define AST2600_OTP_CONF0_ADDR		0x800
#define  AST2600_OTP_CONF0_SEC_SIZE	GENMASK(21, 16)
#define AST2600_OTP_MR			0x1000
#define AST2600_OTP_MRA			0x3000
#define AST2600_OTP_MRB			0x5000

/* Normal reads take less than 1 us; allow a generous bounded wait. */
#define AST2600_OTP_TIMEOUT_US		100000
#define AST2600_OTP_DATA_WORDS		0x800
#define AST2600_OTP_SIZE			(AST2600_OTP_DATA_WORDS * sizeof(u32))
#define AST2600_OTP_SEC_SIZE_UNIT		(32 * sizeof(u32))

struct aspeed_otp {
	struct device *dev;
	void __iomem *base;
	/* Serialize the complete unlock, read and relock sequence. */
	struct mutex lock;
	struct nvmem_keepout secure_keepout;
	bool failed __guarded_by(&lock);
};

static int aspeed_otp_unlock(struct aspeed_otp *priv)
	__must_hold(&priv->lock)
{
	writel(AST2600_OTP_UNLOCK_KEY, priv->base + AST2600_OTP_PROTECT_KEY);
	if (readl(priv->base + AST2600_OTP_PROTECT_KEY) != 1)
		return -EIO;

	return 0;
}

static void aspeed_otp_lock(struct aspeed_otp *priv)
	__must_hold(&priv->lock)
{
	writel(0, priv->base + AST2600_OTP_PROTECT_KEY);
}

static int aspeed_otp_wait_complete(struct aspeed_otp *priv,
				    bool command_issued)
	__must_hold(&priv->lock)
{
	u32 status;
	int ret;

	/* ASPEED requires at least 1 us after issuing a command. */
	if (command_issued)
		udelay(1);

	ret = readl_poll_timeout(priv->base + AST2600_OTP_STATUS, status,
				 (status & AST2600_OTP_STATUS_DONE) ==
				 AST2600_OTP_STATUS_DONE,
				 1, AST2600_OTP_TIMEOUT_US);
	if (ret) {
		/* Relocking SEC00 does not abort an outstanding command. */
		priv->failed = true;
		dev_err(priv->dev,
			"OTP completion timed out (status=%#x); further reads blocked\n",
			status);
	}

	return ret;
}

static int aspeed_otp_init_read_mode(struct aspeed_otp *priv)
	__must_hold(&priv->lock)
{
	static const u32 mode_addresses[] = {
		AST2600_OTP_MRA, AST2600_OTP_MRB, AST2600_OTP_MR,
	};
	int i, ret;

	if (priv->failed)
		return -EIO;

	ret = aspeed_otp_wait_complete(priv, false);
	if (ret)
		return ret;

	/* Earlier firmware may leave the macro in program mode; restore read mode. */
	for (i = 0; i < ARRAY_SIZE(mode_addresses); i++) {
		writel(mode_addresses[i], priv->base + AST2600_OTP_ADDR);
		writel(0, priv->base + AST2600_OTP_COMPARE_1);
		writel(AST2600_OTP_CMD_WRITE_MODE, priv->base + AST2600_OTP_CMD);
		ret = aspeed_otp_wait_complete(priv, true);
		if (ret)
			return ret;
	}

	return 0;
}

static int aspeed_otp_read_pair(struct aspeed_otp *priv,
				unsigned int aligned_word, u32 data[2])
	__must_hold(&priv->lock)
{
	int ret;

	/* The hardware reads two words starting at an even word index. */
	if (aligned_word & 1)
		return -EINVAL;
	if (priv->failed)
		return -EIO;

	writel(aligned_word, priv->base + AST2600_OTP_ADDR);
	writel(AST2600_OTP_CMD_READ, priv->base + AST2600_OTP_CMD);

	ret = aspeed_otp_wait_complete(priv, true);
	if (ret)
		return ret;

	data[0] = readl(priv->base + AST2600_OTP_COMPARE_1);
	data[1] = readl(priv->base + AST2600_OTP_COMPARE_2);

	return 0;
}

static int aspeed_otp_init(struct aspeed_otp *priv)
{
	u32 secure_units, extra_read;
	u32 data[2];
	int ret;

	guard(mutex)(&priv->lock);

	if (priv->failed)
		return -EIO;

	ret = aspeed_otp_unlock(priv);
	if (ret)
		goto out_lock;

	ret = aspeed_otp_init_read_mode(priv);
	if (ret)
		goto out_lock;

	ret = aspeed_otp_read_pair(priv, AST2600_OTP_CONF0_ADDR, data);
	if (ret)
		goto out_lock;

	/* Snapshot firmware's read restrictions before registering NVMEM. */
	extra_read = readl(priv->base + AST2600_OTP_EXTRA_READ_PROTECT);
	secure_units = max_t(u32, FIELD_GET(AST2600_OTP_CONF0_SEC_SIZE, data[0]),
			     FIELD_GET(AST2600_OTP_EXTRA_READ_RANGE, extra_read));
	priv->secure_keepout.end = secure_units * AST2600_OTP_SEC_SIZE_UNIT;

out_lock:
	aspeed_otp_lock(priv);

	return ret;
}

static int aspeed_otp_read_data(struct aspeed_otp *priv, unsigned int offset,
				void *val, size_t bytes)
	__must_hold(&priv->lock)
{
	unsigned int word_index;
	u8 *buf = val;
	u32 data[2];
	int i, ret;

	if (priv->failed)
		return -EIO;

	if (offset % sizeof(u32) || bytes % sizeof(u32))
		return -EINVAL;

	if (offset >= AST2600_OTP_SIZE || bytes > AST2600_OTP_SIZE - offset)
		return -EINVAL;

	word_index = offset / sizeof(u32);

	ret = aspeed_otp_wait_complete(priv, false);
	if (ret)
		return ret;

	while (bytes) {
		ret = aspeed_otp_read_pair(priv, word_index & ~1U, data);
		if (ret)
			return ret;

		for (i = word_index & 1; i < ARRAY_SIZE(data) && bytes; i++) {
			put_unaligned_le32(data[i], buf);
			buf += sizeof(u32);
			bytes -= sizeof(u32);
			word_index++;
		}
	}

	return 0;
}

static int aspeed_otp_read(void *context, unsigned int offset,
			   void *val, size_t bytes)
{
	struct aspeed_otp *priv = context;
	int ret;

	if (!bytes)
		return 0;

	guard(mutex)(&priv->lock);

	if (priv->failed)
		return -EIO;

	ret = aspeed_otp_unlock(priv);
	if (!ret)
		ret = aspeed_otp_read_data(priv, offset, val, bytes);
	aspeed_otp_lock(priv);

	return ret;
}

static int aspeed_otp_probe(struct platform_device *pdev)
{
	struct nvmem_config config = {
		.name = "aspeed-otp",
		.id = NVMEM_DEVID_AUTO,
		.owner = THIS_MODULE,
		.type = NVMEM_TYPE_OTP,
		.read_only = true,
		.root_only = true,
		.word_size = sizeof(u32),
		.stride = sizeof(u32),
		.size = AST2600_OTP_SIZE,
		.reg_read = aspeed_otp_read,
	};
	struct aspeed_otp *priv;
	struct device *dev = &pdev->dev;
	int ret;

	priv = devm_kzalloc_obj(dev, *priv);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;
	priv->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(priv->base))
		return PTR_ERR(priv->base);

	ret = devm_mutex_init(dev, &priv->lock);
	if (ret)
		return ret;

	ret = aspeed_otp_init(priv);
	if (ret)
		return dev_err_probe(dev, ret,
				     "Failed to initialize OTP read mode and secure prefix\n");

	config.dev = dev;
	config.priv = priv;
	if (priv->secure_keepout.end) {
		config.keepout = &priv->secure_keepout;
		config.nkeepout = 1;
	}

	return PTR_ERR_OR_ZERO(devm_nvmem_register(dev, &config));
}

static const struct of_device_id aspeed_otp_of_match[] = {
	{ .compatible = "aspeed,ast2600-sbc" },
	{ }
};
MODULE_DEVICE_TABLE(of, aspeed_otp_of_match);

static struct platform_driver aspeed_otp_driver = {
	.probe = aspeed_otp_probe,
	.driver = {
		.name = "aspeed-otp",
		.of_match_table = aspeed_otp_of_match,
	},
};
module_platform_driver(aspeed_otp_driver);

MODULE_AUTHOR("Neal Liu <neal_liu@aspeedtech.com>");
MODULE_AUTHOR("Prasanth Kumar Padarthi <prasanth.padarthi10@gmail.com>");
MODULE_DESCRIPTION("ASPEED AST2600 read-only OTP NVMEM driver");
MODULE_LICENSE("GPL");
