// SPDX-License-Identifier: GPL-2.0
/*
 * CS-Lab Warp multifunction driver
 *
 * Copyright 2026 Paolo Pisati <p.pisati@gmail.com>
 *
 * The Warp 1260 is an A1200 trapdoor accelerator made by CS-Lab. Besides the
 * 68060 it carries an ARM co-processor which owns most of the peripherals,
 * and the IDE interface and RTG display controller, which the 68k drives
 * directly.
 *
 * This driver claims the Zorro device, talks to the co-processor over the
 * dual-port RAM to expose the board's configuration and telemetry in sysfs,
 * and hands the IDE window to pata_cswarp as an mfd cell.
 */

#include <linux/array_size.h>
#include <linux/bits.h>
#include <linux/completion.h>
#include <linux/device.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/jiffies.h>
#include <linux/kstrtox.h>
#include <linux/limits.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/types.h>

#include <linux/zorro.h>
#include <asm/amigaints.h>

#include <linux/mfd/core.h>

#include "warp-mfd.h"

/**
 * struct warp_mfd - per-board state
 * @dev:    the zorro device we hang off
 * @dpram:  mapped dual-port RAM, shared with the ARM co-processor
 * @reg_cr: mapped dual-port interrupt control register
 * @recv:   completed when the ARM acknowledges a message
 * @reply:  completed when the ARM has a reply waiting in @dpram
 * @lock:   serialises use of @dpram, which is one shared buffer
 */
struct warp_mfd {
	struct device		*dev;
	void __iomem		*dpram;
	void __iomem		*reg_cr;
	struct completion	recv;
	struct completion	reply;
	struct mutex		lock;	/* serialises @dpram */
};

static const struct mfd_cell warp_mfd_cells[] = {
	{
		.name		= "warp-pata",
		.num_resources  = 1,
		.resources	= (const struct resource []) {
			DEFINE_RES_MEM_NAMED(WARP_OFFSET_ATA, WARP_ATA_SIZE,
					     "pata"),
		}
	}
};

static irqreturn_t warp_irq(int irq, void *data)
{
	struct warp_mfd *warp = data;
	u32 cr = z_readl(warp->reg_cr);
	irqreturn_t ret = IRQ_NONE;

	/*
	 * More than one of these can be latched by the time we run - the ARM
	 * acknowledges and answers a GetDiag in quick succession - so test
	 * them all. Returning after the first would leave the others set and
	 * their waiter asleep until it times out.
	 */
	if (cr & DPREG_CR_MR_ARM) {
		z_writel(DPREG_CR_CLR | DPREG_CR_MR_ARM, warp->reg_cr);
		/* the ARM has taken the message out of the dual-port RAM */
		complete(&warp->recv);
		ret = IRQ_HANDLED;
	}

	if (cr & DPREG_CR_MP_68K) {
		z_writel(DPREG_CR_CLR | DPREG_CR_MP_68K, warp->reg_cr);
		/* the ARM has left a reply in the dual-port RAM */
		complete(&warp->reply);
		ret = IRQ_HANDLED;
	}

	if (cr & DPREG_CR_IF_ETHRX) {
		z_writel(DPREG_CR_CLR | DPREG_CR_IF_ETHRX, warp->reg_cr);
		/*
		 * Acknowledged only. There is no network driver behind this
		 * yet; the ARM stops re-raising it once the flag is cleared.
		 */
		ret = IRQ_HANDLED;
	}

	return ret;
}

/*
 * The AmigaOS library waits on SIGBREAKF_CTRL_C alongside the ARM's signal,
 * so a user can always break out of a stalled exchange. We have no such
 * escape from inside a sysfs store, so bound the wait instead - and stay
 * interruptible, which is the part of that behaviour worth keeping.
 */
#define WARP_MSG_TIMEOUT	msecs_to_jiffies(2000)

