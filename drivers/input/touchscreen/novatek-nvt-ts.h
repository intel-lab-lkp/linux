/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Novatek NVT touchscreen controller - shared definitions
 *
 * The controllers supported by this driver expose a flat register space and
 * one touch event packet format; buses only differ in register read framing.
 */

#ifndef _NOVATEK_NVT_TS_H
#define _NOVATEK_NVT_TS_H

#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/input/touchscreen.h>
#include <linux/regulator/consumer.h>
#include <linux/types.h>

#define NVT_TS_TOUCH_START		0x00
#define NVT_TS_TOUCH_SIZE		6

#define NVT_TS_PARAMETERS_START		0x78
/* These are offsets from NVT_TS_PARAMETERS_START */
#define NVT_TS_PARAMS_WIDTH		0x04
#define NVT_TS_PARAMS_HEIGHT		0x06
#define NVT_TS_PARAMS_MAX_TOUCH		0x09
#define NVT_TS_PARAMS_MAX_BUTTONS	0x0a
#define NVT_TS_PARAMS_IRQ_TYPE		0x0b
#define NVT_TS_PARAMS_CHIP_ID		0x0e
#define NVT_TS_PARAMS_SIZE		0x0f

#define NVT_TS_MAX_TOUCHES		10
#define NVT_TS_MAX_SIZE			4096

/* NT36xxx touch report: 108 bytes, checksum at 64 covers the first 64 */
#define NVT_TS_NT36XXX_PACKET_SIZE	108
#define NVT_TS_NT36XXX_CHECKSUM		64

/* Large enough for every packet this driver reads */
#define NVT_TS_MAX_PACKET		NVT_TS_NT36XXX_PACKET_SIZE

#define NVT_TS_TOUCH_INVALID		0xff
#define NVT_TS_TOUCH_SLOT_SHIFT		3
#define NVT_TS_TOUCH_TYPE_MASK		GENMASK(2, 0)
#define NVT_TS_TOUCH_NEW		1
#define NVT_TS_TOUCH_UPDATE		2
#define NVT_TS_TOUCH_RELEASE		3

struct nvt_ts_data;

/**
 * struct nvt_ts_bus_ops - transport specific operations
 * @read: read @count bytes of the controller into @buf
 * @write: write @count bytes from @buf, the first byte of @buf being the
 *	   register address with bit 7 set; optional, only bus attachments
 *	   that can upload firmware implement it
 *
 * The controller exposes a flat register space; transports differ only in
 * how a register read is framed on the wire.
 */
struct nvt_ts_bus_ops {
	int (*read)(struct nvt_ts_data *data, u8 reg, u8 *buf, size_t count);
	int (*write)(struct nvt_ts_data *data, const u8 *buf, size_t count);
};

/**
 * struct nvt_ts_chip_data - per controller variant data
 * @chip_id: chip id expected in the parameter block, 0 when the controller
 *	     has no parameter block at all
 * @max_touches: touch slots, used when there is no parameter block
 * @reports_width: the packets of this controller carry the contact width
 * @report_touches: decode one touch packet into input events
 */
struct nvt_ts_chip_data {
	u8 chip_id;
	unsigned int max_touches;
	bool reports_width;
	int (*report_touches)(struct nvt_ts_data *data);
};

struct nvt_ts_data {
	struct device *dev;
	const struct nvt_ts_bus_ops *bus_ops;
	const struct nvt_ts_chip_data *chip;
	struct input_dev *input;
	int irq;
	struct gpio_desc *reset_gpio;
	struct regulator_bulk_data regulators[2];
	struct touchscreen_properties prop;
	const char *firmware_name;
	int max_touches;
	bool powered;		/* regulators on, controller out of reset */
	u8 buf[NVT_TS_MAX_PACKET];
};

int nvt_ts_probe(struct device *dev, const struct nvt_ts_bus_ops *bus_ops,
		 const struct nvt_ts_chip_data *chip, int irq,
		 unsigned int bustype, const char *name);

int nvt_ts_suspend(struct device *dev);
int nvt_ts_resume(struct device *dev);

extern const struct nvt_ts_chip_data nvt_nt11205_ts_data;
extern const struct nvt_ts_chip_data nvt_nt36672a_ts_data;
extern const struct nvt_ts_chip_data nvt_nt36536_ts_data;

#endif /* _NOVATEK_NVT_TS_H */
