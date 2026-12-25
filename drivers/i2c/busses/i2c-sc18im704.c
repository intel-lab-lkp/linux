// SPDX-License-Identifier: GPL-2.0-only
/*
 * NXP SC18IM704 UART to I2C bus bridge
 *
 * Datasheet: https://www.nxp.com/docs/en/data-sheet/SC18IM704.pdf
 */

#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/driver.h>
#include <linux/i2c.h>
#include <linux/jiffies.h>
#include <linux/math64.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>
#include <linux/serdev.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/units.h>

#define SC18IM704_CMD_START		'S'
#define SC18IM704_CMD_STOP		'P'
#define SC18IM704_CMD_READ_REG		'R'
#define SC18IM704_CMD_WRITE_REG		'W'
#define SC18IM704_CMD_READ_GPIO		'I'
#define SC18IM704_CMD_WRITE_GPIO	'O'

#define SC18IM704_REG_BRG0		0x00
#define SC18IM704_REG_BRG1		0x01
#define SC18IM704_REG_PORT_CONF1	0x02
#define SC18IM704_REG_PORT_CONF2	0x03
#define SC18IM704_REG_IO_STATE		0x04
#define SC18IM704_REG_I2C_CLK_L		0x07
#define SC18IM704_REG_I2C_CLK_H		0x08
#define SC18IM704_REG_I2C_STAT		0x0a

#define SC18IM704_STAT_OK		0xf0
#define SC18IM704_STAT_NACK_ADDR	0xf1
#define SC18IM704_STAT_NACK_DATA	0xf2
#define SC18IM704_STAT_TIMEOUT		0xf8

/* baud = BRG_CLK / (16 + BRG) */
#define SC18IM704_BRG_CLK		7372800
#define SC18IM704_RESET_BAUD		9600

/* f_scl = I2C_CLK / (8 * I2CClk) */
#define SC18IM704_I2C_CLK		(15 * HZ_PER_MHZ)
#define SC18IM704_I2C_CLK_MIN		5
#define SC18IM704_I2C_CLK_MAX		255
#define SC18IM704_I2C_CLK_RESET		19
#define SC18IM704_I2C_HZ_MIN		DIV_ROUND_UP(SC18IM704_I2C_CLK, \
						     8 * SC18IM704_I2C_CLK_MAX)

/* two PortConf bits per GPIO: 0x input, 10 push-pull, 11 open-drain */
#define SC18IM704_NGPIO			8
#define SC18IM704_GPIO_CONF_MASK	0x3
#define SC18IM704_GPIO_CONF_IN		0x1
#define SC18IM704_GPIO_CONF_OUT		0x2
#define SC18IM704_GPIO_SHIFT(off)	(2 * (off))

#define SC18IM704_FIFO_SIZE		256
#define SC18IM704_STARTUP_MS		100
#define SC18IM704_CMD_TIMEOUT_MS	700
/* a long line on a serial console can delay a reply by almost 100 ms */
#define SC18IM704_TIMEOUT_MARGIN_MS	200
/* an I2C write measured up to 900 us per byte, more at higher baud rates */
#define SC18IM704_WRITE_BYTE_US		1000

/* the standard rates the baud rate generator divides exactly, fastest first */
static const unsigned int sc18im704_bauds[] = {
	460800, 230400, 115200, 57600, 38400, 19200, 9600,
};

static const u8 sc18im704_stat_cmd[] = {
	SC18IM704_CMD_READ_REG, SC18IM704_REG_I2C_STAT, SC18IM704_CMD_STOP,
};

struct sc18im704 {
	struct serdev_device *serdev;
	struct i2c_adapter adap;
	struct gpio_chip gc;
	unsigned int baud;
	unsigned int i2c_hz;

	/* serialises commands and the GPIO register shadows */
	struct mutex lock;
	u16 gpio_conf;
	u8 gpio_out;

	/* protects the rx_* fields against the serdev receive path */
	spinlock_t rx_lock;
	struct completion rx_done;
	size_t rx_len;
	size_t rx_want;
	u8 rx_buf[SC18IM704_FIFO_SIZE + 1];
	u8 tx_buf[SC18IM704_FIFO_SIZE];
};

