// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/i2c.h>
#include <linux/i2c-mux.h>
#include <linux/mfd/syscon.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/unaligned.h>

enum rtl9300_bus_freq {
	RTL9300_I2C_STD_FREQ,			// 100kHz
	RTL9300_I2C_FAST_FREQ,			// 400kHz
	RTL9300_I2C_SUPER_FAST_FREQ,		// 2.5MHz
	RTL9300_I2C_SLOW_FREQ,			// 50kHz
};

#define RTL9300_I2C_MAX_SUPER_FAST_FREQ		2500000
#define RTL9300_I2C_MAX_SLOW_FREQ		50000


struct rtl9300_i2c;
struct rtl9300_i2c_ctrl;

struct rtl9300_i2c_chan {
	struct i2c_adapter adap;
	struct rtl9300_i2c_ctrl *ctrl;
	enum rtl9300_bus_freq bus_freq;
	u8 sda_num;
	u32 clk_div;
};

enum rtl9300_i2c_reg_scope {
	REG_SCOPE_GLOBAL,
	REG_SCOPE_CTRL,
};

struct rtl9300_i2c_reg_field {
	struct reg_field field;
	enum rtl9300_i2c_reg_scope scope;
};

enum rtl9300_i2c_reg_fields {
	F_DATA_WIDTH = 0,
	F_DEV_ADDR,
	F_I2C_FAIL,
	F_I2C_TRIG,
	F_MEM_ADDR,
	F_MEM_ADDR_WIDTH,
	F_RD_MODE,
	F_RWOP,
	F_SCL_FREQ,
	F_SCL_SEL,
	F_SDA_OUT_SEL,
	F_SDA_SEL,
	F_BUSY,
	F_CLK_DIV,
	F_EXT_SCK_5MS,

	/* keep last */
	F_NUM_FIELDS
};

struct rtl9300_i2c_drv_data {
	struct rtl9300_i2c_reg_field field_desc[F_NUM_FIELDS];
	int (*select_scl)(struct rtl9300_i2c_ctrl *ctrl, u8 scl);
	int (*config_chan)(struct rtl9300_i2c_ctrl *ctrl, struct rtl9300_i2c_chan *chan);
	int (*config_clock)(u32 clock_freq, struct rtl9300_i2c_chan *chan);
	int (*misc_init)(struct rtl9300_i2c_ctrl *ctrl);
	u32 rd_reg;
	u32 wd_reg;
	u8 num_ctrls;
	u8 ctrl_stride;
	u8 data_stride;
	u8 max_nchan;
	u8 max_data_len;
	u8 reg_addr_8bit_len;
};

#define RTL9300_I2C_MUX_NCHAN	8
#define RTL9310_I2C_MUX_NCHAN	12
#define RTL9607_I2C_MUX_NCHAN	1

#define RTL9300_I2C_MAX_DATA_LEN	16
#define RTL9607_I2C_MAX_DATA_LEN	4

struct rtl9300_i2c {
	struct regmap *regmap;
	struct device *dev;
	struct clk *clk;
	u32 reg_base;
	unsigned int num_ctrls;
	struct rtl9300_i2c_ctrl *ctrls[] __counted_by(num_ctrls);
};

struct rtl9300_i2c_ctrl {
	struct rtl9300_i2c *i2c;
	struct regmap_field *fields[F_NUM_FIELDS];
	u32 rd_reg;
	u32 wd_reg;
	u8 id;
	u8 scl_num;
	u8 sda_num;
	/* Serialize channels sharing this controller, not other controllers. */
	struct mutex lock;
	unsigned int num_chans;
	struct rtl9300_i2c_chan chans[] __counted_by(num_chans);
};

DEFINE_GUARD(rtl9300_i2c_ctrl, struct rtl9300_i2c_ctrl *,
	     mutex_lock(&_T->lock), mutex_unlock(&_T->lock))

enum rtl9300_i2c_xfer_type {
	RTL9300_I2C_XFER_BYTE,
	RTL9300_I2C_XFER_WORD,
	RTL9300_I2C_XFER_BLOCK,
};

struct rtl9300_i2c_xfer {
	enum rtl9300_i2c_xfer_type type;
	u16 dev_addr;
	u8 reg_addr;
	u8 reg_addr_len;
	u8 *data;
	u8 data_len;
	bool write;
};

#define RTL9300_I2C_MST_CTRL1				0x0
#define RTL9300_I2C_MST_CTRL2				0x4
#define RTL9300_I2C_MST_DATA_WORD0			0x8
#define RTL9300_I2C_MST_DATA_WORD1			0xc
#define RTL9300_I2C_MST_DATA_WORD2			0x10
#define RTL9300_I2C_MST_DATA_WORD3			0x14
#define RTL9300_I2C_MST_GLB_CTRL			0x384
#define RTL9300_REG_ADDR_8BIT_LEN			1

