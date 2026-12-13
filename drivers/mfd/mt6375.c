// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek MT6375 SubPMIC: charger, Type-C port controller, ADC, fuel gauge
 *
 * The chip answers on several I2C addresses, one per register bank. Register
 * addresses are 16 bit: the high byte selects the bank (I2C client), the low
 * byte is the register in that bank. Bank 0xf2 is the second (16 bit
 * addressed) page of the Type-C controller.
 */

#include <linux/array_size.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/dev_printk.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/mfd/core.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/regmap.h>
#include <linux/types.h>

#define MT6375_REG_DEV_INFO	0x100
#define MT6375_VENID_MASK	GENMASK(7, 4)
#define MT6375_VENID		0x7
#define MT6375_REG_CHG_IRQ0	0x1d0
#define MT6375_REG_CHG_MSK0	0x1f0
#define MT6375_NUM_IRQ_REGS	16
#define MT6375_BANK_TCPC_RT2	0xf2
#define MT6375_REG_MAX		0xf2ff

enum {
	MT6375_BANK_TCPC,
	MT6375_BANK_PMU,
	MT6375_BANK_BM,
	MT6375_BANK_HK1,
	MT6375_BANK_HK2,
	MT6375_BANK_TM,
	MT6375_NUM_BANKS
};

static const u8 mt6375_bank_addr[MT6375_NUM_BANKS] = {
	[MT6375_BANK_TCPC] = 0x4e,
	[MT6375_BANK_PMU]  = 0x34,
	[MT6375_BANK_BM]   = 0x1a,
	[MT6375_BANK_HK1]  = 0x4a,
	[MT6375_BANK_HK2]  = 0x64,
	[MT6375_BANK_TM]   = 0x3f,
};

struct mt6375_ddata {
	struct i2c_client *i2c[MT6375_NUM_BANKS];
	struct regmap_irq_chip_data *irq_data;
};

static struct i2c_client *mt6375_bank_client(struct mt6375_ddata *ddata, u8 bank)
{
	if (bank == MT6375_BANK_TCPC_RT2)
		return ddata->i2c[MT6375_BANK_TCPC];
	if (bank >= MT6375_NUM_BANKS)
		return NULL;
	return ddata->i2c[bank];
}

static int mt6375_regmap_read(void *context, const void *reg_buf, size_t reg_size,
			      void *val_buf, size_t val_size)
{
	struct mt6375_ddata *ddata = context;
	struct i2c_client *client;
	const u8 *reg = reg_buf;
	struct i2c_msg msgs[2];
	int ret;

	client = mt6375_bank_client(ddata, reg[0]);
	if (!client)
		return -EINVAL;

	if (reg[0] != MT6375_BANK_TCPC_RT2) {
		ret = i2c_smbus_read_i2c_block_data(client, reg[1], val_size, val_buf);
		if (ret < 0)
			return ret;
		if (ret != val_size)
			return -EIO;
		return 0;
	}

	/* The second Type-C page takes the full 16 bit address */
	msgs[0].addr = client->addr;
	msgs[0].flags = 0;
	msgs[0].len = 2;
	msgs[0].buf = (u8 *)reg;
	msgs[1].addr = client->addr;
	msgs[1].flags = I2C_M_RD;
	msgs[1].len = val_size;
	msgs[1].buf = val_buf;

	ret = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret < 0)
		return ret;
	if (ret != ARRAY_SIZE(msgs))
		return -EIO;
	return 0;
}

static int mt6375_regmap_write(void *context, const void *data, size_t count)
{
	struct mt6375_ddata *ddata = context;
	struct i2c_client *client;
	const u8 *buf = data;
	int ret;

	client = mt6375_bank_client(ddata, buf[0]);
	if (!client)
		return -EINVAL;

	if (buf[0] == MT6375_BANK_TCPC_RT2) {
		ret = i2c_master_send(client, data, count);
		if (ret < 0)
			return ret;
		if (ret != count)
			return -EIO;
		return 0;
	}

	return i2c_smbus_write_i2c_block_data(client, buf[1], count - 2, buf + 2);
}

static const struct regmap_bus mt6375_regmap_bus = {
	.read = mt6375_regmap_read,
	.write = mt6375_regmap_write,
};

/*
 * No register cache: most registers the function drivers use are status, data
 * or interrupt registers (Type-C alerts, ADC results, gauge counters), and the
 * few control ones are rarely written.
 */
static const struct regmap_config mt6375_regmap_config = {
	.reg_bits = 16,
	.val_bits = 8,
	.reg_format_endian = REGMAP_ENDIAN_BIG,
	.max_register = MT6375_REG_MAX,
};

#define MT6375_IRQ(_n)	REGMAP_IRQ_REG_LINE(_n, 8)

