/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Sony CXD2857ER ISDB-T/ISDB-S/ISDB-S3 demodulator and CXD2868 tuner
 *
 * Copyright (c) 2021 Davin zhang <Davin@tbsdtv.com> www.Turbosight.com
 * Copyright (c) 2024 otya <otya281@gmail.com>
 */

#ifndef CXD2857ER_H
#define CXD2857ER_H

#include <linux/i2c.h>
#include <linux/printk.h>
#include <linux/types.h>

struct dvb_frontend;

/**
 * enum cxd2857er_xtal - Frequency of the demodulator crystal
 *
 * @CXD2857ER_XTAL_16000_KHZ: 16 MHz
 * @CXD2857ER_XTAL_24000_KHZ: 24 MHz
 * @CXD2857ER_XTAL_32000_KHZ: 32 MHz
 */
enum cxd2857er_xtal {
	CXD2857ER_XTAL_16000_KHZ = 0,
	CXD2857ER_XTAL_24000_KHZ = 1,
	CXD2857ER_XTAL_32000_KHZ = 2,
};

/**
 * enum cxd2857er_tuner_xtal - Frequency of the tuner reference clock
 *
 * @CXD2857ER_TUNER_XTAL_16000_KHZ: 16 MHz
 * @CXD2857ER_TUNER_XTAL_24000_KHZ: 24 MHz
 */
enum cxd2857er_tuner_xtal {
	CXD2857ER_TUNER_XTAL_16000_KHZ,
	CXD2857ER_TUNER_XTAL_24000_KHZ,
};

/**
 * struct cxd2857er_config - Configuration of a CXD2857ER + CXD2868 pair
 *
 * @addr_slvt:		7-bit I2C address of the demodulator (SLV-T). The
 *			system registers (SLV-X) are at @addr_slvt + 2.
 * @xtal:		frequency of the demodulator crystal
 * @tuner_addr:		7-bit I2C address of the CXD2868 tuner, which is
 *			reached through the I2C repeater of the demodulator
 * @tuner_xtal:		frequency of the tuner reference clock
 * @tuner_index:	1 if the tuner runs from its own crystal and drives
 *			its REFOUT and GPIO0 outputs. 2 or more if it takes
 *			its reference clock from the REFOUT of tuner 1, with
 *			its own crystal oscillator, REFOUT and GPIO0
 *			disabled. Such a tuner only starts once tuner 1 is
 *			running, so the frontend with tuner 1 must be
 *			initialised first; otherwise the initialisation
 *			fails.
 *
 * The output of the demodulator is always 8-bit parallel.
 */
struct cxd2857er_config {
	u8 addr_slvt;
	enum cxd2857er_xtal xtal;
	u8 tuner_addr;
	enum cxd2857er_tuner_xtal tuner_xtal;
	u8 tuner_index;
};

#if IS_REACHABLE(CONFIG_DVB_CXD2857ER)
/**
 * cxd2857er_attach - Attach a CXD2857ER demodulator and its CXD2868 tuner
 *
 * @config:	configuration of the device, copied by the driver
 * @i2c:	I2C adapter the demodulator is connected to
 *
 * ISDB-T and ISDB-S are output as MPEG-2 TS, and ISDB-S3 as TLV.
 *
 * Return: the frontend, or NULL if the demodulator is not found.
 */
struct dvb_frontend *cxd2857er_attach(const struct cxd2857er_config *config,
				      struct i2c_adapter *i2c);
#else
static inline struct dvb_frontend *
cxd2857er_attach(const struct cxd2857er_config *config,
		 struct i2c_adapter *i2c)
{
	pr_warn("%s: driver disabled by Kconfig\n", __func__);
	return NULL;
}
#endif

#endif /* CXD2857ER_H */