#define RTL9310_I2C_MST_IF_CTRL				0x1004
#define RTL9310_I2C_MST_IF_SEL				0x1008
#define RTL9310_I2C_MST_CTRL				0x0
#define RTL9310_I2C_MST_MEMADDR_CTRL			0x4
#define RTL9310_I2C_MST_DATA_CTRL			0x8

#define RTL9607_I2C_CONFIG				0x22f50
#define RTL9607_IO_MODE_EN				0x23014
#define RTL9607_I2C_IND_WD				0x0
#define RTL9607_I2C_IND_ADR				0x8
#define RTL9607_I2C_IND_CMD				0x10
#define RTL9607_I2C_IND_RD				0x18
#define RTL9607_REG_ADDR_8BIT_LEN			0

#define RTL9330_I2C_MST_CTRL				0x14
#define RTL9330_I2C_MST_MEMADDR_CTRL			0x24
#define RTL9330_I2C_MST_DATA				0x34
#define RTL9330_I2C_MST_REG_STRIDE			0x4
#define RTL9330_I2C_MST_DATA_STRIDE			0x10
#define RTL9330_I2C_NUM_CTRLS				4

static int rtl9300_i2c_reg_addr_set(struct rtl9300_i2c_ctrl *ctrl, u32 reg, u16 len)
{
	int ret;

	ret = regmap_field_write(ctrl->fields[F_MEM_ADDR_WIDTH], len);
	if (ret)
		return ret;

	return regmap_field_write(ctrl->fields[F_MEM_ADDR], reg);
}

static int rtl9300_i2c_select_scl(struct rtl9300_i2c_ctrl *ctrl, u8 scl)
{
	return regmap_field_write(ctrl->fields[F_SCL_SEL], 1);
}

static int rtl9310_i2c_select_scl(struct rtl9300_i2c_ctrl *ctrl, u8 scl)
{
	return regmap_field_update_bits(ctrl->fields[F_SCL_SEL], BIT(scl), BIT(scl));
}

static int rtl9300_i2c_config_chan(struct rtl9300_i2c_ctrl *ctrl,
				 struct rtl9300_i2c_chan *chan)
{
	struct rtl9300_i2c *i2c = ctrl->i2c;
	const struct rtl9300_i2c_drv_data *drv_data;
	int ret;

	if (ctrl->sda_num == chan->sda_num)
		return 0;

	ret = regmap_field_write(ctrl->fields[F_SCL_FREQ], chan->bus_freq);
	if (ret)
		return ret;

	drv_data = device_get_match_data(i2c->dev);
	ret = drv_data->select_scl(ctrl, ctrl->scl_num);
	if (ret)
		return ret;

	ret = regmap_field_update_bits(ctrl->fields[F_SDA_SEL], BIT(chan->sda_num),
				       BIT(chan->sda_num));
	if (ret)
		return ret;

	ret = regmap_field_write(ctrl->fields[F_SDA_OUT_SEL], chan->sda_num);
	if (ret)
		return ret;

	ctrl->sda_num = chan->sda_num;
	return 0;
}

static int rtl9607_i2c_config_chan(struct rtl9300_i2c_ctrl *ctrl,
				 struct rtl9300_i2c_chan *chan)
{
	struct rtl9300_i2c *i2c = ctrl->i2c;
	const struct rtl9300_i2c_drv_data *drv_data;
	int ret;

	if (ctrl->sda_num == chan->sda_num)
		return 0;

	ret = regmap_field_write(ctrl->fields[F_CLK_DIV], chan->clk_div);
	if (ret)
		return ret;

	drv_data = device_get_match_data(i2c->dev);
	ret = drv_data->select_scl(ctrl, ctrl->scl_num);
	if (ret)
		return ret;

	ctrl->sda_num = chan->sda_num;
	return 0;
}

static int rtl9300_i2c_config_clock(u32 clock_freq, struct rtl9300_i2c_chan *chan)
{
	struct rtl9300_i2c *i2c = chan->ctrl->i2c;

	switch (clock_freq) {
	case I2C_MAX_STANDARD_MODE_FREQ:
		chan->bus_freq = RTL9300_I2C_STD_FREQ;
		break;
	case I2C_MAX_FAST_MODE_FREQ:
		chan->bus_freq = RTL9300_I2C_FAST_FREQ;
		break;
	case RTL9300_I2C_MAX_SUPER_FAST_FREQ:
		chan->bus_freq = RTL9300_I2C_SUPER_FAST_FREQ;
		break;
	case RTL9300_I2C_MAX_SLOW_FREQ:
		chan->bus_freq = RTL9300_I2C_SLOW_FREQ;
		break;
	default:
		dev_warn(i2c->dev, "SDA%d clock-frequency %d not supported using default\n",
			 chan->sda_num, clock_freq);
		break;
	}

	return 0;
}

