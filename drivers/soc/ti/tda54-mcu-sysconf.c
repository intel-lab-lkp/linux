// SPDX-License-Identifier: GPL-2.0
/*
 * TDA54 SCM Configuration syscon driver
 *
 * Copyright (C) 2026 Texas Instruments Incorporated - https://www.ti.com/
 */
#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/soc/ti/k3-socinfo.h>
#include <linux/types.h>

#define TDA54_JTAG_ID_REG_OFFSET		0x14

#define TDA54_SCM_CONF_LOCK_KICK0_UNLOCK_VAL	0x68EF3490
#define TDA54_SCM_CONF_LOCK_KICK1_UNLOCK_VAL	0xD172BC5A

/*
 * Claim registers start at 0x3100. Claim register i holds the claim bit
 * for each of the 32 registers in the (i * TDA54_SCM_CONF_CLAIM_BLOCK_SIZE)
 * .. (i * TDA54_SCM_CONF_CLAIM_BLOCK_SIZE + 0x7c) block, one bit per
 * register, i.e. bit b of claim register i corresponds to the register at
 * offset i * TDA54_SCM_CONF_CLAIM_BLOCK_SIZE + b * 4.
 */
#define TDA54_SCM_CONF_CLAIM_REG_STRIDE		0x4
#define TDA54_SCM_CONF_CLAIM_REGS_PER_WORD	32
#define TDA54_SCM_CONF_CLAIM_BLOCK_SIZE		\
	(TDA54_SCM_CONF_CLAIM_REGS_PER_WORD * 0x4)
/* CLAIM0..CLAIM51 / CLAIM_STAT0..CLAIM_STAT51 cover offsets 0 .. 0x19fc */
#define TDA54_SCM_CONF_NUM_CLAIM_REGS		52

/* Per-SoC register offset data (platform data) */
struct tda54_scm_conf_data {
	u32 lock_offset;
	u32 claim_offset;
	u32 claim_status_offset;
};

static const struct tda54_scm_conf_data tda54_scm_conf_data = {
	.lock_offset		= 0x3008,
	.claim_offset		= 0x3100,
	.claim_status_offset	= 0x3300,
};

struct tda54_scm_conf {
	void __iomem *base;
	bool unclaimed_write_access;
	const struct tda54_scm_conf_data *pdata;
};

/*
 * Make @reg writable through this proxy.
 *
 * The proxy 0 window is the default access proxy for all unclaimed registers.
 * Its claim bits are tied low, so it cannot claim anything and needs no claim
 * to write; it can write @reg unless another proxy has claimed it, which is
 * reported by the claim status.
 *
 * Any other proxy window has to claim @reg first. Registers claimed by a
 * proxy can no longer be written through any other proxy's address, until that
 * proxy releases the claim. The claim status is set once any proxy owns @reg, so
 * read the claim register back to check that the claim is held by this proxy.
 */
static int tda54_scm_conf_claim(struct tda54_scm_conf *scm, unsigned int reg)
{
	unsigned int block = reg / TDA54_SCM_CONF_CLAIM_BLOCK_SIZE;
	unsigned int bit = (reg % TDA54_SCM_CONF_CLAIM_BLOCK_SIZE) /
			   TDA54_SCM_CONF_CLAIM_REG_STRIDE;
	unsigned int claim_reg = scm->pdata->claim_offset +
				 block * TDA54_SCM_CONF_CLAIM_REG_STRIDE;
	unsigned int status_reg = scm->pdata->claim_status_offset +
				  block * TDA54_SCM_CONF_CLAIM_REG_STRIDE;
	u32 val;

	/* Registers above the claimable block (kick, irq, claim regs) have no claim bit */
	if (block >= TDA54_SCM_CONF_NUM_CLAIM_REGS)
		return 0;

	if (scm->unclaimed_write_access) {
		if (readl(scm->base + status_reg) & BIT(bit))
			return -EBUSY;

		return 0;
	}

	val = readl(scm->base + claim_reg);
	val |= BIT(bit);
	writel(val, scm->base + claim_reg);

	if (!(readl(scm->base + claim_reg) & BIT(bit)))
		return -EBUSY;

	return 0;
}

static int tda54_scm_conf_reg_read(void *context, unsigned int reg,
				   unsigned int *val)
{
	struct tda54_scm_conf *scm = context;

	*val = readl(scm->base + reg);

	return 0;
}

static int tda54_scm_conf_reg_write(void *context, unsigned int reg,
				    unsigned int val)
{
	struct tda54_scm_conf *scm = context;
	int ret;

	ret = tda54_scm_conf_claim(scm, reg);
	if (ret)
		return ret;

	writel(val, scm->base + reg);

	return 0;
}

static const struct regmap_config tda54_scm_conf_regmap_cfg = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = 4,
	.max_register = 0x3ffc,
	.fast_io = true,
	.reg_read = tda54_scm_conf_reg_read,
	.reg_write = tda54_scm_conf_reg_write,
};

static int tda54_scm_conf_register_socinfo(struct device *dev,
					   struct regmap *regmap)
{
	u32 jtag_id;
	int ret;

	ret = regmap_read(regmap, TDA54_JTAG_ID_REG_OFFSET, &jtag_id);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read JTAG ID\n");

	return devm_k3_socinfo_register(dev, jtag_id);
}

static int tda54_scm_conf_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct tda54_scm_conf *scm;
	struct regmap *regmap;
	int ret;

	scm = devm_kzalloc(dev, sizeof(*scm), GFP_KERNEL);
	if (!scm)
		return -ENOMEM;

	scm->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(scm->base))
		return PTR_ERR(scm->base);

	scm->unclaimed_write_access =
		of_property_read_bool(dev->of_node, "ti,unclaimed-write-access");

	/* Get register offsets from driver data (matched by compatible) */
	scm->pdata = of_device_get_match_data(dev);

	regmap = devm_regmap_init(dev, NULL, scm, &tda54_scm_conf_regmap_cfg);
	if (IS_ERR(regmap))
		return PTR_ERR(regmap);

	writel(TDA54_SCM_CONF_LOCK_KICK0_UNLOCK_VAL, scm->base + scm->pdata->lock_offset);
	writel(TDA54_SCM_CONF_LOCK_KICK1_UNLOCK_VAL, scm->base + scm->pdata->lock_offset + 4);

	/*
	 * There is no way to unregister a syscon regmap, so publish it only
	 * once nothing else in probe can fail.
	 */
	ret = of_syscon_register_regmap(dev->of_node, regmap);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register syscon regmap\n");

	/*
	 * SoC identification is informational, so a failure here must not fail
	 * the probe. It is registered last and released through devres.
	 */
	ret = tda54_scm_conf_register_socinfo(dev, regmap);
	if (ret)
		dev_warn(dev, "SoC info not registered: %d\n", ret);

	return 0;
}

static const struct of_device_id tda54_scm_conf_of_match[] = {
	{ .compatible = "ti,tda54-mcu-scm-conf", .data = &tda54_scm_conf_data },
	{ /* sentinel */ },
};
MODULE_DEVICE_TABLE(of, tda54_scm_conf_of_match);

static struct platform_driver tda54_scm_conf_driver = {
	.probe = tda54_scm_conf_probe,
	.driver = {
		.name = "k3-tda54-scm-conf",
		.of_match_table = tda54_scm_conf_of_match,
		.suppress_bind_attrs = true,
	},
};

module_platform_driver(tda54_scm_conf_driver);

MODULE_AUTHOR("Moteen Shah <m-shah@ti.com>");
MODULE_DESCRIPTION("TDA54 SCM Configuration syscon driver");
MODULE_LICENSE("GPL");