/* hwirq = 8 * (register - 0x1d0) + bit */
static const struct regmap_irq mt6375_irqs[MT6375_NUM_IRQ_REGS * 8] = {
	MT6375_IRQ(0),   /* fl_pwr_rdy */
	MT6375_IRQ(1),   /* fl_detach */
	MT6375_IRQ(2),   /* fl_rechg */
	MT6375_IRQ(3),   /* fl_chg_done */
	MT6375_IRQ(4),   /* fl_bk_chg */
	MT6375_IRQ(5),   /* fl_ieoc */
	MT6375_IRQ(6),   /* fl_chg_rdy */
	MT6375_IRQ(7),   /* fl_vbus_gd */
	MT6375_IRQ(8),   /* fl_vbus_ov */
	MT6375_IRQ(9),   /* fl_chg_batov */
	MT6375_IRQ(10),  /* fl_chg_sysov */
	MT6375_IRQ(11),  /* fl_chg_tout */
	MT6375_IRQ(12),  /* fl_chg_busuv */
	MT6375_IRQ(13),  /* fl_chg_threg */
	MT6375_IRQ(14),  /* fl_chg_aicr */
	MT6375_IRQ(15),  /* fl_chg_mivr */
	MT6375_IRQ(16),  /* fl_sys_short */
	MT6375_IRQ(17),  /* fl_sys_min */
	MT6375_IRQ(18),  /* fl_aicc_done */
	MT6375_IRQ(19),  /* fl_pe_done */
	MT6375_IRQ(21),  /* pp_pgb_evt */
	MT6375_IRQ(22),  /* ft_dig_thr */
	MT6375_IRQ(23),  /* fl_wdt */
	MT6375_IRQ(24),  /* fl_otg_fault */
	MT6375_IRQ(25),  /* fl_otg_bat_lbp */
	MT6375_IRQ(26),  /* fl_otg_cc */
	MT6375_IRQ(27),  /* fl_batpro_done */
	MT6375_IRQ(29),  /* fl_dcd_done */
	MT6375_IRQ(30),  /* fl_bc12_hvdcp */
	MT6375_IRQ(31),  /* fl_bc12_dn */
	MT6375_IRQ(32),  /* int_chrdet_uv */
	MT6375_IRQ(33),  /* int_chrdet_ov */
	MT6375_IRQ(34),  /* int_chrdet_ext */
	MT6375_IRQ(43),  /* adc_vbat_mon_ov */
	MT6375_IRQ(44),  /* adc_donei */
	MT6375_IRQ(64),  /* otp0 */
	MT6375_IRQ(65),  /* otp1 */
	MT6375_IRQ(67),  /* qonb_rst */
	MT6375_IRQ(68),  /* mrstb */
	MT6375_IRQ(70),  /* vddaov */
	MT6375_IRQ(104), /* gm30 (fuel gauge) */
	MT6375_IRQ(112), /* usbid */
	MT6375_IRQ(120), /* pd (Type-C controller) */
};

static const struct regmap_irq_chip mt6375_irq_chip = {
	.name = "mt6375-irqs",
	.status_base = MT6375_REG_CHG_IRQ0,
	.ack_base = MT6375_REG_CHG_IRQ0,
	.mask_base = MT6375_REG_CHG_MSK0,
	.num_regs = MT6375_NUM_IRQ_REGS,
	.irqs = mt6375_irqs,
	.num_irqs = MT6375_NUM_IRQ_REGS * 8,
	/* The status bits are write-1-to-clear */
	.init_ack_masked = true,
};

static const struct mfd_cell mt6375_devices[] = {
	MFD_CELL_OF("mt6375-adc", NULL, NULL, 0, 0, "mediatek,mt6375-adc"),
	MFD_CELL_OF("mt6375-charger", NULL, NULL, 0, 0, "mediatek,mt6375-charger"),
	MFD_CELL_OF("mt6375-tcpc", NULL, NULL, 0, 0, "mediatek,mt6375-tcpc"),
	MFD_CELL_OF("mt6375-gauge", NULL, NULL, 0, 0, "mediatek,mt6375-gauge"),
};

static int mt6375_probe(struct i2c_client *i2c)
{
	struct device *dev = &i2c->dev;
	struct mt6375_ddata *ddata;
	struct regmap *regmap;
	unsigned int devinfo;
	int i, ret;

	ddata = devm_kzalloc(dev, sizeof(*ddata), GFP_KERNEL);
	if (!ddata)
		return -ENOMEM;

	for (i = 0; i < MT6375_NUM_BANKS; i++) {
		if (i == MT6375_BANK_PMU) {
			ddata->i2c[i] = i2c;
			continue;
		}
		ddata->i2c[i] = devm_i2c_new_dummy_device(dev, i2c->adapter,
							  mt6375_bank_addr[i]);
		if (IS_ERR(ddata->i2c[i]))
			return dev_err_probe(dev, PTR_ERR(ddata->i2c[i]),
					     "Failed to add I2C client 0x%02x\n",
					     mt6375_bank_addr[i]);
	}

	regmap = devm_regmap_init(dev, &mt6375_regmap_bus, ddata,
				  &mt6375_regmap_config);
	if (IS_ERR(regmap))
		return dev_err_probe(dev, PTR_ERR(regmap), "Failed to init regmap\n");

	ret = regmap_read(regmap, MT6375_REG_DEV_INFO, &devinfo);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to read device info\n");
	if (FIELD_GET(MT6375_VENID_MASK, devinfo) != MT6375_VENID)
		return dev_err_probe(dev, -ENODEV, "Unknown device 0x%02x\n", devinfo);

	dev_info(dev, "MT6375 rev %u\n", devinfo & 0xf);

	ret = devm_regmap_add_irq_chip(dev, regmap, i2c->irq, IRQF_ONESHOT, 0,
				       &mt6375_irq_chip, &ddata->irq_data);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to add IRQ chip\n");

	return devm_mfd_add_devices(dev, PLATFORM_DEVID_AUTO, mt6375_devices,
				    ARRAY_SIZE(mt6375_devices), NULL, 0,
				    regmap_irq_get_domain(ddata->irq_data));
}

static const struct of_device_id mt6375_of_match[] = {
	{ .compatible = "mediatek,mt6375" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6375_of_match);

static struct i2c_driver mt6375_driver = {
	.driver = {
		.name = "mt6375",
		.of_match_table = mt6375_of_match,
	},
	.probe = mt6375_probe,
};
module_i2c_driver(mt6375_driver);

MODULE_DESCRIPTION("MediaTek MT6375 SubPMIC driver");
MODULE_LICENSE("GPL");