static int rtl9330_i2c_config_chan(struct rtl9300_i2c_ctrl *ctrl,
				 struct rtl9300_i2c_chan *chan)
{
	return regmap_field_write(ctrl->fields[F_CLK_DIV], chan->clk_div);
}

static int rtl9330_i2c_config_clock(u32 clock_freq, struct rtl9300_i2c_chan *chan)
{
	switch (clock_freq) {
	case RTL9300_I2C_MAX_SLOW_FREQ:
		chan->clk_div = 0;
		break;
	case I2C_MAX_STANDARD_MODE_FREQ:
		chan->clk_div = 1;
		break;
	case I2C_MAX_FAST_MODE_FREQ:
		chan->clk_div = 2;
		break;
	default:
		return dev_err_probe(chan->ctrl->i2c->dev, -EINVAL,
				     "Unsupported clock-frequency %u\n", clock_freq);
	}

	return 0;
}

static int rtl9607_i2c_config_clock(u32 clock_freq, struct rtl9300_i2c_chan *chan)
{
	struct rtl9300_i2c *i2c = chan->ctrl->i2c;

	chan->clk_div = clk_get_rate(i2c->clk) / clock_freq - 1;

	return 0;
}

static int rtl9300_i2c_read(struct rtl9300_i2c_ctrl *ctrl, u8 *buf, u8 len)
{
	struct rtl9300_i2c *i2c = ctrl->i2c;
	u32 vals[4] = {};
	int i, ret;

	if (len > 16)
		return -EIO;

	ret = regmap_bulk_read(i2c->regmap, ctrl->rd_reg, vals, ARRAY_SIZE(vals));
	if (ret)
		return ret;

	for (i = 0; i < len; i++) {
		buf[i] = vals[i/4] & 0xff;
		vals[i/4] >>= 8;
	}

	return 0;
}

static int rtl9300_i2c_write(struct rtl9300_i2c_ctrl *ctrl, u8 *buf, u8 len)
{
	struct rtl9300_i2c *i2c = ctrl->i2c;
	u32 vals[4] = {};
	int i;

	if (len > 16)
		return -EIO;

	for (i = 0; i < len; i++) {
		unsigned int shift = (i % 4) * 8;
		unsigned int reg = i / 4;

		vals[reg] |= buf[i] << shift;
	}

	return regmap_bulk_write(i2c->regmap, ctrl->wd_reg, vals, ARRAY_SIZE(vals));
}

static int rtl9300_i2c_writel(struct rtl9300_i2c_ctrl *ctrl, u32 data)
{
	return regmap_write(ctrl->i2c->regmap, ctrl->wd_reg, data);
}

static int rtl9300_i2c_prepare_xfer(struct rtl9300_i2c_ctrl *ctrl,
				  struct rtl9300_i2c_xfer *xfer)
{
	struct rtl9300_i2c *i2c = ctrl->i2c;
	const struct rtl9300_i2c_drv_data *drv_data;
	int ret;

	drv_data = device_get_match_data(i2c->dev);
	if (xfer->data_len < 1 || xfer->data_len > drv_data->max_data_len)
		return -EINVAL;

	ret = regmap_field_write(ctrl->fields[F_DEV_ADDR], xfer->dev_addr);
	if (ret)
		return ret;

	ret = rtl9300_i2c_reg_addr_set(ctrl, xfer->reg_addr, xfer->reg_addr_len);
	if (ret)
		return ret;

	ret = regmap_field_write(ctrl->fields[F_RWOP], xfer->write);
	if (ret)
		return ret;

	ret = regmap_field_write(ctrl->fields[F_DATA_WIDTH], (xfer->data_len - 1) & 0xf);
	if (ret)
		return ret;

	if (xfer->write) {
		switch (xfer->type) {
		case RTL9300_I2C_XFER_BYTE:
			ret = rtl9300_i2c_writel(ctrl, *xfer->data);
			break;
		case RTL9300_I2C_XFER_WORD:
			ret = rtl9300_i2c_writel(ctrl, get_unaligned((const u16 *)xfer->data));
			break;
		default:
			ret = rtl9300_i2c_write(ctrl, xfer->data, xfer->data_len);
			break;
		}
	}

