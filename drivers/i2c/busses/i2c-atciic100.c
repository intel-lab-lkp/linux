// SPDX-License-Identifier: GPL-2.0-only
/*
 * Driver for Andes ATCIIC100 I2C controller, used in Andes AE350 platform and
 * QiLai SoC
 *
 * Copyright (C) 2026 Andes Technology Corporation.
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/math.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/string.h>
#include <linux/time64.h>
#include <linux/types.h>

#define ATCIIC_ID_REG			0x0
#define ATCIIC_ID_MASK			GENMASK(31, 8)
#define ATCIIC_ID			0x020210

#define ATCIIC_CFG_REG			0x10
#define ATCIIC_CFG_FIFOSIZE		GENMASK(1, 0)

#define ATCIIC_INTEN_REG		0x14
#define ATCIIC_INTEN_FIFO_EMPTY		BIT(0)
#define ATCIIC_INTEN_FIFO_FULL		BIT(1)
#define ATCIIC_INTEN_CMPL		BIT(9)

#define ATCIIC_STATUS_REG		0x18
#define ATCIIC_STATUS_FIFO_EMPTY	BIT(0)
#define ATCIIC_STATUS_FIFO_FULL		BIT(1)
#define ATCIIC_STATUS_ADDR_HIT		BIT(3)
#define ATCIIC_STATUS_CMPL		BIT(9)
#define ATCIIC_STATUS_W1C		GENMASK(9, 3)

#define ATCIIC_ADDR_REG			0x1C

#define ATCIIC_DATA_REG			0x20

#define ATCIIC_CTRL_REG			0x24
#define ATCIIC_CTRL_DATA_CNT		GENMASK(7, 0)
#define ATCIIC_CTRL_DIR			BIT(8)
#define ATCIIC_CTRL_PHASE_STOP		BIT(9)
#define ATCIIC_CTRL_PHASE_DATA		BIT(10)
#define ATCIIC_CTRL_PHASE_ADDR		BIT(11)
#define ATCIIC_CTRL_PHASE_START		BIT(12)

#define ATCIIC_CMD_REG			0x28
#define ATCIIC_CMD_TRANS		0x1
#define ATCIIC_CMD_CLEAR_FIFO		0x4
#define ATCIIC_CMD_RESET		0x5

#define ATCIIC_SETUP_REG		0x2C
#define ATCIIC_SETUP_IICEN		BIT(0)
#define ATCIIC_SETUP_REQ		BIT(2)
#define ATCIIC_SETUP_T_SCLHI		GENMASK(12, 4)
#define ATCIIC_SETUP_T_SCLRATIO		BIT(13)
#define ATCIIC_SETUP_T_HDDAT		GENMASK(20, 16)
#define ATCIIC_SETUP_T_SP		GENMASK(23, 21)
#define ATCIIC_SETUP_T_SUDAT		GENMASK(28, 24)

#define ATCIIC_TPM_REG			0x30
#define ATCIIC_TPM			GENMASK(4, 0)

#define ATCIIC_SPIKE_NS			50

#define ATCIIC_TIMEOUT_US		400000
#define ATCIIC_TIMEOUT			usecs_to_jiffies(ATCIIC_TIMEOUT_US)

#define ATCIIC_MAX_DATA_LEN		256

struct atciic {
	struct i2c_adapter adap;
	struct completion completion;
	struct regmap *map;
	u8 *buf;
	unsigned int fifo_size;
	int irq;
	u16 buf_len;
	bool addr_hit;
	bool xfer_done;
	bool read;
};

static const struct regmap_config atciic_regmap_config = {
	.name = "atciic100",
	.reg_bits = 32,
	.reg_stride = 4,
	.val_bits = 32,
	.pad_bits = 0,
	.max_register = ATCIIC_TPM_REG,
	.cache_type = REGCACHE_NONE,
};

static bool atciic_xfer_common(struct atciic *i2c, unsigned int status)
{
	unsigned int fsize = i2c->fifo_size;
	unsigned int val;

	/* Ignore late events once the transfer has been torn down */
	if (!i2c->buf)
		return false;

	if (i2c->read) {
		if (status & ATCIIC_STATUS_FIFO_FULL) {
			fsize = min(fsize, i2c->buf_len);
			while (fsize--) {
				regmap_read(i2c->map, ATCIIC_DATA_REG, &val);
				*i2c->buf++ = (u8)val;
				i2c->buf_len--;
			}
		}
	} else if ((status & ATCIIC_STATUS_FIFO_EMPTY) && i2c->buf_len) {
		/* Disable the FIFO empty interrupt for the last write */
		if (i2c->buf_len <= fsize) {
			fsize = i2c->buf_len;
			regmap_clear_bits(i2c->map, ATCIIC_INTEN_REG,
					  ATCIIC_INTEN_FIFO_EMPTY);
		}

		while (fsize--) {
			val = *i2c->buf++;
			regmap_write(i2c->map, ATCIIC_DATA_REG, val);
			i2c->buf_len--;
		}
	}

	if (status & ATCIIC_STATUS_CMPL) {
		/* For a read, retrieve the remaining data in the FIFO */
		while (i2c->read && i2c->buf_len) {
			regmap_read(i2c->map, ATCIIC_STATUS_REG, &val);
			if (val & ATCIIC_STATUS_FIFO_EMPTY)
				break;

			regmap_read(i2c->map, ATCIIC_DATA_REG, &val);
			*i2c->buf++ = (u8)val;
			i2c->buf_len--;
		}

		i2c->addr_hit = status & ATCIIC_STATUS_ADDR_HIT;
		i2c->xfer_done = true;

		regmap_write(i2c->map, ATCIIC_INTEN_REG, 0);
		/* Write 1 to clear the status */
		regmap_write(i2c->map, ATCIIC_STATUS_REG,
			     status & ATCIIC_STATUS_W1C);
		return true;
	}

	return false;
}

