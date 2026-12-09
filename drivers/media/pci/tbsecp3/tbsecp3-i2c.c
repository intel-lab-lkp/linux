// SPDX-License-Identifier: GPL-2.0-only
/*
 * TBS ECP3 FPGA based PCIe cards driver: I2C masters
 *
 * Based on the out-of-tree tbsecp3 driver by Luis Alves and Turbosight
 * Technologies, and the TBS6812 driver by otya.
 */

#include <linux/bitfield.h>
#include <linux/interrupt.h>
#include <linux/minmax.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "tbsecp3.h"

/* Bytes carried by one command: 2 in the control word, 4 in the data word */
#define TBSECP3_I2C_WRITE_MAX	6
#define TBSECP3_I2C_READ_MAX	4

/* Baud rate setting of the original driver for the TBS6812 */
#define TBSECP3_I2C_SPEED	10

/*
 * Drop a command that timed out: the controller is reset by reading its
 * status, and a late interrupt for that command must not complete the next
 * one.
 */
static void tbsecp3_i2c_abort(struct tbsecp3_i2c *bus)
{
	struct tbsecp3_dev *dev = bus->dev;

	tbsecp3_write(dev, TBSECP3_INT_BASE, TBSECP3_I2C_IE(bus->nr), 0);
	tbsecp3_read(dev, bus->base, TBSECP3_I2C_STAT);
	synchronize_irq(dev->irq);
	reinit_completion(&bus->done);
	tbsecp3_write(dev, TBSECP3_INT_BASE, TBSECP3_I2C_IE(bus->nr), 1);
}

static int tbsecp3_i2c_xfer_msg(struct tbsecp3_i2c *bus, struct i2c_msg *msg)
{
	struct tbsecp3_dev *dev = bus->dev;
	bool read = msg->flags & I2C_M_RD;
	u16 xfer_max = read ? TBSECP3_I2C_READ_MAX : TBSECP3_I2C_WRITE_MAX;
	u16 remaining = msg->len;
	u8 *b = msg->buf;
	u32 start = TBSECP3_I2C_CTRL_START;
	u8 data[TBSECP3_I2C_WRITE_MAX];
	u32 ctrl, stat;
	u16 len;

	if (msg->flags & ~(I2C_M_RD | I2C_M_DMA_SAFE))
		return -EOPNOTSUPP;

	do {
		len = min(remaining, xfer_max);

		ctrl = start | FIELD_PREP(TBSECP3_I2C_CTRL_SIZE, len) |
		       FIELD_PREP(TBSECP3_I2C_CTRL_ADDR, msg->addr);
		if (read)
			ctrl |= TBSECP3_I2C_CTRL_READ;
		if (remaining <= xfer_max)
			ctrl |= TBSECP3_I2C_CTRL_STOP;

		if (!read) {
			memset(data, 0, sizeof(data));
			memcpy(data, b, len);
			b += len;
			ctrl |= FIELD_PREP(TBSECP3_I2C_CTRL_DATA0, data[0]) |
				FIELD_PREP(TBSECP3_I2C_CTRL_DATA1, data[1]);
			tbsecp3_write(dev, bus->base, TBSECP3_I2C_DATA,
				      get_unaligned_le32(&data[2]));
		}

		reinit_completion(&bus->done);
		tbsecp3_write(dev, bus->base, TBSECP3_I2C_CTRL, ctrl);
		if (!wait_for_completion_timeout(&bus->done, HZ)) {
			tbsecp3_i2c_abort(bus);
			dev_err(&dev->pci_dev->dev, "i2c transfer timeout\n");
			return -ETIMEDOUT;
		}

		stat = tbsecp3_read(dev, bus->base, TBSECP3_I2C_STAT);
		if (stat & TBSECP3_I2C_STAT_NACK) {
			dev_dbg(&dev->pci_dev->dev, "i2c nack (0x%08x)\n", stat);
			return -ENXIO;
		}

		if (read) {
			put_unaligned_le32(tbsecp3_read(dev, bus->base,
							TBSECP3_I2C_DATA),
					   data);
			memcpy(b, data, len);
			b += len;
		}

		start = 0;
		remaining -= len;
	} while (remaining);

	return 0;
}