	return ret;
}

static int rtl9300_i2c_do_xfer(struct rtl9300_i2c_ctrl *ctrl,
			     struct rtl9300_i2c_xfer *xfer)
{
	struct rtl9300_i2c *i2c = ctrl->i2c;
	u32 val;
	int ret;

	ret = regmap_field_write(ctrl->fields[F_I2C_TRIG], 1);
	if (ret)
		return ret;

	ret = regmap_field_read_poll_timeout(ctrl->fields[F_BUSY], val, !val, 100, 100000);
	if (ret)
		return ret;

	ret = regmap_field_read(ctrl->fields[F_I2C_FAIL], &val);
	if (ret)
		return ret;
	if (val)
		return -EIO;

	if (!xfer->write) {
		switch (xfer->type) {
		case RTL9300_I2C_XFER_BYTE:
			ret = regmap_read(i2c->regmap, ctrl->rd_reg, &val);
			if (ret)
				return ret;

			*xfer->data = val & 0xff;
			break;
		case RTL9300_I2C_XFER_WORD:
			ret = regmap_read(i2c->regmap, ctrl->rd_reg, &val);
			if (ret)
				return ret;

			put_unaligned(val & 0xffff, (u16*)xfer->data);
			break;
		default:
			ret = rtl9300_i2c_read(ctrl, xfer->data, xfer->data_len);
			if (ret)
				return ret;
			break;
		}
	}

	return 0;
}

static int rtl9300_i2c_smbus_xfer(struct i2c_adapter *adap, u16 addr, unsigned short flags,
				  char read_write, u8 command, int size,
				  union i2c_smbus_data *data)
{
	struct rtl9300_i2c_chan *chan = i2c_get_adapdata(adap);
	const struct rtl9300_i2c_drv_data *drv_data;
	struct rtl9300_i2c_ctrl *ctrl = chan->ctrl;
	struct rtl9300_i2c *i2c = ctrl->i2c;
	struct rtl9300_i2c_xfer xfer = {0};
	int ret;

	if (addr > 0x7f)
		return -EINVAL;

	guard(rtl9300_i2c_ctrl)(ctrl);

	drv_data = device_get_match_data(i2c->dev);
	ret = drv_data->config_chan(ctrl, chan);
	if (ret)
		return ret;

	xfer.dev_addr = addr & 0x7f;
	xfer.write = (read_write == I2C_SMBUS_WRITE);
	xfer.reg_addr = command;
	xfer.reg_addr_len = drv_data->reg_addr_8bit_len;

	switch (size) {
	case I2C_SMBUS_BYTE:
		xfer.data = (read_write == I2C_SMBUS_READ) ? &data->byte : &command;
		xfer.data_len = 1;
		xfer.reg_addr = 0;
		xfer.reg_addr_len = 0;
		xfer.type = RTL9300_I2C_XFER_BYTE;
		break;
	case I2C_SMBUS_BYTE_DATA:
		xfer.data = &data->byte;
		xfer.data_len = 1;
		xfer.type = RTL9300_I2C_XFER_BYTE;
		break;
	case I2C_SMBUS_WORD_DATA:
		xfer.data = (u8 *)&data->word;
		xfer.data_len = 2;
		xfer.type = RTL9300_I2C_XFER_WORD;
		break;
	case I2C_SMBUS_BLOCK_DATA:
		xfer.data = &data->block[0];
		xfer.data_len = data->block[0] + 1;
		xfer.type = RTL9300_I2C_XFER_BLOCK;
		break;
	case I2C_SMBUS_I2C_BLOCK_DATA:
		xfer.data = &data->block[1];
		xfer.data_len = data->block[0];
		xfer.type = RTL9300_I2C_XFER_BLOCK;
		break;
	default:
		dev_err(&adap->dev, "Unsupported transaction %d\n", size);
		return -EOPNOTSUPP;
	}

	ret = rtl9300_i2c_prepare_xfer(ctrl, &xfer);
	if (ret)
		return ret;

	return rtl9300_i2c_do_xfer(ctrl, &xfer);
}

static u32 rtl9300_i2c_func(struct i2c_adapter *a)
{
	return I2C_FUNC_SMBUS_BYTE | I2C_FUNC_SMBUS_BYTE_DATA |
	       I2C_FUNC_SMBUS_WORD_DATA | I2C_FUNC_SMBUS_BLOCK_DATA |
	       I2C_FUNC_SMBUS_I2C_BLOCK;
}

static const struct i2c_algorithm rtl9300_i2c_algo = {
	.smbus_xfer	= rtl9300_i2c_smbus_xfer,
	.functionality	= rtl9300_i2c_func,
};

