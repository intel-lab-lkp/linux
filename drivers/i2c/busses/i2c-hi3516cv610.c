// SPDX-License-Identifier: GPL-2.0
/*
 * HiSilicon Hi3516CV610 I2C Controller Driver
 *
 * Copyright (C) 2026 Liu Yufei <lyf98405@gmail.com>
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/math.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/reset.h>

#define I2C_GLB				0x0000
#define I2C_GLB_EN_MASK			BIT(0)
#define I2C_GLB_SDA_HOLD_MASK		GENMASK(23, 8)
#define I2C_HCNT			0x0004
#define I2C_LCNT			0x0008
#define I2C_DEV_ADDR			0x0010
#define I2C_TX_FIFO			0x0020
#define I2C_RX_FIFO			0x0024
#define I2C_LOOP1			0x00b0
#define I2C_DST1			0x00b4
#define I2C_LOOP2			0x00b8
#define I2C_DST2			0x00bc
#define I2C_TX_WATERMARK		0x00c8
#define I2C_RX_WATERMARK		0x00cc
#define I2C_CTRL1			0x00d0
#define I2C_FIFO_STAT			0x00d8
#define I2C_TX_FIFO_NOT_FULL		BIT(19)
#define I2C_RX_FIFO_NOT_EMPTY		BIT(16)
#define I2C_INTR_RAW			0x00e0
#define I2C_INTR_EN			0x00e4
#define I2C_INTR_STAT			0x00e8

#define I2C_INTR_ACK_UNMATCH		BIT(0)
#define I2C_INTR_RX_GT_WM		BIT(2)
#define I2C_INTR_TX_LT_WM		BIT(4)
#define I2C_INTR_ARB_LOST		BIT(11)
#define I2C_INTR_ALL_CMD_DONE		BIT(12)
#define I2C_INTR_ALL			GENMASK(12, 0)

#define I2C_INTR_EN_RX			(I2C_INTR_ACK_UNMATCH | I2C_INTR_RX_GT_WM | \
					 I2C_INTR_ARB_LOST | I2C_INTR_ALL_CMD_DONE)
#define I2C_INTR_EN_TX			(I2C_INTR_ACK_UNMATCH | I2C_INTR_TX_LT_WM | \
					 I2C_INTR_ARB_LOST)
#define I2C_INTR_EN_TX_RX		(I2C_INTR_ACK_UNMATCH | I2C_INTR_RX_GT_WM | \
					 I2C_INTR_TX_LT_WM | I2C_INTR_ARB_LOST)

#define HI_I2C_FIFO_DEPTH		64
#define HI_I2C_FIFO_WATERMARK		(HI_I2C_FIFO_DEPTH / 2)
#define HI_I2C_SDA_HOLD_TIME		0xa
#define I2C_CTRL1_START			BIT(0)

#define I2C_TIMING_CMD(n)		(0x0030 + (n) * 4)

#define I2C_CMD_EXIT			0x00
#define I2C_CMD_S			0x01
#define I2C_CMD_SDA2			0x04
#define I2C_CMD_SDA1			0x05
#define I2C_CMD_SDB1			0x09
#define I2C_CMD_RD			0x12
#define I2C_CMD_RACK			0x13
#define I2C_CMD_SACK			0x16
#define I2C_CMD_SNACK			0x17
#define I2C_CMD_JMPN1			0x18
#define I2C_CMD_JMPN2			0x19
#define I2C_CMD_UDB1			0x1d
#define I2C_CMD_SR			0x1e
#define I2C_CMD_P			0x1f

struct hi3516cv610_i2c_data {
	void __iomem *base;
	struct device *dev;
	struct clk *clk;
	struct i2c_adapter adapter;
	int irq;
	struct completion cmd_complete;
	struct reset_control *reset;
	u32 bus_freq_hz;

	struct i2c_msg *msgs;
	int msg_num;
	u32 xfer_err;
	u8 *tx_buf;
	u32 tx_len;
	u8 *rx_buf;
	u32 rx_len;
};

static void hi3516cv610_i2c_disable_irq(struct hi3516cv610_i2c_data *data)
{
	writel(0, data->base + I2C_INTR_EN);
}

static void hi3516cv610_i2c_add_cmd(struct hi3516cv610_i2c_data *data,
				    u32 *idx, u32 cmd)
{
	writel(cmd, data->base + I2C_TIMING_CMD((*idx)++));
}

static int hi3516cv610_i2c_init(struct hi3516cv610_i2c_data *data)
{
	u32 total, hcnt, lcnt, freq = data->bus_freq_hz;
	unsigned long rate;
	u32 val;
	int ret;

	ret = reset_control_reset(data->reset);
	if (ret < 0)
		return ret;

	rate = clk_get_rate(data->clk);
	if (!rate)
		return -EINVAL;

	if (freq == 0 || freq > I2C_MAX_FAST_MODE_FREQ) {
		dev_err(data->dev, "invalid clock-frequency %u\n", freq);
		return -EINVAL;
	} else if (freq <= I2C_MAX_STANDARD_MODE_FREQ) {
		total = DIV_ROUND_CLOSEST(rate, freq);
		hcnt = total / 2;
		lcnt = total - hcnt;
	} else {
		total = DIV_ROUND_CLOSEST(rate, freq);
		hcnt = (total * 36) / 100;
		lcnt = total - hcnt;
	}
	writel(hcnt, data->base + I2C_HCNT);
	writel(lcnt, data->base + I2C_LCNT);

	writel(HI_I2C_FIFO_WATERMARK, data->base + I2C_TX_WATERMARK);
	writel(HI_I2C_FIFO_WATERMARK, data->base + I2C_RX_WATERMARK);

	val = FIELD_PREP(I2C_GLB_EN_MASK, 1);
	val |= FIELD_PREP(I2C_GLB_SDA_HOLD_MASK, HI_I2C_SDA_HOLD_TIME);

	writel(val, data->base + I2C_GLB);

	return 0;
}

static void hi3516cv610_i2c_setup_dev_addr(struct hi3516cv610_i2c_data *data)
{
	u32 addr = i2c_8bit_addr_from_msg(&data->msgs[0]);

	if (data->msg_num == 2)
		addr |= i2c_8bit_addr_from_msg(&data->msgs[1]) << 8;

	writel(addr, data->base + I2C_DEV_ADDR);
}

static void hi3516cv610_i2c_append_write(struct hi3516cv610_i2c_data *data,
					 u32 *idx, u32 len)
{
	u32 dst;

	if (!len)
		return;

	dst = *idx;
	hi3516cv610_i2c_add_cmd(data, idx, I2C_CMD_UDB1);
	hi3516cv610_i2c_add_cmd(data, idx, I2C_CMD_SDB1);
	hi3516cv610_i2c_add_cmd(data, idx, I2C_CMD_RACK);

	if (len > 1) {
		writel(len - 1, data->base + I2C_LOOP1);
		writel(dst, data->base + I2C_DST1);
		hi3516cv610_i2c_add_cmd(data, idx, I2C_CMD_JMPN1);
	}
}

static void hi3516cv610_i2c_append_read(struct hi3516cv610_i2c_data *data,
					u32 *idx, u32 len, bool use_loop2)
{
	u32 dst;

	if (!len)
		return;

	if (len > 1) {
		dst = *idx;
		hi3516cv610_i2c_add_cmd(data, idx, I2C_CMD_RD);
		hi3516cv610_i2c_add_cmd(data, idx, I2C_CMD_SACK);

		if (len > 2) {
			if (use_loop2) {
				writel(len - 2, data->base + I2C_LOOP2);
				writel(dst, data->base + I2C_DST2);
				hi3516cv610_i2c_add_cmd(data, idx, I2C_CMD_JMPN2);
			} else {
				writel(len - 2, data->base + I2C_LOOP1);
				writel(dst, data->base + I2C_DST1);
				hi3516cv610_i2c_add_cmd(data, idx, I2C_CMD_JMPN1);
			}
		}
	}

	hi3516cv610_i2c_add_cmd(data, idx, I2C_CMD_RD);
	hi3516cv610_i2c_add_cmd(data, idx, I2C_CMD_SNACK);
}

static int hi3516cv610_i2c_build_timing_cmd(struct hi3516cv610_i2c_data *data)
{
	struct i2c_msg *msgs = data->msgs;
	u32 idx = 0;

	if (data->msg_num == 1) {
		hi3516cv610_i2c_add_cmd(data, &idx, I2C_CMD_S);
		hi3516cv610_i2c_add_cmd(data, &idx, I2C_CMD_SDA1);
		hi3516cv610_i2c_add_cmd(data, &idx, I2C_CMD_RACK);

		if (msgs[0].flags & I2C_M_RD) {
			hi3516cv610_i2c_append_read(data, &idx, msgs[0].len, false);
			data->rx_buf = msgs[0].buf;
			data->rx_len = msgs[0].len;
		} else {
			hi3516cv610_i2c_append_write(data, &idx, msgs[0].len);
			data->tx_buf = msgs[0].buf;
			data->tx_len = msgs[0].len;
		}

		hi3516cv610_i2c_add_cmd(data, &idx, I2C_CMD_P);
		hi3516cv610_i2c_add_cmd(data, &idx, I2C_CMD_EXIT);
		return 0;
	}

	if (data->msg_num == 2 &&
	    !(msgs[0].flags & I2C_M_RD) &&
	    (msgs[1].flags & I2C_M_RD)) {
		hi3516cv610_i2c_add_cmd(data, &idx, I2C_CMD_S);
		hi3516cv610_i2c_add_cmd(data, &idx, I2C_CMD_SDA1);
		hi3516cv610_i2c_add_cmd(data, &idx, I2C_CMD_RACK);
		hi3516cv610_i2c_append_write(data, &idx, msgs[0].len);

		hi3516cv610_i2c_add_cmd(data, &idx, I2C_CMD_SR);
		hi3516cv610_i2c_add_cmd(data, &idx, I2C_CMD_SDA2);
		hi3516cv610_i2c_add_cmd(data, &idx, I2C_CMD_RACK);
		hi3516cv610_i2c_append_read(data, &idx, msgs[1].len, true);

		hi3516cv610_i2c_add_cmd(data, &idx, I2C_CMD_P);
		hi3516cv610_i2c_add_cmd(data, &idx, I2C_CMD_EXIT);

		data->tx_buf = msgs[0].buf;
		data->tx_len = msgs[0].len;
		data->rx_buf = msgs[1].buf;
		data->rx_len = msgs[1].len;

		return 0;
	}

	return -EOPNOTSUPP;
}

static void hi3516cv610_i2c_enable_irq(struct hi3516cv610_i2c_data *data)
{
	struct i2c_msg *msgs = data->msgs;

	if (data->msg_num == 1) {
		if (msgs[0].flags & I2C_M_RD)
			writel(I2C_INTR_EN_RX, data->base + I2C_INTR_EN);
		else
			writel(I2C_INTR_EN_TX, data->base + I2C_INTR_EN);
	}
	if (data->msg_num == 2 &&
	    !(msgs[0].flags & I2C_M_RD) &&
	    (msgs[1].flags & I2C_M_RD)) {
		writel(I2C_INTR_EN_TX_RX, data->base + I2C_INTR_EN);
	}
}

static int hi3516cv610_i2c_start_xfer(struct hi3516cv610_i2c_data *data)
{
	int ret;

	hi3516cv610_i2c_disable_irq(data);
	writel(I2C_INTR_ALL, data->base + I2C_INTR_RAW);

	hi3516cv610_i2c_setup_dev_addr(data);
	ret = hi3516cv610_i2c_build_timing_cmd(data);
	if (ret < 0)
		return ret;

	writel(I2C_CTRL1_START, data->base + I2C_CTRL1);

	hi3516cv610_i2c_enable_irq(data);

	return 0;
}

static void hi3516cv610_i2c_reset_xfer(struct hi3516cv610_i2c_data *data)
{
	data->msgs = NULL;
	data->msg_num = 0;
	data->xfer_err = 0;
	data->rx_len = 0;
	data->rx_buf = NULL;
	data->tx_len = 0;
	data->tx_buf = NULL;
}

static irqreturn_t hi3516cv610_i2c_isr(int irq, void *dev_id)
{
	struct hi3516cv610_i2c_data *data = dev_id;
	u32 stat, en;

	stat = readl(data->base + I2C_INTR_STAT);
	if (!stat)
		return IRQ_NONE;

	if (stat & (I2C_INTR_ARB_LOST | I2C_INTR_ACK_UNMATCH)) {
		data->xfer_err = stat;
		writel(0, data->base + I2C_INTR_EN);
		writel(I2C_INTR_ALL, data->base + I2C_INTR_RAW);
		complete(&data->cmd_complete);
		return IRQ_HANDLED;
	}

	if (stat & I2C_INTR_TX_LT_WM) {
		while (data->tx_len > 0 &&
		       (readl(data->base + I2C_FIFO_STAT) & I2C_TX_FIFO_NOT_FULL)) {
			writel(*data->tx_buf++, data->base + I2C_TX_FIFO);
			data->tx_len--;
		}

		writel(I2C_INTR_TX_LT_WM, data->base + I2C_INTR_RAW);

		if (data->tx_len == 0) {
			en = readl(data->base + I2C_INTR_EN);
			en &= ~I2C_INTR_TX_LT_WM;
			en |= I2C_INTR_ALL_CMD_DONE;
			writel(en, data->base + I2C_INTR_EN);
		}
	}

	if ((stat & (I2C_INTR_RX_GT_WM | I2C_INTR_ALL_CMD_DONE)) &&
	    data->rx_len > 0) {
		while (data->rx_len > 0 &&
		       (readl(data->base + I2C_FIFO_STAT) & I2C_RX_FIFO_NOT_EMPTY)) {
			*data->rx_buf++ = readl(data->base + I2C_RX_FIFO);
			data->rx_len--;
		}

		if (stat & I2C_INTR_RX_GT_WM)
			writel(I2C_INTR_RX_GT_WM, data->base + I2C_INTR_RAW);
	}

	if (stat & I2C_INTR_ALL_CMD_DONE) {
		writel(0, data->base + I2C_INTR_EN);
		writel(I2C_INTR_ALL, data->base + I2C_INTR_RAW);
		complete(&data->cmd_complete);
	}

	return IRQ_HANDLED;
}

static void hi3516cv610_i2c_clear_fifo(struct hi3516cv610_i2c_data *data)
{
	u32 val = readl(data->base + I2C_GLB);

	writel(val & ~I2C_GLB_EN_MASK, data->base + I2C_GLB);

	writel(0, data->base + I2C_INTR_EN);
	writel(I2C_INTR_ALL, data->base + I2C_INTR_RAW);

	writel(val | I2C_GLB_EN_MASK, data->base + I2C_GLB);
}

static int hi3516cv610_i2c_handle_errors(struct hi3516cv610_i2c_data *data)
{
	u32 err = data->xfer_err;

	hi3516cv610_i2c_clear_fifo(data);

	if (err & I2C_INTR_ARB_LOST) {
		dev_dbg(data->dev, "arbitration lost\n");
		return -EAGAIN;
	}

	if (err & I2C_INTR_ACK_UNMATCH) {
		dev_dbg(data->dev, "no ack from slave\n");
		return -ENXIO;
	}

	return -EIO;
}

static int hi3516cv610_i2c_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs,
				int num)
{
	struct hi3516cv610_i2c_data *data = i2c_get_adapdata(adap);
	int ret;

	hi3516cv610_i2c_reset_xfer(data);
	reinit_completion(&data->cmd_complete);
	data->msg_num = num;
	data->msgs = msgs;

	ret = hi3516cv610_i2c_start_xfer(data);
	if (ret < 0)
		goto out;

	if (!wait_for_completion_timeout(&data->cmd_complete, adap->timeout)) {
		hi3516cv610_i2c_disable_irq(data);
		synchronize_irq(data->irq);
		hi3516cv610_i2c_clear_fifo(data);
		dev_err(data->dev, "bus transfer timeout\n");
		ret = -ETIMEDOUT;
		goto out;
	}

	if (data->xfer_err) {
		ret = hi3516cv610_i2c_handle_errors(data);
		goto out;
	}

	if (data->tx_len || data->rx_len) {
		hi3516cv610_i2c_clear_fifo(data);
		dev_err(data->dev, "incomplete transfer (tx=%u, rx=%u)\n",
			data->tx_len, data->rx_len);
		ret = -EIO;
		goto out;
	}

	ret = num;

out:
	hi3516cv610_i2c_reset_xfer(data);
	return ret;
}

static u32 hi3516cv610_i2c_func(struct i2c_adapter *adap)
{
	return I2C_FUNC_I2C | I2C_FUNC_SMBUS_EMUL;
}

static const struct i2c_adapter_quirks hi3516cv610_i2c_quirks = {
	.flags = I2C_AQ_COMB | I2C_AQ_COMB_WRITE_FIRST | I2C_AQ_COMB_READ_SECOND,
};

static const struct i2c_algorithm hi3516cv610_i2c_algo = {
	.xfer		= hi3516cv610_i2c_xfer,
	.functionality	= hi3516cv610_i2c_func,
};

static int hi3516cv610_i2c_probe(struct platform_device *pdev)
{
	struct hi3516cv610_i2c_data *data;
	struct device *dev = &pdev->dev;
	struct i2c_adapter *adapter;
	struct i2c_timings t;
	int ret;

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->dev = dev;

	data->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(data->base))
		return PTR_ERR(data->base);

	data->irq = platform_get_irq(pdev, 0);
	if (data->irq < 0)
		return data->irq;

	data->clk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(data->clk))
		return dev_err_probe(dev, PTR_ERR(data->clk), "failed to enable clock\n");

	data->reset = devm_reset_control_get_exclusive(dev, NULL);
	if (IS_ERR(data->reset))
		return dev_err_probe(dev, PTR_ERR(data->reset), "failed to get reset\n");

	i2c_parse_fw_timings(data->dev, &t, true);
	data->bus_freq_hz = t.bus_freq_hz;

	adapter = &data->adapter;
	adapter->dev.parent = dev;
	adapter->owner = THIS_MODULE;
	adapter->algo = &hi3516cv610_i2c_algo;
	adapter->timeout = 2 * HZ;
	adapter->quirks = &hi3516cv610_i2c_quirks;

	device_set_node(&adapter->dev, dev_fwnode(dev));

	strscpy(adapter->name, dev_name(dev));
	i2c_set_adapdata(adapter, data);
	init_completion(&data->cmd_complete);

	ret = hi3516cv610_i2c_init(data);
	if (ret < 0)
		return dev_err_probe(dev, ret, "failed to init i2c\n");

	ret = devm_request_irq(dev, data->irq, hi3516cv610_i2c_isr, 0, dev_name(dev),
			       data);
	if (ret < 0)
		return dev_err_probe(dev, ret, "failed to request irq\n");

	return devm_i2c_add_adapter(dev, adapter);
}

static const struct of_device_id hi3516cv610_i2c_id_table[] = {
	{ .compatible = "hisilicon,hi3516cv610-i2c", },
	{ }
};
MODULE_DEVICE_TABLE(of, hi3516cv610_i2c_id_table);

static struct platform_driver hi3516cv610_i2c_driver = {
	.probe		= hi3516cv610_i2c_probe,
	.driver		= {
		.name	= "hi3516cv610-i2c",
		.of_match_table = hi3516cv610_i2c_id_table,
	},
};
module_platform_driver(hi3516cv610_i2c_driver);

MODULE_AUTHOR("Liu Yufei <lyf98405@gmail.com>");
MODULE_DESCRIPTION("HiSilicon Hi3516CV610 I2C Controller Driver");
MODULE_LICENSE("GPL");