static size_t sc18im704_receive_buf(struct serdev_device *serdev,
				    const u8 *buf, size_t count)
{
	struct sc18im704 *priv = serdev_device_get_drvdata(serdev);
	size_t n;

	spin_lock(&priv->rx_lock);
	n = min(count, priv->rx_want - priv->rx_len);
	memcpy(priv->rx_buf + priv->rx_len, buf, n);
	priv->rx_len += n;
	if (n && priv->rx_len == priv->rx_want)
		complete(&priv->rx_done);
	spin_unlock(&priv->rx_lock);

	return count;
}

static const struct serdev_device_ops sc18im704_serdev_ops = {
	.receive_buf = sc18im704_receive_buf,
	.write_wakeup = serdev_device_write_wakeup,
};

static unsigned long sc18im704_timeout(struct sc18im704 *priv,
				       size_t uart_bytes, size_t i2c_bytes,
				       size_t wr_bytes)
{
	u64 us = div_u64((u64)uart_bytes * 10 * USEC_PER_SEC, priv->baud) +
		 div_u64((u64)i2c_bytes * 9 * USEC_PER_SEC, priv->i2c_hz) +
		 (u64)wr_bytes * SC18IM704_WRITE_BYTE_US;

	return usecs_to_jiffies(2 * us) +
	       msecs_to_jiffies(SC18IM704_TIMEOUT_MARGIN_MS);
}

static void sc18im704_arm(struct sc18im704 *priv, size_t rx_want)
{
	spin_lock(&priv->rx_lock);
	priv->rx_len = 0;
	priv->rx_want = rx_want;
	reinit_completion(&priv->rx_done);
	spin_unlock(&priv->rx_lock);
}

/* Returns the number of bytes received and stops receiving. */
static size_t sc18im704_wait(struct sc18im704 *priv, unsigned long timeout)
{
	size_t len;

	wait_for_completion_timeout(&priv->rx_done, timeout);

	spin_lock(&priv->rx_lock);
	len = priv->rx_len;
	priv->rx_want = len;
	spin_unlock(&priv->rx_lock);

	return len;
}

static int sc18im704_stat_to_errno(u8 stat)
{
	switch (stat) {
	case SC18IM704_STAT_OK:
		return 0;
	case SC18IM704_STAT_NACK_ADDR:
		return -ENXIO;
	case SC18IM704_STAT_NACK_DATA:
		return -EIO;
	case SC18IM704_STAT_TIMEOUT:
		return -ETIMEDOUT;
	default:
		return -EPROTO;
	}
}

/*
 * Wait out the bridge's command timeout, so that the remains of a command or
 * its reply cannot mix with the next one, and return @err.
 */
static int sc18im704_resync(struct sc18im704 *priv, int err)
{
	sc18im704_arm(priv, 0);
	msleep(SC18IM704_CMD_TIMEOUT_MS);

	return err;
}

static int sc18im704_check_stat(struct sc18im704 *priv, u8 stat)
{
	int ret = sc18im704_stat_to_errno(stat);

	return ret == -EPROTO ? sc18im704_resync(priv, ret) : ret;
}

/*
 * Send @tx and collect up to @rx_want bytes into priv->rx_buf.
 * Returns the number of bytes received or a negative error code.
 */
static int sc18im704_xchg(struct sc18im704 *priv, const u8 *tx, size_t tx_len,
			  size_t rx_want, unsigned long timeout)
{
	ssize_t ret;

	sc18im704_arm(priv, rx_want);

	ret = serdev_device_write(priv->serdev, tx, tx_len, timeout);
	if (ret < 0) {
		sc18im704_arm(priv, 0);
		return ret;
	}
	if (ret != tx_len)
		return sc18im704_resync(priv, -ETIMEDOUT);

	if (!rx_want)
		return 0;

	return sc18im704_wait(priv, timeout);
}

static int sc18im704_read_stat(struct sc18im704 *priv)
{
	size_t len = sizeof(sc18im704_stat_cmd);
	int ret;

	ret = sc18im704_xchg(priv, sc18im704_stat_cmd, len, 1,
			     sc18im704_timeout(priv, len + 1, 0, 0));
	if (ret < 0)
		return ret;
	if (ret != 1)
		return sc18im704_resync(priv, -ETIMEDOUT);
	if (sc18im704_stat_to_errno(priv->rx_buf[0]) == -EPROTO)
		return sc18im704_resync(priv, -EPROTO);

	return priv->rx_buf[0];
}