/* send a message to the ARM coprocessor, optionally waiting for a reply */
static int warp_send_msg(struct warp_mfd *warp, bool wait_reply)
{
	struct completion *done = wait_reply ? &warp->reply : &warp->recv;
	long ret;

	/* a previous exchange may have timed out and completed late */
	reinit_completion(done);

	/* enable 68k & ARM interrupts */
	z_writel(DPREG_CR_SET | DPREG_CR_IE_68K | DPREG_CR_IE_ARM, warp->reg_cr);

	/* send irq to ARM */
	z_writel(DPREG_CR_SET | DPREG_CR_MP_ARM, warp->reg_cr);

	/* wait for a reply, or just wait for a receiver ack */
	ret = wait_for_completion_interruptible_timeout(done,
							WARP_MSG_TIMEOUT);

	/* disable ARM & 68k interrupts */
	z_writel(DPREG_CR_CLR | DPREG_CR_IE_68K | DPREG_CR_IE_ARM, warp->reg_cr);

	if (ret < 0)
		return ret;
	if (!ret) {
		dev_err(warp->dev, "no answer from the ARM co-processor\n");
		return -ETIMEDOUT;
	}
	return 0;
}

/*
 * Submit one command frame and, when @rpl is given, collect the answer.
 */
static int warp_exec_cmd(struct warp_mfd *warp, const union warp_cmd *cmd,
			 union warp_reply *rpl)
{
	int ret;

	ret = mutex_lock_interruptible(&warp->lock);
	if (ret)
		return ret;

	z_memcpy_toio(warp->dpram, cmd, sizeof(*cmd));
	ret = warp_send_msg(warp, rpl);
	if (!ret && rpl)
		z_memcpy_fromio(rpl, warp->dpram, sizeof(*rpl));

	mutex_unlock(&warp->lock);
	return ret;
}

static int warp_get_status(struct warp_mfd *warp, union warp_reply *rpl)
{
	union warp_cmd *cmd;
	int ret;

	cmd = kzalloc_obj(*cmd);
	if (!cmd)
		return -ENOMEM;
	cmd->hdr.cmd = WARP_CMD_GET_DIAG;
	ret = warp_exec_cmd(warp, cmd, rpl);
	kfree(cmd);
	if (ret)
		return ret;

	/*
	 * The dual-port RAM still holds the last frame written to it. If the
	 * board answered something else - or did not answer and we picked up
	 * a stale completion - the bytes look like a perfectly good reading.
	 * The vendor library checks this on every command; so do we.
	 */
	if (rpl->hdr.rpl != WARP_RPL_DIAG) {
		dev_err(warp->dev, "unexpected reply %u, wanted a diag frame\n",
			rpl->hdr.rpl);
		return -EIO;
	}
	return 0;
}

/*
 * The board reports its sensors as IEEE-754 binary32: decode the
 * bit pattern by hand and carry the result as milli-units.
 */
static int warp_f32_to_milli(u32 bits)
{
	int exp = (bits >> 23) & 0xff;
	u32 frac = bits & GENMASK(22, 0);
	int shift = exp - 127 - 23;
	s64 v;

	/*
	 * inf, NaN, zero and subnormals all round to nothing useful here, and
	 * so does anything of 2^23 or more: that is already past what an int
	 * holds in milli-units, let alone what a sensor reports.
	 */
	if (exp == 0xff || exp == 0 || shift >= 0)
		return 0;
	if (shift <= -63)		/* smaller than a milli-unit */
		return 0;

	v = ((s64)(frac | BIT(23)) * 1000) >> -shift;
	if (v > INT_MAX)		/* a shift of -1 or -2 can still overflow */
		return 0;

	return (bits & BIT(31)) ? -(int)v : (int)v;
}

/* Render milli-units with @dec decimal places, rounded, as WarpDiag shows them. */
static int warp_print_milli(char *buf, int milli, unsigned int dec)
{
	unsigned int scale = (dec == 1) ? 100 : 10;
	unsigned int units = (dec == 1) ? 10 : 100;
	const char *sign = "";
	unsigned int v;

	if (milli < 0) {
		sign = "-";
		milli = -milli;
	}
	v = ((unsigned int)milli + scale / 2) / scale;

	return sysfs_emit(buf, "%s%u.%0*u\n", sign, v / units, dec, v % units);
}