static irqreturn_t atciic_irq_handler(int irq, void *data)
{
	struct atciic *i2c = data;
	unsigned int i2c_status;

	regmap_read(i2c->map, ATCIIC_STATUS_REG, &i2c_status);
	if (atciic_xfer_common(i2c, i2c_status))
		complete(&i2c->completion);

	return IRQ_HANDLED;
}

static int atciic_send_stop(struct atciic *i2c)
{
	unsigned int val;
	int ret;

	ret = regmap_write(i2c->map, ATCIIC_CTRL_REG, ATCIIC_CTRL_PHASE_STOP);
	if (ret)
		return ret;

	ret = regmap_write(i2c->map, ATCIIC_CMD_REG, ATCIIC_CMD_TRANS);
	if (ret)
		return ret;

	ret = regmap_read_poll_timeout(i2c->map, ATCIIC_STATUS_REG, val,
				       val & ATCIIC_STATUS_CMPL, 10,
				       ATCIIC_TIMEOUT_US);
	if (ret)
		return ret;

	return regmap_write(i2c->map, ATCIIC_STATUS_REG,
			    val & ATCIIC_STATUS_W1C);
}

static int atciic_xfer_wait(struct atciic *i2c, struct i2c_msg *msg,
			    bool stop)
{
	bool read = msg->flags & I2C_M_RD;
	unsigned int ctrl;
	unsigned int mask;
	unsigned int val;
	int ret;

	i2c->buf = msg->buf;
	i2c->buf_len = msg->len;
	i2c->read = read;
	i2c->addr_hit = false;
	i2c->xfer_done = false;
	reinit_completion(&i2c->completion);

	/* Zero in the data count field means 256 bytes */
	ctrl = FIELD_PREP(ATCIIC_CTRL_DATA_CNT, msg->len);
	ctrl |= ATCIIC_CTRL_PHASE_START | ATCIIC_CTRL_PHASE_ADDR |
		ATCIIC_CTRL_PHASE_DATA;
	/* Leave the bus held for a repeated START unless this is the last */
	if (stop)
		ctrl |= ATCIIC_CTRL_PHASE_STOP;
	if (read)
		ctrl |= ATCIIC_CTRL_DIR;

	ret = regmap_write(i2c->map, ATCIIC_CTRL_REG, ctrl);
	if (ret)
		goto out;

	ret = regmap_write(i2c->map, ATCIIC_ADDR_REG, msg->addr);
	if (ret)
		goto out;

	if (i2c->irq > 0) {
		mask = ATCIIC_INTEN_CMPL;
		mask |= read ? ATCIIC_INTEN_FIFO_FULL : ATCIIC_INTEN_FIFO_EMPTY;
		ret = regmap_write(i2c->map, ATCIIC_INTEN_REG, mask);
		if (ret)
			goto out;
	}

	ret = regmap_write(i2c->map, ATCIIC_CMD_REG, ATCIIC_CMD_TRANS);
	if (ret)
		goto out;

	if (i2c->irq > 0) {
		if (!wait_for_completion_timeout(&i2c->completion,
						 ATCIIC_TIMEOUT)) {
			ret = -ETIMEDOUT;
			goto out;
		}
	} else {
		while (!i2c->xfer_done) {
			mask = ATCIIC_STATUS_CMPL;
			if (i2c->buf_len)
				mask |= read ? ATCIIC_STATUS_FIFO_FULL
					     : ATCIIC_STATUS_FIFO_EMPTY;

			ret = regmap_read_poll_timeout(i2c->map,
						       ATCIIC_STATUS_REG,
						       val, val & mask, 2000,
						       ATCIIC_TIMEOUT_US);
			if (ret)
				goto out;

			atciic_xfer_common(i2c, val);
		}
	}

	if (!i2c->addr_hit) {
		ret = -ENXIO;
		goto out;
	}

	/* Check if all data is successfully transferred */
	ret = regmap_read(i2c->map, ATCIIC_CTRL_REG, &ctrl);
	if (!ret && FIELD_GET(ATCIIC_CTRL_DATA_CNT, ctrl))
		ret = -EIO;

out:
	/* Stop new interrupts and wait for a running handler to finish */
	regmap_write(i2c->map, ATCIIC_INTEN_REG, 0);
	if (i2c->irq > 0)
		synchronize_irq(i2c->irq);

	i2c->buf = NULL;
	i2c->buf_len = 0;

	/*
	 * On a NACK the transaction has completed: drop the unsent data and
	 * release the bus with a STOP if this message did not send one.
	 */
	if (ret == -ENXIO || ret == -EIO) {
		regmap_write(i2c->map, ATCIIC_CMD_REG, ATCIIC_CMD_CLEAR_FIFO);
		if (stop || !atciic_send_stop(i2c))
			return ret;
	}

	/* Abort the transaction and flush the FIFO on other errors */
	if (ret)
		regmap_write(i2c->map, ATCIIC_CMD_REG, ATCIIC_CMD_RESET);

	return ret;
}