static struct i2c_adapter_quirks rtl9300_i2c_quirks = {
	.flags		= I2C_AQ_NO_CLK_STRETCH | I2C_AQ_NO_ZERO_LEN,
	.max_read_len	= 16,
	.max_write_len	= 16,
};

static int rtl9300_i2c_init(struct rtl9300_i2c_ctrl *ctrl)
{
	/* only use standard read format */
	return regmap_field_write(ctrl->fields[F_RD_MODE], 0);
}

static int rtl9607_i2c_init(struct rtl9300_i2c_ctrl *ctrl)
{
	return regmap_field_write(ctrl->fields[F_EXT_SCK_5MS], 1);
}

static int rtl9300_i2c_add_ctrl(struct rtl9300_i2c *i2c, u32 id, u32 scl_num)
{
	const struct rtl9300_i2c_drv_data *drv_data = device_get_match_data(i2c->dev);
	struct reg_field fields[F_NUM_FIELDS];
	struct rtl9300_i2c_ctrl *ctrl;
	struct device *dev = i2c->dev;
	u32 reg_base;
	int ret, i;

	if (id >= i2c->num_ctrls)
		return dev_err_probe(dev, -EINVAL, "Invalid controller number %u\n", id);
	if (i2c->ctrls[id])
		return dev_err_probe(dev, -EINVAL, "Duplicate controller number %u\n", id);

	ctrl = devm_kzalloc_flex(dev, *ctrl, chans, drv_data->max_nchan);
	if (!ctrl)
		return -ENOMEM;

	ctrl->num_chans = drv_data->max_nchan;
	ctrl->i2c = i2c;
	ctrl->id = id;
	ctrl->scl_num = scl_num;
	/* Client probing may transfer as soon as its adapter is registered. */
	ctrl->sda_num = 0xff;
	mutex_init(&ctrl->lock);

	reg_base = i2c->reg_base + id * drv_data->ctrl_stride;
	ctrl->rd_reg = i2c->reg_base + drv_data->rd_reg + id * drv_data->data_stride;
	ctrl->wd_reg = i2c->reg_base + drv_data->wd_reg + id * drv_data->data_stride;
	/* The shared field descriptions need per-controller address adjustments. */
	for (i = 0; i < F_NUM_FIELDS; i++) {
		fields[i] = drv_data->field_desc[i].field;
		if (drv_data->field_desc[i].scope == REG_SCOPE_CTRL)
			fields[i].reg += reg_base;
	}
	ret = devm_regmap_field_bulk_alloc(dev, i2c->regmap, ctrl->fields,
					  fields, F_NUM_FIELDS);
	if (ret)
		return ret;

	ret = drv_data->misc_init(ctrl);
	if (ret)
		return ret;

	i2c->ctrls[id] = ctrl;

	return 0;
}

static int rtl9300_i2c_add_adapter(struct rtl9300_i2c_ctrl *ctrl,
				   struct rtl9300_i2c_chan *chan,
				   struct device_node *node, u32 sda_num)
{
	struct rtl9300_i2c *i2c = ctrl->i2c;
	const struct rtl9300_i2c_drv_data *drv_data = device_get_match_data(i2c->dev);
	struct i2c_adapter *adap = &chan->adap;
	struct device *dev = i2c->dev;
	u32 clock_freq;
	int ret;

	ret = of_property_read_u32(node, "clock-frequency", &clock_freq);
	if (ret)
		clock_freq = I2C_MAX_STANDARD_MODE_FREQ;

	chan->sda_num = sda_num;
	chan->ctrl = ctrl;
	ret = drv_data->config_clock(clock_freq, chan);
	if (ret)
		return ret;

	adap->owner = THIS_MODULE;
	adap->algo = &rtl9300_i2c_algo;
	adap->quirks = &rtl9300_i2c_quirks;
	adap->retries = 3;
	adap->dev.parent = dev;
	i2c_set_adapdata(adap, chan);
	adap->dev.of_node = node;
	if (i2c->num_ctrls > 1)
		snprintf(adap->name, sizeof(adap->name), "%s controller %u",
			 dev_name(dev), ctrl->id);
	else
		snprintf(adap->name, sizeof(adap->name), "%s SDA%d\n", dev_name(dev), sda_num);

	return devm_i2c_add_adapter(dev, adap);
}