/* Send a command; once it is out, the bridge executes it. */
static int sc18im704_send(struct sc18im704 *priv, const u8 *cmd, size_t len)
{
	return sc18im704_xchg(priv, cmd, len, 0,
			      sc18im704_timeout(priv, len, 0, 0));
}

/* Return once the bridge has executed the commands sent before. */
static int sc18im704_sync(struct sc18im704 *priv)
{
	/* the bridge answers in order, so the reply follows the commands */
	int ret = sc18im704_read_stat(priv);

	return ret < 0 ? ret : 0;
}

static int sc18im704_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs,
			  int num)
{
	struct sc18im704 *priv = i2c_get_adapdata(adap);
	size_t tx_len = 0, rx_len = 0, i2c_bytes = 0, wr_bytes = 0, off = 0;
	u8 *tx = priv->tx_buf;
	int i, ret;

	guard(mutex)(&priv->lock);

	for (i = 0; i < num; i++) {
		struct i2c_msg *msg = &msgs[i];
		bool rd = msg->flags & I2C_M_RD;

		/* SMBus emulation passes I2C_CLIENT_PEC on and adds the PEC itself */
		if (msg->flags & ~(I2C_M_RD | I2C_M_DMA_SAFE | I2C_CLIENT_PEC))
			return -EOPNOTSUPP;

		/* the bridge only repeats a START after a write */
		if (rd && i != num - 1)
			return -EOPNOTSUPP;

		/* START, address, length, data, the final STOP and the status read */
		if (tx_len + 3 + (rd ? 0 : msg->len) + 1 +
		    sizeof(sc18im704_stat_cmd) > SC18IM704_FIFO_SIZE ||
		    rx_len + (rd ? msg->len : 0) > SC18IM704_FIFO_SIZE)
			return -EOPNOTSUPP;

		tx[tx_len++] = SC18IM704_CMD_START;
		tx[tx_len++] = i2c_8bit_addr_from_msg(msg);
		tx[tx_len++] = msg->len;
		if (rd) {
			rx_len += msg->len;
		} else {
			memcpy(tx + tx_len, msg->buf, msg->len);
			tx_len += msg->len;
			wr_bytes += msg->len;
		}
		i2c_bytes += msg->len + 1;
	}
	tx[tx_len++] = SC18IM704_CMD_STOP;
	memcpy(tx + tx_len, sc18im704_stat_cmd, sizeof(sc18im704_stat_cmd));
	tx_len += sizeof(sc18im704_stat_cmd);

	ret = sc18im704_xchg(priv, tx, tx_len, rx_len + 1,
			     sc18im704_timeout(priv, tx_len + rx_len + 1,
					       i2c_bytes, wr_bytes));
	if (ret < 0)
		return ret;
	if (ret == rx_len + 1)
		ret = sc18im704_check_stat(priv, priv->rx_buf[rx_len]);
	else if (ret == 1 && priv->rx_buf[0] != SC18IM704_STAT_OK)
		/* a failed transfer returns no data, only the status byte */
		ret = sc18im704_check_stat(priv, priv->rx_buf[0]);
	else
		ret = sc18im704_resync(priv, -ETIMEDOUT);
	if (ret)
		return ret;

	for (i = 0; i < num; i++) {
		if (!(msgs[i].flags & I2C_M_RD))
			continue;
		memcpy(msgs[i].buf, priv->rx_buf + off, msgs[i].len);
		off += msgs[i].len;
	}

	return num;
}

static u32 sc18im704_func(struct i2c_adapter *adap)
{
	return I2C_FUNC_I2C | (I2C_FUNC_SMBUS_EMUL & ~I2C_FUNC_SMBUS_QUICK);
}

static const struct i2c_algorithm sc18im704_algo = {
	.xfer = sc18im704_xfer,
	.functionality = sc18im704_func,
};

static const struct i2c_adapter_quirks sc18im704_quirks = {
	.flags = I2C_AQ_NO_ZERO_LEN,
	.max_read_len = SC18IM704_FIFO_SIZE - 1,
	.max_write_len = SC18IM704_FIFO_SIZE - 4 - sizeof(sc18im704_stat_cmd),
};

