/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Intel Timed I/O PPS Shared Definitions
 *
 * Copyright (C) 2026 Intel Corporation
 */

#ifndef _PPS_TIO_H
#define _PPS_TIO_H

#include <linux/auxiliary_bus.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/device.h>
#include <linux/io-64-nonatomic-hi-lo.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>

#define TIOCTL			0x00
#define TIOCOMPV		0x10
#define TIOTCV			0x20
#define TIOECCV			0x28
#define TIOEC			0x30

#define TIOCTL_EN		BIT(0)
#define TIOCTL_DIR		BIT(1)
#define TIOCTL_EP		GENMASK(3, 2)
#define TIOCTL_EP_RISING_EDGE	FIELD_PREP(TIOCTL_EP, 0)
#define TIOCTL_EP_FALLING_EDGE	FIELD_PREP(TIOCTL_EP, 1)
#define TIOCTL_EP_TOGGLE_EDGE	FIELD_PREP(TIOCTL_EP, 2)

enum tio_state {
	TIO_IDLE,
	TIO_GENERATING,
	TIO_CAPTURING,
};

struct pps_tio_client;

struct pps_tio {
	struct device *dev;
	void __iomem *base;
	struct mutex mutex;
	spinlock_t lock;
	enum tio_state state;
	bool removing;
	bool capture_falling;
	struct pps_tio_client *client;
	struct auxiliary_device *generator;
	struct auxiliary_device *capture;
	int id;
};

void pps_tio_disable(struct pps_tio *tio);
void pps_tio_configure(struct pps_tio *tio, enum tio_state state);

#endif