static int rtl9300_i2c_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct rtl9300_i2c *i2c;
	const struct rtl9300_i2c_drv_data *drv_data;
	struct rtl9300_i2c_ctrl *ctrl;
	u32 scl_num, bus_num;
	int ret, i = 0;

	drv_data = device_get_match_data(dev);
	i2c = devm_kzalloc_flex(dev, *i2c, ctrls, drv_data->num_ctrls);
	if (!i2c)
		return -ENOMEM;
	i2c->num_ctrls = drv_data->num_ctrls;

	i2c->regmap = syscon_node_to_regmap(dev->parent->of_node);
	if (IS_ERR(i2c->regmap))
		return PTR_ERR(i2c->regmap);
	i2c->dev = dev;

	/* The syscon regmap uses switch-core-relative register offsets. */
	ret = device_property_read_u32(dev, "reg", &i2c->reg_base);
	if (ret)
		return ret;

	ret = device_property_read_u32(dev, "realtek,scl", &scl_num);
	if (ret || scl_num != 1)
		scl_num = 0;

	platform_set_drvdata(pdev, i2c);

	if (i2c->num_ctrls == 1 &&
	    device_get_child_node_count(dev) > drv_data->max_nchan)
		return dev_err_probe(dev, -EINVAL, "Too many channels\n");

	i2c->clk = devm_clk_get_optional_enabled(dev, NULL);
	if (IS_ERR(i2c->clk))
		return dev_err_probe(dev, PTR_ERR(i2c->clk), "Failed to enable i2c clock\n");

	if (i2c->num_ctrls == 1) {
		ret = rtl9300_i2c_add_ctrl(i2c, 0, scl_num);
		if (ret)
			return ret;
	} else {
		for_each_available_child_of_node_scoped(dev->of_node, child) {
			ret = of_property_read_u32(child, "reg", &bus_num);
			if (ret)
				return ret;

			ret = rtl9300_i2c_add_ctrl(i2c, bus_num, 0);
			if (ret)
				return ret;
		}
	}

	/* All controller state must outlive the adapters and their client devices. */
	for_each_available_child_of_node_scoped(dev->of_node, child) {
		struct rtl9300_i2c_chan *chan;

		ret = of_property_read_u32(child, "reg", &bus_num);
		if (ret)
			return ret;

		if (i2c->num_ctrls > 1) {
			if (bus_num >= i2c->num_ctrls || !i2c->ctrls[bus_num])
				return dev_err_probe(dev, -EINVAL,
						     "Controller %u was not initialized\n",
						     bus_num);
			ctrl = i2c->ctrls[bus_num];
			chan = &ctrl->chans[0];
			bus_num = 0;
		} else {
			ctrl = i2c->ctrls[0];
			chan = &ctrl->chans[i++];
		}

		ret = rtl9300_i2c_add_adapter(ctrl, chan, child, bus_num);
		if (ret)
			return ret;
	}

	return 0;
}

#define GLB_REG_FIELD(reg, msb, lsb)    \
	{ .field = REG_FIELD(reg, msb, lsb), .scope = REG_SCOPE_GLOBAL }
#define MST_REG_FIELD(reg, msb, lsb)    \
	{ .field = REG_FIELD(reg, msb, lsb), .scope = REG_SCOPE_CTRL }

static const struct rtl9300_i2c_drv_data rtl9300_i2c_drv_data = {
	.field_desc = {
		[F_MEM_ADDR]		= MST_REG_FIELD(RTL9300_I2C_MST_CTRL1, 8, 31),
		[F_SDA_OUT_SEL]		= MST_REG_FIELD(RTL9300_I2C_MST_CTRL1, 4, 6),
		[F_SCL_SEL]		= MST_REG_FIELD(RTL9300_I2C_MST_CTRL1, 3, 3),
		[F_RWOP]		= MST_REG_FIELD(RTL9300_I2C_MST_CTRL1, 2, 2),
		[F_I2C_FAIL]		= MST_REG_FIELD(RTL9300_I2C_MST_CTRL1, 1, 1),
		[F_I2C_TRIG]		= MST_REG_FIELD(RTL9300_I2C_MST_CTRL1, 0, 0),
		[F_RD_MODE]		= MST_REG_FIELD(RTL9300_I2C_MST_CTRL2, 15, 15),
		[F_DEV_ADDR]		= MST_REG_FIELD(RTL9300_I2C_MST_CTRL2, 8, 14),
		[F_DATA_WIDTH]		= MST_REG_FIELD(RTL9300_I2C_MST_CTRL2, 4, 7),
		[F_MEM_ADDR_WIDTH]	= MST_REG_FIELD(RTL9300_I2C_MST_CTRL2, 2, 3),
		[F_SCL_FREQ]		= MST_REG_FIELD(RTL9300_I2C_MST_CTRL2, 0, 1),
		[F_SDA_SEL]		= GLB_REG_FIELD(RTL9300_I2C_MST_GLB_CTRL, 0, 7),
		[F_BUSY]		= MST_REG_FIELD(RTL9300_I2C_MST_CTRL1, 0, 0),
	},
	.select_scl = rtl9300_i2c_select_scl,
	.config_chan = rtl9300_i2c_config_chan,
	.config_clock = rtl9300_i2c_config_clock,
	.misc_init = rtl9300_i2c_init,
	.rd_reg = RTL9300_I2C_MST_DATA_WORD0,
	.wd_reg = RTL9300_I2C_MST_DATA_WORD0,
	.num_ctrls = 1,
	.max_nchan = RTL9300_I2C_MUX_NCHAN,
	.max_data_len = RTL9300_I2C_MAX_DATA_LEN,
	.reg_addr_8bit_len = RTL9300_REG_ADDR_8BIT_LEN,
};