static int sc18im704_gpio_read_port(struct sc18im704 *priv)
{
	static const u8 cmd[] = { SC18IM704_CMD_READ_GPIO, SC18IM704_CMD_STOP };
	int ret;

	ret = sc18im704_xchg(priv, cmd, sizeof(cmd), 1,
			     sc18im704_timeout(priv, sizeof(cmd) + 1, 0, 0));
	if (ret < 0)
		return ret;

	return ret == 1 ? priv->rx_buf[0] : sc18im704_resync(priv, -ETIMEDOUT);
}

static int sc18im704_gpio_write_port(struct sc18im704 *priv, u8 out)
{
	u8 cmd[] = { SC18IM704_CMD_WRITE_GPIO, out, SC18IM704_CMD_STOP };
	int ret;

	ret = sc18im704_send(priv, cmd, sizeof(cmd));
	if (ret)
		return ret;

	priv->gpio_out = out;

	return sc18im704_sync(priv);
}

static int sc18im704_gpio_write_conf(struct sc18im704 *priv, unsigned int off,
				     u8 conf, u8 out)
{
	unsigned int shift = SC18IM704_GPIO_SHIFT(off);
	u16 gpio_conf = (priv->gpio_conf & ~(SC18IM704_GPIO_CONF_MASK << shift)) |
			conf << shift;
	/* the output latch is written before the pin turns into an output */
	u8 cmd[] = {
		SC18IM704_CMD_WRITE_REG,
		SC18IM704_REG_IO_STATE, out,
		off < 4 ? SC18IM704_REG_PORT_CONF1 : SC18IM704_REG_PORT_CONF2,
		off < 4 ? gpio_conf & 0xff : gpio_conf >> 8,
		SC18IM704_CMD_STOP,
	};
	int ret;

	ret = sc18im704_send(priv, cmd, sizeof(cmd));
	if (ret)
		return ret;

	priv->gpio_conf = gpio_conf;
	priv->gpio_out = out;

	return sc18im704_sync(priv);
}

static int sc18im704_gpio_get_direction(struct gpio_chip *gc, unsigned int off)
{
	struct sc18im704 *priv = gpiochip_get_data(gc);

	guard(mutex)(&priv->lock);

	if ((priv->gpio_conf >> SC18IM704_GPIO_SHIFT(off)) & SC18IM704_GPIO_CONF_OUT)
		return GPIO_LINE_DIRECTION_OUT;

	return GPIO_LINE_DIRECTION_IN;
}

static int sc18im704_gpio_direction_input(struct gpio_chip *gc,
					  unsigned int off)
{
	struct sc18im704 *priv = gpiochip_get_data(gc);

	guard(mutex)(&priv->lock);

	return sc18im704_gpio_write_conf(priv, off, SC18IM704_GPIO_CONF_IN,
					 priv->gpio_out);
}

static int sc18im704_gpio_direction_output(struct gpio_chip *gc,
					   unsigned int off, int val)
{
	struct sc18im704 *priv = gpiochip_get_data(gc);
	u8 out;

	guard(mutex)(&priv->lock);

	out = val ? priv->gpio_out | BIT(off) : priv->gpio_out & ~BIT(off);

	return sc18im704_gpio_write_conf(priv, off, SC18IM704_GPIO_CONF_OUT, out);
}

static int sc18im704_gpio_get(struct gpio_chip *gc, unsigned int off)
{
	struct sc18im704 *priv = gpiochip_get_data(gc);
	int ret;

	guard(mutex)(&priv->lock);

	ret = sc18im704_gpio_read_port(priv);
	if (ret < 0)
		return ret;

	return !!(ret & BIT(off));
}

static int sc18im704_gpio_get_multiple(struct gpio_chip *gc,
				       unsigned long *mask, unsigned long *bits)
{
	struct sc18im704 *priv = gpiochip_get_data(gc);
	int ret;

	guard(mutex)(&priv->lock);

	ret = sc18im704_gpio_read_port(priv);
	if (ret < 0)
		return ret;

	*bits = ret & *mask;

	return 0;
}

static int sc18im704_gpio_set(struct gpio_chip *gc, unsigned int off, int val)
{
	struct sc18im704 *priv = gpiochip_get_data(gc);

	guard(mutex)(&priv->lock);

	return sc18im704_gpio_write_port(priv, val ? priv->gpio_out | BIT(off) :
						     priv->gpio_out & ~BIT(off));
}

static int sc18im704_gpio_set_multiple(struct gpio_chip *gc,
				       unsigned long *mask, unsigned long *bits)
{
	struct sc18im704 *priv = gpiochip_get_data(gc);

	guard(mutex)(&priv->lock);

	return sc18im704_gpio_write_port(priv, (priv->gpio_out & ~*mask) |
					       (*bits & *mask));
}

