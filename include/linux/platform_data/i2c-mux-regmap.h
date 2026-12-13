/* SPDX-License-Identifier: BSD-3-Clause OR GPL-2.0 */
/*
 * Regmap I2C mux driver
 *
 * Copyright (C) 2026 Nvidia Technologies Ltd.
 */

#ifndef __LINUX_PLATFORM_DATA_I2C_MUX_REGMAP_H
#define __LINUX_PLATFORM_DATA_I2C_MUX_REGMAP_H

#include <linux/types.h>

struct i2c_adapter;
struct regmap;

/**
 * struct i2c_mux_regmap_platform_data - platform data for i2c-mux-regmap
 * @regmap: register map of the parent device. Keep it alive until this
 *	mux device is unregistered. Do not build it on the parent I2C
 *	adapter or any adapter above that one: select() runs with that
 *	bus lock held. Parent the mux device under the regmap's device
 *	so resume runs after it. When an access may sleep, child
 *	adapters reject atomic transfers.
 * @parent: parent I2C adapter number
 * @chan_ids: selector value written to @sel_reg_addr for each child bus
 * @num_adaps: number of entries in @chan_ids
 * @sel_reg_addr: selector register address in @regmap
 * @idle: selector value written when the mux is idle
 * @idle_in_use: when set, write @idle during probe, after each transfer,
 *	and on resume
 * @handle: passed to @completion_notify; may be NULL
 * @completion_notify: called once from each probe, after the child
 *	adapters exist. Probe may be the registering call, a deferred
 *	retry, driver registration, or a later rebind. The adapters
 *	argument has @num_adaps entries and is owned by the mux core.
 *	It is valid until this callback returns. On
 *	success it remains valid until remove(). A non-zero return makes
 *	probe delete the adapters, so the caller must not keep them.
 *	remove() does not call this callback. If probe fails after the
 *	parent adapter is acquired and this callback has not run, it is
 *	called once with a NULL adapters argument so a waiter can
 *	unblock. -EPROBE_DEFER does not call it, because probe is
 *	retried. A non-zero return is not followed by the NULL call.
 */
struct i2c_mux_regmap_platform_data {
	struct regmap *regmap;
	int parent;
	const unsigned int *chan_ids;
	unsigned int num_adaps;
	unsigned int sel_reg_addr;
	u32 idle;
	bool idle_in_use;
	void *handle;
	int (*completion_notify)(void *handle, struct i2c_adapter *parent,
				 struct i2c_adapter *adapters[]);
};

#endif /* __LINUX_PLATFORM_DATA_I2C_MUX_REGMAP_H */