static const struct rtl9300_i2c_drv_data rtl9310_i2c_drv_data = {
	.field_desc = {
		[F_SCL_SEL]		= GLB_REG_FIELD(RTL9310_I2C_MST_IF_SEL, 12, 13),
		[F_SDA_SEL]		= GLB_REG_FIELD(RTL9310_I2C_MST_IF_SEL, 0, 11),
		[F_SCL_FREQ]		= MST_REG_FIELD(RTL9310_I2C_MST_CTRL, 30, 31),
		[F_DEV_ADDR]		= MST_REG_FIELD(RTL9310_I2C_MST_CTRL, 11, 17),
		[F_SDA_OUT_SEL]		= MST_REG_FIELD(RTL9310_I2C_MST_CTRL, 18, 21),
		[F_MEM_ADDR_WIDTH]	= MST_REG_FIELD(RTL9310_I2C_MST_CTRL, 9, 10),
		[F_DATA_WIDTH]		= MST_REG_FIELD(RTL9310_I2C_MST_CTRL, 5, 8),
		[F_RD_MODE]		= MST_REG_FIELD(RTL9310_I2C_MST_CTRL, 4, 4),
		[F_RWOP]		= MST_REG_FIELD(RTL9310_I2C_MST_CTRL, 2, 2),
		[F_I2C_FAIL]		= MST_REG_FIELD(RTL9310_I2C_MST_CTRL, 1, 1),
		[F_I2C_TRIG]		= MST_REG_FIELD(RTL9310_I2C_MST_CTRL, 0, 0),
		[F_MEM_ADDR]		= MST_REG_FIELD(RTL9310_I2C_MST_MEMADDR_CTRL, 0, 23),
		[F_BUSY]		= MST_REG_FIELD(RTL9310_I2C_MST_CTRL, 0, 0),
	},
	.select_scl = rtl9310_i2c_select_scl,
	.config_chan = rtl9300_i2c_config_chan,
	.config_clock = rtl9300_i2c_config_clock,
	.misc_init = rtl9300_i2c_init,
	.rd_reg = RTL9310_I2C_MST_DATA_CTRL,
	.wd_reg = RTL9310_I2C_MST_DATA_CTRL,
	.num_ctrls = 1,
	.max_nchan = RTL9310_I2C_MUX_NCHAN,
	.max_data_len = RTL9300_I2C_MAX_DATA_LEN,
	.reg_addr_8bit_len = RTL9300_REG_ADDR_8BIT_LEN,
};

static const struct rtl9300_i2c_drv_data rtl9330_i2c_drv_data = {
	.field_desc = {
		[F_CLK_DIV]		= MST_REG_FIELD(RTL9330_I2C_MST_CTRL, 18, 20),
		[F_DEV_ADDR]		= MST_REG_FIELD(RTL9330_I2C_MST_CTRL, 11, 17),
		[F_MEM_ADDR_WIDTH]	= MST_REG_FIELD(RTL9330_I2C_MST_CTRL, 9, 10),
		[F_DATA_WIDTH]		= MST_REG_FIELD(RTL9330_I2C_MST_CTRL, 5, 8),
		[F_RD_MODE]		= MST_REG_FIELD(RTL9330_I2C_MST_CTRL, 4, 4),
		[F_RWOP]		= MST_REG_FIELD(RTL9330_I2C_MST_CTRL, 2, 2),
		[F_I2C_FAIL]		= MST_REG_FIELD(RTL9330_I2C_MST_CTRL, 1, 1),
		[F_I2C_TRIG]		= MST_REG_FIELD(RTL9330_I2C_MST_CTRL, 0, 0),
		[F_BUSY]		= MST_REG_FIELD(RTL9330_I2C_MST_CTRL, 0, 0),
		[F_MEM_ADDR]		= MST_REG_FIELD(RTL9330_I2C_MST_MEMADDR_CTRL, 0, 23),
	},
	.config_chan = rtl9330_i2c_config_chan,
	.config_clock = rtl9330_i2c_config_clock,
	.misc_init = rtl9300_i2c_init,
	.rd_reg = RTL9330_I2C_MST_DATA,
	.wd_reg = RTL9330_I2C_MST_DATA,
	.num_ctrls = RTL9330_I2C_NUM_CTRLS,
	.ctrl_stride = RTL9330_I2C_MST_REG_STRIDE,
	.data_stride = RTL9330_I2C_MST_DATA_STRIDE,
	.max_nchan = 1,
	.max_data_len = RTL9300_I2C_MAX_DATA_LEN,
	.reg_addr_8bit_len = RTL9300_REG_ADDR_8BIT_LEN,
};