static int sc18im704_gpio_init(struct sc18im704 *priv)
{
	static const u8 cmd[] = {
		SC18IM704_CMD_READ_REG,
		SC18IM704_REG_PORT_CONF1,
		SC18IM704_REG_PORT_CONF2,
		SC18IM704_REG_IO_STATE,
		SC18IM704_CMD_STOP,
	};
	struct device *dev = &priv->serdev->dev;
	struct gpio_chip *gc = &priv->gc;
	int ret;

	ret = sc18im704_xchg(priv, cmd, sizeof(cmd), 3,
			     sc18im704_timeout(priv, sizeof(cmd) + 3, 0, 0));
	if (ret < 0)
		return ret;
	if (ret != 3)
		return sc18im704_resync(priv, -ETIMEDOUT);

	priv->gpio_conf = priv->rx_buf[0] | priv->rx_buf[1] << 8;
	priv->gpio_out = priv->rx_buf[2];

	gc->label = dev_name(dev);
	gc->parent = dev;
	gc->owner = THIS_MODULE;
	gc->base = -1;
	gc->ngpio = SC18IM704_NGPIO;
	gc->can_sleep = true;
	gc->get_direction = sc18im704_gpio_get_direction;
	gc->direction_input = sc18im704_gpio_direction_input;
	gc->direction_output = sc18im704_gpio_direction_output;
	gc->get = sc18im704_gpio_get;
	gc->get_multiple = sc18im704_gpio_get_multiple;
	gc->set = sc18im704_gpio_set;
	gc->set_multiple = sc18im704_gpio_set_multiple;

	return devm_gpiochip_add_data(dev, gc, priv);
}

static void sc18im704_set_host_baud(struct sc18im704 *priv, unsigned int baud)
{
	serdev_device_set_baudrate(priv->serdev, baud);
	priv->baud = baud;
}

static int sc18im704_set_baud(struct sc18im704 *priv, unsigned int baud)
{
	u16 brg = SC18IM704_BRG_CLK / baud - 16;
	u8 cmd[] = {
		SC18IM704_CMD_WRITE_REG,
		SC18IM704_REG_BRG0, brg & 0xff,
		SC18IM704_REG_BRG1, brg >> 8,
		SC18IM704_CMD_STOP,
	};
	int ret;

	ret = sc18im704_send(priv, cmd, sizeof(cmd));
	if (ret)
		return ret;

	serdev_device_wait_until_sent(priv->serdev,
				      sc18im704_timeout(priv, sizeof(cmd), 0, 0));
	sc18im704_set_host_baud(priv, baud);

	return 0;
}

static int sc18im704_set_i2c_clk(struct sc18im704 *priv, u8 clk)
{
	u8 cmd[] = {
		SC18IM704_CMD_WRITE_REG,
		SC18IM704_REG_I2C_CLK_L, clk,
		SC18IM704_REG_I2C_CLK_H, 0,
		SC18IM704_CMD_STOP,
	};
	int ret;

	ret = sc18im704_send(priv, cmd, sizeof(cmd));
	if (ret)
		return ret;

	priv->i2c_hz = SC18IM704_I2C_CLK / (8 * clk);

	return sc18im704_sync(priv);
}

static int sc18im704_connect(struct sc18im704 *priv, struct gpio_desc *reset,
			     unsigned int baud)
{
	struct device *dev = &priv->serdev->dev;
	int ret;

	sc18im704_set_host_baud(priv, SC18IM704_RESET_BAUD);

	if (reset) {
		sc18im704_arm(priv, 2);
		fsleep(10);
		gpiod_set_value_cansleep(reset, 0);
		if (sc18im704_wait(priv, msecs_to_jiffies(SC18IM704_STARTUP_MS)) != 2 ||
		    memcmp(priv->rx_buf, "OK", 2))
			return dev_err_probe(dev, -ENODEV, "no OK after reset\n");
	} else if (sc18im704_read_stat(priv) < 0) {
		/* still running at the rate a previous probe set */
		sc18im704_set_host_baud(priv, baud);
	}

	if (priv->baud != baud) {
		ret = sc18im704_set_baud(priv, baud);
		if (ret)
			return ret;
	}

	ret = sc18im704_read_stat(priv);
	if (ret < 0)
		return dev_err_probe(dev, ret, "no response at %u baud\n",
				     priv->baud);

	return 0;
}