static int atciic_xfer(struct i2c_adapter *adap, struct i2c_msg *msg,
		       int num)
{
	struct atciic *i2c = i2c_get_adapdata(adap);
	int ret;
	int i;

	for (i = 0; i < num; i++) {
		ret = atciic_xfer_wait(i2c, &msg[i], i == num - 1);
		if (ret)
			return ret;
	}

	return num;
}

static u32 atciic_func(struct i2c_adapter *adap)
{
	/* Zero-length messages are not supported, so no SMBus Quick */
	return I2C_FUNC_I2C | (I2C_FUNC_SMBUS_EMUL & ~I2C_FUNC_SMBUS_QUICK);
}

static const struct i2c_algorithm atciic_algo = {
	.xfer = atciic_xfer,
	.functionality = atciic_func,
};

static const struct i2c_adapter_quirks atciic_quirks = {
	.flags = I2C_AQ_NO_ZERO_LEN,
	.max_write_len = ATCIIC_MAX_DATA_LEN,
	.max_read_len = ATCIIC_MAX_DATA_LEN,
};

/* Minimum SCL high/low, data setup and data hold times of a bus mode */
struct atciic_bus_spec {
	unsigned int high_ns;
	unsigned int low_ns;
	unsigned int su_ns;
	unsigned int hd_ns;
};

static const struct atciic_bus_spec atciic_std_spec = {
	.high_ns = 4000,
	.low_ns = 4700,
	.su_ns = 250,
	.hd_ns = 300,
};

static const struct atciic_bus_spec atciic_fast_spec = {
	.high_ns = 600,
	.low_ns = 1300,
	.su_ns = 100,
	.hd_ns = 300,
};

static const struct atciic_bus_spec atciic_fastplus_spec = {
	.high_ns = 260,
	.low_ns = 500,
	.su_ns = 50,
	.hd_ns = 0,
};

static unsigned int atciic_ns_to_cycles(unsigned long rate, unsigned int ns)
{
	return DIV_ROUND_UP_ULL((u64)ns * rate, NSEC_PER_SEC);
}

