/* SPDX-License-Identifier: GPL-2.0-only OR BSD-2-Clause */
/*
 * Copyright 2026 Linaro Ltd.
 * Author: André Draszik <andre.draszik@linaro.org>
 *
 * Device Tree binding constants for the Samsung S2MPG10 and S2MPG11 PMIC
 * power meters
 */

#ifndef _DT_BINDINGS_IIO_ADC_SAMSUNG_S2MPG10_METER_H
#define _DT_BINDINGS_IIO_ADC_SAMSUNG_S2MPG10_METER_H

/* Measurement: first cell of the io-channels specifier */
#define S2MPG10_METER_POWER		0
#define S2MPG10_METER_CURRENT		1
#define S2MPG10_METER_ENERGY		2
#define S2MPG10_METER_VOLTAGE		3

/* Meter input: channel reg and second cell of the io-channels specifier */
#define S2MPG10_METER_VBAT		0x0

#define S2MPG10_METER_EXT1		0x1
#define S2MPG10_METER_EXT2		0x2
#define S2MPG10_METER_EXT3		0x3

#define S2MPG10_METER_BUCK1		0x4
#define S2MPG10_METER_BUCK2		0x5
#define S2MPG10_METER_BUCK3		0x6
#define S2MPG10_METER_BUCK4		0x7
#define S2MPG10_METER_BUCK5		0x8
#define S2MPG10_METER_BUCK6		0x9
#define S2MPG10_METER_BUCK7		0xa
#define S2MPG10_METER_BUCK8		0xb
#define S2MPG10_METER_BUCK9		0xc
#define S2MPG10_METER_BUCK10		0xd
/* S2MPG11 only */
#define S2MPG10_METER_BUCKD		0xe
#define S2MPG10_METER_BUCKA		0xf
#define S2MPG10_METER_BUCKBOOST		0x10

#define S2MPG10_METER_LDO1		0x11
#define S2MPG10_METER_LDO2		0x12
#define S2MPG10_METER_LDO3		0x13
#define S2MPG10_METER_LDO4		0x14
#define S2MPG10_METER_LDO5		0x15
#define S2MPG10_METER_LDO6		0x16
#define S2MPG10_METER_LDO7		0x17
#define S2MPG10_METER_LDO8		0x18
#define S2MPG10_METER_LDO9		0x19
#define S2MPG10_METER_LDO10		0x1a
#define S2MPG10_METER_LDO11		0x1b
#define S2MPG10_METER_LDO12		0x1c
#define S2MPG10_METER_LDO13		0x1d
#define S2MPG10_METER_LDO14		0x1e
#define S2MPG10_METER_LDO15		0x1f
/* S2MPG10 only */
#define S2MPG10_METER_LDO16		0x20
#define S2MPG10_METER_LDO17		0x21
#define S2MPG10_METER_LDO18		0x22
#define S2MPG10_METER_LDO19		0x23
#define S2MPG10_METER_LDO20		0x24
#define S2MPG10_METER_LDO21		0x25
#define S2MPG10_METER_LDO22		0x26
#define S2MPG10_METER_LDO23		0x27
#define S2MPG10_METER_LDO24		0x28
#define S2MPG10_METER_LDO25		0x29
#define S2MPG10_METER_LDO26		0x2a
#define S2MPG10_METER_LDO27		0x2b
#define S2MPG10_METER_LDO28		0x2c
#define S2MPG10_METER_LDO29		0x2d
#define S2MPG10_METER_LDO30		0x2e
#define S2MPG10_METER_LDO31		0x2f

#endif