static void sc18im704_assert_reset(void *reset)
{
	gpiod_set_value_cansleep(reset, 1);
}

static int sc18im704_probe(struct serdev_device *serdev)
{
	struct device *dev = &serdev->dev;
	u32 baud, max_baud = sc18im704_bauds[0];
	u32 i2c_hz = I2C_MAX_STANDARD_MODE_FREQ;
	struct gpio_desc *reset;
	struct sc18im704 *priv;
	unsigned int clk, i;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->serdev = serdev;
	priv->baud = SC18IM704_RESET_BAUD;
	priv->i2c_hz = SC18IM704_I2C_CLK / (8 * SC18IM704_I2C_CLK_RESET);
	ret = devm_mutex_init(dev, &priv->lock);
	if (ret)
		return ret;
	spin_lock_init(&priv->rx_lock);
	init_completion(&priv->rx_done);
	serdev_device_set_drvdata(serdev, priv);
	serdev_device_set_client_ops(serdev, &sc18im704_serdev_ops);

	device_property_read_u32(dev, "max-speed", &max_baud);
	for (i = 0; i < ARRAY_SIZE(sc18im704_bauds); i++)
		if (sc18im704_bauds[i] <= max_baud)
			break;
	if (i == ARRAY_SIZE(sc18im704_bauds))
		return dev_err_probe(dev, -EINVAL, "unsupported max-speed %u\n",
				     max_baud);
	baud = sc18im704_bauds[i];

	device_property_read_u32(dev, "clock-frequency", &i2c_hz);
	if (i2c_hz < SC18IM704_I2C_HZ_MIN || i2c_hz > I2C_MAX_FAST_MODE_FREQ)
		return dev_err_probe(dev, -EINVAL,
				     "unsupported clock-frequency %u\n", i2c_hz);
	clk = DIV_ROUND_UP(SC18IM704_I2C_CLK, 8 * i2c_hz);
	clk = max(clk, SC18IM704_I2C_CLK_MIN);

	reset = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(reset))
		return dev_err_probe(dev, PTR_ERR(reset), "failed to get reset\n");

	ret = devm_regulator_get_enable(dev, "vdd");
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable vdd\n");
	/* the supply may just have come up: let the power-on greeting go by */
	if (!reset)
		msleep(SC18IM704_STARTUP_MS);

	if (reset) {
		/* reassert reset before vdd is switched off */
		ret = devm_add_action_or_reset(dev, sc18im704_assert_reset, reset);
		if (ret)
			return ret;
	}

	ret = devm_serdev_device_open(dev, serdev);
	if (ret)
		return ret;

	serdev_device_set_flow_control(serdev, false);
	ret = serdev_device_set_parity(serdev, SERDEV_PARITY_NONE);
	if (ret)
		return ret;

	ret = sc18im704_connect(priv, reset, baud);
	if (ret)
		return ret;

	ret = sc18im704_set_i2c_clk(priv, clk);
	if (ret)
		return ret;

	ret = sc18im704_gpio_init(priv);
	if (ret)
		return ret;

	priv->adap.owner = THIS_MODULE;
	priv->adap.algo = &sc18im704_algo;
	priv->adap.quirks = &sc18im704_quirks;
	priv->adap.dev.parent = dev;
	device_set_node(&priv->adap.dev, dev_fwnode(dev));
	snprintf(priv->adap.name, sizeof(priv->adap.name), "SC18IM704 at %s",
		 dev_name(dev));
	i2c_set_adapdata(&priv->adap, priv);

	return devm_i2c_add_adapter(dev, &priv->adap);
}

static const struct of_device_id sc18im704_of_match[] = {
	{ .compatible = "nxp,sc18im704" },
	{ }
};
MODULE_DEVICE_TABLE(of, sc18im704_of_match);

static struct serdev_device_driver sc18im704_driver = {
	.probe = sc18im704_probe,
	.driver = {
		.name = "i2c-sc18im704",
		.of_match_table = sc18im704_of_match,
	},
};
module_serdev_device_driver(sc18im704_driver);

MODULE_DESCRIPTION("NXP SC18IM704 UART to I2C bus bridge");
MODULE_LICENSE("GPL");
