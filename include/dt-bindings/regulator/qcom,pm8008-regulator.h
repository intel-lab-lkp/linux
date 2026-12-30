/* SPDX-License-Identifier: GPL-2.0-only OR BSD-2-Clause */
/* Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries. */

#ifndef __QCOM_PM8008_REGULATOR_H
#define __QCOM_PM8008_REGULATOR_H

/*
 * These constants may be used to specify modes for the regulator-allowed-modes
 * and regulator-initial-mode device tree properties of LDO1 and LDO2 on the
 * I2C-connected PM8010 (compatible = "qcom,pm8010-i2c"). They do not apply to
 * qcom,pm8010-rpmh-regulators, which uses the RPMH_REGULATOR_MODE_* constants
 * from include/dt-bindings/regulator/qcom,rpmh-regulator.h instead.
 *
 * PM8010_REGULATOR_MODE_LPM: Low power mode in which a small load current
 *				is allowed.
 * PM8010_REGULATOR_MODE_NPM: Normal power mode in which the full rated
 *				current of the LDO is allowed.
 */
#define PM8010_REGULATOR_MODE_LPM		0
#define PM8010_REGULATOR_MODE_NPM		1

#endif