/*
 * A Setup register timing lasts 2 + (2 + T_SP + n * k) * mult pclk cycles.
 * Return the smallest n that covers @cycles.
 */
static unsigned int atciic_timing_field(unsigned int cycles, unsigned int sp,
					unsigned int mult, unsigned int k)
{
	unsigned int units = DIV_ROUND_UP(cycles > 2 ? cycles - 2 : 0, mult);

	if (units <= 2 + sp)
		return 0;

	return DIV_ROUND_UP(units - 2 - sp, k);
}

static int atciic_init_hw(struct atciic *i2c, unsigned long rate,
			  unsigned int bus_freq)
{
	const struct atciic_bus_spec *spec;
	unsigned int high, low, su, hd, spike;
	unsigned int sclhi, sudat, hddat;
	unsigned int period, units;
	unsigned int ratio, mult;
	unsigned int setup;
	unsigned int sp;
	int ret;

	if (!rate || !bus_freq || bus_freq > I2C_MAX_FAST_MODE_PLUS_FREQ)
		return -EINVAL;

	if (bus_freq <= I2C_MAX_STANDARD_MODE_FREQ) {
		spec = &atciic_std_spec;
		ratio = 1;
	} else if (bus_freq <= I2C_MAX_FAST_MODE_FREQ) {
		spec = &atciic_fast_spec;
		ratio = 2;
	} else {
		spec = &atciic_fastplus_spec;
		ratio = 2;
	}

	/* All in pclk cycles */
	period = DIV_ROUND_UP(rate, bus_freq);
	high = atciic_ns_to_cycles(rate, spec->high_ns);
	low = atciic_ns_to_cycles(rate, spec->low_ns);
	su = atciic_ns_to_cycles(rate, spec->su_ns);
	hd = atciic_ns_to_cycles(rate, spec->hd_ns);
	spike = atciic_ns_to_cycles(rate, ATCIIC_SPIKE_NS);

	/* Use the smallest timing multiplier that fits every field */
	for (mult = 1; mult <= FIELD_MAX(ATCIIC_TPM) + 1; mult++) {
		sp = DIV_ROUND_UP(spike, mult);
		sudat = atciic_timing_field(su, sp, mult, 1);
		hddat = atciic_timing_field(hd, sp, mult, 1);
		sclhi = max(atciic_timing_field(high, sp, mult, 1),
			    atciic_timing_field(low, sp, mult, ratio));

		/* SCL period: 4 + (4 + 2 * T_SP + n * (1 + ratio)) * mult */
		units = DIV_ROUND_UP(period > 4 ? period - 4 : 0, mult);
		if (units > 4 + 2 * sp)
			sclhi = max(sclhi, DIV_ROUND_UP(units - 4 - 2 * sp,
							1 + ratio));

		/* T_SCLHi must be greater than T_SP and T_HDDAT */
		sclhi = max3(sclhi, sp + 1, hddat + 1);

		if (sp <= FIELD_MAX(ATCIIC_SETUP_T_SP) &&
		    sudat <= FIELD_MAX(ATCIIC_SETUP_T_SUDAT) &&
		    hddat <= FIELD_MAX(ATCIIC_SETUP_T_HDDAT) &&
		    sclhi <= FIELD_MAX(ATCIIC_SETUP_T_SCLHI))
			break;
	}

	if (mult > FIELD_MAX(ATCIIC_TPM) + 1)
		return -ERANGE;

	/* The multiplier may only be changed while the controller is off */
	ret = regmap_write(i2c->map, ATCIIC_SETUP_REG, 0);
	if (ret)
		return ret;

	ret = regmap_write(i2c->map, ATCIIC_TPM_REG,
			   FIELD_PREP(ATCIIC_TPM, mult - 1));
	if (ret)
		return ret;

	setup = FIELD_PREP(ATCIIC_SETUP_T_SUDAT, sudat) |
		FIELD_PREP(ATCIIC_SETUP_T_SP, sp) |
		FIELD_PREP(ATCIIC_SETUP_T_HDDAT, hddat) |
		FIELD_PREP(ATCIIC_SETUP_T_SCLHI, sclhi) |
		ATCIIC_SETUP_REQ | ATCIIC_SETUP_IICEN;
	if (ratio == 2)
		setup |= ATCIIC_SETUP_T_SCLRATIO;

	return regmap_write(i2c->map, ATCIIC_SETUP_REG, setup);
}