/*
 * The controller ends every message with a STOP, so a combined message such
 * as a register read (a write followed by a read) is sent as two transfers,
 * STOP then START, instead of with a repeated START. This is how the original
 * driver accessed the CXD2857ER, which accepts it. I2C_AQ_NO_REP_START only
 * documents this: the I2C core does not reject combined messages for it.
 */
static int tbsecp3_i2c_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs,
			    int num)
{
	struct tbsecp3_i2c *bus = i2c_get_adapdata(adap);
	int i, ret = 0;

	mutex_lock(&bus->lock);

	/* clear the status */
	tbsecp3_read(bus->dev, bus->base, TBSECP3_I2C_STAT);

	for (i = 0; i < num; i++) {
		ret = tbsecp3_i2c_xfer_msg(bus, &msgs[i]);
		if (ret)
			break;
	}

	mutex_unlock(&bus->lock);

	return ret ? ret : num;
}

static u32 tbsecp3_i2c_functionality(struct i2c_adapter *adap)
{
	return I2C_FUNC_I2C | (I2C_FUNC_SMBUS_EMUL & ~I2C_FUNC_SMBUS_QUICK);
}

static const struct i2c_algorithm tbsecp3_i2c_algo = {
	.xfer = tbsecp3_i2c_xfer,
	.functionality = tbsecp3_i2c_functionality,
};

static const struct i2c_adapter_quirks tbsecp3_i2c_quirks = {
	.flags = I2C_AQ_NO_ZERO_LEN | I2C_AQ_NO_REP_START,
};

void tbsecp3_i2c_reg_init(struct tbsecp3_dev *dev)
{
	int i;

	for (i = 0; i < TBSECP3_I2C_BUSES; i++) {
		tbsecp3_write(dev, dev->i2c_bus[i].base, TBSECP3_I2C_BAUD,
			      TBSECP3_I2C_SPEED);
		tbsecp3_read(dev, dev->i2c_bus[i].base, TBSECP3_I2C_STAT);
		tbsecp3_write(dev, TBSECP3_INT_BASE, TBSECP3_I2C_IE(i), 1);
	}
}

/* Set up the controllers; their interrupt must be requested before use */
void tbsecp3_i2c_init(struct tbsecp3_dev *dev)
{
	struct tbsecp3_i2c *bus;
	int i;

	for (i = 0; i < TBSECP3_I2C_BUSES; i++) {
		bus = &dev->i2c_bus[i];
		bus->dev = dev;
		bus->nr = i;
		bus->base = TBSECP3_I2C_BASE(i);
		init_completion(&bus->done);
	}

	tbsecp3_i2c_reg_init(dev);
}

int tbsecp3_i2c_register(struct tbsecp3_dev *dev)
{
	struct device *pdev = &dev->pci_dev->dev;
	struct tbsecp3_i2c *bus;
	struct i2c_adapter *adap;
	int i, ret;

	for (i = 0; i < TBSECP3_I2C_BUSES; i++) {
		bus = &dev->i2c_bus[i];
		adap = &bus->i2c_adap;

		ret = devm_mutex_init(pdev, &bus->lock);
		if (ret)
			return ret;

		snprintf(adap->name, sizeof(adap->name), "tbsecp3 %s bus %d",
			 pci_name(dev->pci_dev), i);
		adap->owner = THIS_MODULE;
		adap->algo = &tbsecp3_i2c_algo;
		adap->quirks = &tbsecp3_i2c_quirks;
		adap->dev.parent = pdev;
		i2c_set_adapdata(adap, bus);

		ret = devm_i2c_add_adapter(pdev, adap);
		if (ret)
			return ret;
	}

	return 0;
}