#define warp_config_sensor_attr(name, field, dec)			\
static ssize_t name##_show(struct device *dev,				\
			   struct device_attribute *attr, char *buf)	\
{									\
	int ret;							\
	struct warp_mfd *warp = dev_get_drvdata(dev);			\
	union warp_reply *rpl;						\
									\
	rpl = kmalloc_obj(*rpl);					\
	if (!rpl)							\
		return -ENOMEM;						\
	ret = warp_get_status(warp, rpl);				\
	if (ret)							\
		goto out;						\
	ret = warp_print_milli(buf,					\
			       warp_f32_to_milli(rpl->diag.field), dec);\
out:									\
	kfree(rpl);							\
	return ret;							\
}									\
static DEVICE_ATTR_RO(name)

#define warp_config_uint_attr(name, field, format_string)		\
static ssize_t name##_show(struct device *dev,				\
			   struct device_attribute *attr, char *buf)	\
{									\
	int ret;							\
	struct warp_mfd *warp = dev_get_drvdata(dev);			\
	union warp_reply *rpl;						\
									\
	rpl = kmalloc_obj(*rpl);					\
	if (!rpl)							\
		return -ENOMEM;						\
	ret = warp_get_status(warp, rpl);				\
	if (ret)							\
		goto out;						\
	ret = sysfs_emit(buf, format_string "\n", rpl->diag.field);	\
out:									\
	kfree(rpl);							\
	return ret;							\
}									\
static DEVICE_ATTR_RO(name)

#define warp_config_string_attr(name, field)				\
static ssize_t name##_show(struct device *dev,				\
			   struct device_attribute *attr, char *buf)	\
{									\
	int ret;							\
	struct warp_mfd *warp = dev_get_drvdata(dev);			\
	union warp_reply *rpl;						\
									\
	rpl = kmalloc_obj(*rpl);					\
	if (!rpl)							\
		return -ENOMEM;						\
	ret = warp_get_status(warp, rpl);				\
	if (ret)							\
		goto out;						\
	ret = sysfs_emit(buf, "%.*s\n", (int)sizeof(rpl->diag.field),	\
			 rpl->diag.field);				\
out:									\
	kfree(rpl);							\
	return ret;							\
}									\
static DEVICE_ATTR_RO(name)

static ssize_t kickslot_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	int ret;
	struct warp_mfd *warp = dev_get_drvdata(dev);
	union warp_reply *rpl;

	rpl = kmalloc_obj(*rpl);
	if (!rpl)
		return -ENOMEM;
	ret = warp_get_status(warp, rpl);
	if (ret)
		goto out;
	ret = sysfs_emit(buf, "%u\n", rpl->diag.kickstart_nr);
out:
	kfree(rpl);
	return ret;
}

/*
 * WARNING:
 * changing softkick slot will initiate a forced reboot - your Amiga is not
 * crashing, it's the ARM MCU that is abruptly pulling the plug
 */