static void atciic_disable(void *data)
{
	struct atciic *i2c = data;

	regmap_write(i2c->map, ATCIIC_INTEN_REG, 0);
	regmap_clear_bits(i2c->map, ATCIIC_SETUP_REG, ATCIIC_SETUP_IICEN);
}

static int atciic_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct i2c_timings timings;
	struct i2c_adapter *adap;
	struct atciic *i2c;
	void __iomem *reg_base;
	struct clk *clk;
	unsigned int i2c_id;
	unsigned int cfg;
	int ret;

	i2c = devm_kzalloc(dev, sizeof(*i2c), GFP_KERNEL);
	if (!i2c)
		return -ENOMEM;

	reg_base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(reg_base))
		return dev_err_probe(dev, PTR_ERR(reg_base),
				     "failed to map I/O space\n");

	i2c->map = devm_regmap_init_mmio(dev, reg_base,
					 &atciic_regmap_config);
	if (IS_ERR(i2c->map))
		return dev_err_probe(dev, PTR_ERR(i2c->map),
				     "failed to initialize regmap\n");

	clk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk),
				     "failed to get clock\n");

	ret = regmap_read(i2c->map, ATCIIC_ID_REG, &i2c_id);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read hardware ID\n");

	if (FIELD_GET(ATCIIC_ID_MASK, i2c_id) != ATCIIC_ID)
		return dev_err_probe(dev, -ENODEV,
				     "unmatched hardware ID 0x%x\n", i2c_id);

	ret = regmap_write(i2c->map, ATCIIC_CMD_REG, ATCIIC_CMD_RESET);
	if (ret)
		return dev_err_probe(dev, ret, "failed to reset controller\n");

	ret = regmap_read(i2c->map, ATCIIC_CFG_REG, &cfg);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to read configuration\n");

	i2c->fifo_size = 2 << FIELD_GET(ATCIIC_CFG_FIFOSIZE, cfg);

	init_completion(&i2c->completion);

	i2c_parse_fw_timings(dev, &timings, true);
	ret = atciic_init_hw(i2c, clk_get_rate(clk), timings.bus_freq_hz);
	if (ret)
		return dev_err_probe(dev, ret, "failed to set up bus timing\n");

	ret = devm_add_action_or_reset(dev, atciic_disable, i2c);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to register disable action\n");

	i2c->irq = platform_get_irq_optional(pdev, 0);
	if (i2c->irq > 0) {
		ret = devm_request_irq(dev, i2c->irq, atciic_irq_handler, 0,
				       dev_name(dev), i2c);
		if (ret)
			return dev_err_probe(dev, ret,
					     "unable to request IRQ %d\n",
					     i2c->irq);
	} else if (i2c->irq == -ENXIO) {
		dev_warn(dev, "no IRQ resource, falling back to poll mode\n");
	} else {
		return dev_err_probe(dev, i2c->irq, "failed to get IRQ\n");
	}

	adap = &i2c->adap;
	strscpy(adap->name, pdev->name, sizeof(adap->name));
	adap->algo = &atciic_algo;
	adap->class = I2C_CLASS_HWMON;
	adap->dev.parent = dev;
	adap->dev.of_node = dev->of_node;
	adap->owner = THIS_MODULE;
	adap->quirks = &atciic_quirks;
	adap->retries = 1;
	adap->timeout = ATCIIC_TIMEOUT;
	i2c_set_adapdata(adap, i2c);
	platform_set_drvdata(pdev, i2c);

	ret = devm_i2c_add_adapter(dev, adap);
	if (ret)
		return dev_err_probe(dev, ret, "failed to add adapter\n");

	return 0;
}

static const struct of_device_id atciic_of_match[] = {
	{ .compatible = "andestech,ae350-i2c" },
	{ /* sentinel */ }
};

MODULE_DEVICE_TABLE(of, atciic_of_match);

static struct platform_driver atciic_platform_driver = {
	.driver = {
		.name = "atciic100",
		.of_match_table	= atciic_of_match,
	},
	.probe = atciic_probe,
};

module_platform_driver(atciic_platform_driver);

MODULE_AUTHOR("Ben Zong-You Xie <ben717@andestech.com>");
MODULE_AUTHOR("CL Wang <cl634@andestech.com>");
MODULE_DESCRIPTION("Andes ATCIIC100 I2C controller driver");
MODULE_LICENSE("GPL");