static const struct rtl9300_i2c_drv_data rtl9607_i2c_drv_data = {
	.field_desc = {
		[F_SCL_SEL]		= GLB_REG_FIELD(RTL9607_IO_MODE_EN, 13, 14),
		[F_EXT_SCK_5MS]		= MST_REG_FIELD(RTL9607_I2C_CONFIG, 26, 26),
		[F_DEV_ADDR]		= MST_REG_FIELD(RTL9607_I2C_CONFIG, 14, 20),
		[F_MEM_ADDR_WIDTH]	= MST_REG_FIELD(RTL9607_I2C_CONFIG, 12, 13),
		[F_DATA_WIDTH]		= MST_REG_FIELD(RTL9607_I2C_CONFIG, 10, 11),
		[F_CLK_DIV]		= MST_REG_FIELD(RTL9607_I2C_CONFIG, 0, 9),
		[F_I2C_FAIL]		= MST_REG_FIELD(RTL9607_I2C_IND_CMD, 3, 3),
		[F_BUSY]		= MST_REG_FIELD(RTL9607_I2C_IND_CMD, 2, 2),
		[F_RWOP]		= MST_REG_FIELD(RTL9607_I2C_IND_CMD, 1, 1),
		[F_I2C_TRIG]		= MST_REG_FIELD(RTL9607_I2C_IND_CMD, 0, 0),
		[F_MEM_ADDR]		= MST_REG_FIELD(RTL9607_I2C_IND_ADR, 0, 31),
	},
	.select_scl = rtl9310_i2c_select_scl,
	.config_chan = rtl9607_i2c_config_chan,
	.config_clock = rtl9607_i2c_config_clock,
	.misc_init = rtl9607_i2c_init,
	.rd_reg = RTL9607_I2C_IND_RD,
	.wd_reg = RTL9607_I2C_IND_WD,
	.num_ctrls = 1,
	.max_nchan = RTL9607_I2C_MUX_NCHAN,
	.max_data_len = RTL9607_I2C_MAX_DATA_LEN,
	.reg_addr_8bit_len = RTL9607_REG_ADDR_8BIT_LEN,
};

static const struct of_device_id i2c_rtl9300_dt_ids[] = {
	{ .compatible = "realtek,rtl9301-i2c", .data = &rtl9300_i2c_drv_data },
	{ .compatible = "realtek,rtl9302b-i2c", .data = &rtl9300_i2c_drv_data },
	{ .compatible = "realtek,rtl9302c-i2c", .data = &rtl9300_i2c_drv_data },
	{ .compatible = "realtek,rtl9303-i2c", .data = &rtl9300_i2c_drv_data },
	{ .compatible = "realtek,rtl9310-i2c", .data = &rtl9310_i2c_drv_data },
	{ .compatible = "realtek,rtl9311-i2c", .data = &rtl9310_i2c_drv_data },
	{ .compatible = "realtek,rtl9312-i2c", .data = &rtl9310_i2c_drv_data },
	{ .compatible = "realtek,rtl9313-i2c", .data = &rtl9310_i2c_drv_data },
	{ .compatible = "realtek,rtl9330-i2c", .data = &rtl9330_i2c_drv_data },
	{ .compatible = "realtek,rtl9607-i2c", .data = &rtl9607_i2c_drv_data },
	{}
};
MODULE_DEVICE_TABLE(of, i2c_rtl9300_dt_ids);

static struct platform_driver rtl9300_i2c_driver = {
	.probe = rtl9300_i2c_probe,
	.driver = {
		.name = "i2c-rtl9300",
		.of_match_table = i2c_rtl9300_dt_ids,
	},
};

module_platform_driver(rtl9300_i2c_driver);

MODULE_DESCRIPTION("RTL9300 I2C controller driver");
MODULE_LICENSE("GPL");