static ssize_t kickslot_store(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct warp_mfd *warp = dev_get_drvdata(dev);
	union warp_cmd *cmd;
	int ret;

	cmd = kzalloc_obj(*cmd);
	if (!cmd)
		return -ENOMEM;
	cmd->hdr.cmd = WARP_CMD_SELECT_KICK;
	ret = kstrtou8(buf, 10, &cmd->select_kick.kick_nr);
	if (ret)
		goto done;
	ret = warp_exec_cmd(warp, cmd, NULL);
done:
	kfree(cmd);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(kickslot);

warp_config_string_attr(boardname, board_name);
warp_config_uint_attr(fanspeedpercent, fan_percent, "%u");
warp_config_uint_attr(fmwver, fmw_ver, "%04X");
warp_config_uint_attr(hwver, hw_ver, "%04X");
/* board sensors: volts to 2 decimals, temperatures to 1, as WarpDiag shows them */
warp_config_sensor_attr(t60int, t60_internal, 1);
warp_config_sensor_attr(t60ext, t60_ntc, 1);
warp_config_sensor_attr(tarm, t_arm, 1);
warp_config_sensor_attr(vbatt, vbatt, 2);
warp_config_sensor_attr(vcc5v, vcc5v, 2);

static struct attribute *warp_attrs[] = {
	/* RO attr */
	&dev_attr_boardname.attr,
	&dev_attr_fanspeedpercent.attr,
	&dev_attr_fmwver.attr,
	&dev_attr_hwver.attr,
	&dev_attr_t60int.attr,
	&dev_attr_t60ext.attr,
	&dev_attr_tarm.attr,
	&dev_attr_vbatt.attr,
	&dev_attr_vcc5v.attr,
	/* RW attr */
	&dev_attr_kickslot.attr,
	NULL
};

ATTRIBUTE_GROUPS(warp);

static int warp_mfd_probe(struct zorro_dev *z,
			  const struct zorro_device_id *ent)
{
	unsigned long base = z->resource.start;
	struct warp_mfd *warp;
	int error;

	dev_info(&z->dev, "Warp at %pR\n", &z->resource);

	warp = devm_kzalloc(&z->dev, sizeof(*warp), GFP_KERNEL);
	if (!warp)
		return -ENOMEM;
	warp->dev = &z->dev;
	mutex_init(&warp->lock);
	init_completion(&warp->recv);
	init_completion(&warp->reply);
	zorro_set_drvdata(z, warp);

	if (!devm_request_mem_region(&z->dev, base + WARP_OFFSET_DPREG_CR,
				     sizeof(u32), "warp-mfd")) {
		dev_err(&z->dev, "cannot reserve the interrupt control register\n");
		return -EBUSY;
	}

	if (!devm_request_mem_region(&z->dev, base + WARP_OFFSET_DPRAM,
				     WARP_DPRAM_SIZE, "warp-mfd")) {
		dev_err(&z->dev, "cannot reserve the dual-port RAM window\n");
		return -EBUSY;
	}

	warp->dpram = devm_ioremap(&z->dev, base + WARP_OFFSET_DPRAM,
				   WARP_DPRAM_SIZE);
	warp->reg_cr = devm_ioremap(&z->dev, base + WARP_OFFSET_DPREG_CR,
				    sizeof(u32));
	if (!warp->dpram || !warp->reg_cr) {
		dev_err(&z->dev, "cannot map the dual-port RAM window\n");
		return -ENOMEM;
	}

	error = devm_request_irq(&z->dev, IRQ_AMIGA_PORTS, warp_irq,
				 IRQF_SHARED, "warp-mfd", warp);
	if (error) {
		dev_err(&z->dev, "cannot request irq %u\n", IRQ_AMIGA_PORTS);
		return error;
	}

	error = mfd_add_devices(&z->dev, z->dev.id, warp_mfd_cells,
				ARRAY_SIZE(warp_mfd_cells), &z->resource,
				0, NULL);
	if (error) {
		dev_err(&z->dev, "mfd_add_devices() failed %d\n", error);
		return error;
	}
	return 0;
}

static void warp_mfd_remove(struct zorro_dev *z)
{
	mfd_remove_devices(&z->dev);
}

static const struct zorro_device_id warp_mfd_ids[] = {
	{ .id = ZORRO_PROD_CSLAB_WARP_1260 },
	{ }
};
MODULE_DEVICE_TABLE(zorro, warp_mfd_ids);

static struct zorro_driver warp_mfd_driver = {
	.name		= "warp-mfd",
	.id_table	= warp_mfd_ids,
	.probe		= warp_mfd_probe,
	.remove		= warp_mfd_remove,
	.driver		= {
		.dev_groups	= warp_groups,
	},
};

static int __init warp_mfd_init(void)
{
	return zorro_register_driver(&warp_mfd_driver);
}

static void __exit warp_mfd_exit(void)
{
	zorro_unregister_driver(&warp_mfd_driver);
}

module_init(warp_mfd_init);
module_exit(warp_mfd_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Paolo Pisati <p.pisati@gmail.com>");
MODULE_DESCRIPTION("CS-Lab Warp multifunction driver");
