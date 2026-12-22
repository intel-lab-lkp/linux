// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2022, 2024-2025 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/leds.h>
#include <linux/led-class-flash.h>
#include <linux/math.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <media/v4l2-flash-led-class.h>

/* registers definitions */
#define FLASH_REVISION_REG		0x00
#define FLASH_4CH_REVISION_V0P1		0x01

#define FLASH_TYPE_REG			0x04
#define FLASH_TYPE_VAL			0x18

#define FLASH_SUBTYPE_REG		0x05
#define FLASH_SUBTYPE_2CH_PMI8950_VAL	0x01
#define FLASH_SUBTYPE_3CH_PMI8998_VAL	0x03
#define FLASH_SUBTYPE_3CH_PM8150_VAL	0x04
#define FLASH_SUBTYPE_4CH_VAL		0x07

/* 2-channel (PMI8950) register definitions */
#define FLASH_2CH_STATUS_REG		0x10
#define FLASH_2CH_STS_LED0_ON		BIT(3)
#define FLASH_2CH_STS_LED0_TIMEDOUT	BIT(2)
#define FLASH_2CH_STS_LED1_ON		BIT(1)
#define FLASH_2CH_STS_LED1_TIMEDOUT	BIT(0)
#define FLASH_2CH_STS_ANY_ON		(FLASH_2CH_STS_LED0_ON | \
					 FLASH_2CH_STS_LED1_ON)
#define FLASH_2CH_STS_TIMEDOUT		(FLASH_2CH_STS_LED0_TIMEDOUT | \
					 FLASH_2CH_STS_LED1_TIMEDOUT)

#define FLASH_2CH_SAFETY_TIMER_REG	0x40
#define FLASH_2CH_SAFETY_TIMER_MASK	GENMASK(6, 0)

#define FLASH_2CH_MAX_CURR_REG		0x41
#define FLASH_2CH_CURR_LED0_REG		0x42
#define FLASH_2CH_CURR_LED1_REG		0x43
#define FLASH_2CH_CLAMP_CURR_REG	0x44
#define FLASH_2CH_CURR_MASK		GENMASK(6, 0)

#define FLASH_2CH_ENABLE_CTRL_REG	0x46
#define FLASH_2CH_ENABLE_MODULE		BIT(7)
#define FLASH_2CH_ENABLE_LED0		BIT(6)
#define FLASH_2CH_ENABLE_LED1		BIT(5)
#define FLASH_2CH_ENABLE_MASK		GENMASK(7, 5)

#define FLASH_2CH_STROBE_CTRL_REG	0x47
#define FLASH_2CH_STROBE_LED0		BIT(7)
#define FLASH_2CH_STROBE_LED1		BIT(6)
#define FLASH_2CH_STROBE_HW		BIT(2)
#define FLASH_2CH_STROBE_MASK		(FLASH_2CH_STROBE_LED0 | \
					 FLASH_2CH_STROBE_LED1 | \
					 FLASH_2CH_STROBE_HW)

#define FLASH_2CH_TMR_CTRL_REG		0x48
#define FLASH_2CH_TMR_CTRL_MASK		GENMASK(1, 0)
#define FLASH_2CH_TMR_SAFETY		0x00

#define FLASH_2CH_SEC_ACCESS_REG	0xd0
#define FLASH_2CH_SEC_ACCESS_UNLOCK	0xa5

#define FLASH_2CH_LED_TORCH_REG		0xe4
#define FLASH_2CH_TORCH_MASK		GENMASK(1, 0)
#define FLASH_2CH_TORCH_ENABLE		0x00
#define FLASH_2CH_TORCH_DISABLE		0x03

#define FLASH_STS_3CH_OTST1		BIT(0)
#define FLASH_STS_3CH_OTST2		BIT(1)
#define FLASH_STS_3CH_OTST3		BIT(2)
#define FLASH_STS_3CH_BOB_THM_OVERLOAD	BIT(3)
#define FLASH_STS_3CH_VPH_DROOP		BIT(4)
#define FLASH_STS_3CH_BOB_ILIM_S1	BIT(5)
#define FLASH_STS_3CH_BOB_ILIM_S2	BIT(6)
#define FLASH_STS_3CH_BCL_IBAT		BIT(7)

#define FLASH_STS_4CH_VPH_LOW		BIT(0)
#define FLASH_STS_4CH_BCL_IBAT		BIT(1)
#define FLASH_STS_4CH_BOB_ILIM_S1	BIT(2)
#define FLASH_STS_4CH_BOB_ILIM_S2	BIT(3)
#define FLASH_STS_4CH_OTST2		BIT(4)
#define FLASH_STS_4CH_OTST1		BIT(5)
#define FLASH_STS_4CHG_BOB_THM_OVERLOAD	BIT(6)

#define FLASH_TIMER_EN_BIT		BIT(7)
#define FLASH_TIMER_VAL_MASK		GENMASK(6, 0)
#define FLASH_TIMER_STEP_MS		10

#define FLASH_STROBE_HW_SW_SEL_BIT	BIT(2)
#define SW_STROBE_VAL			0
#define HW_STROBE_VAL			1
#define FLASH_HW_STROBE_TRIGGER_SEL_BIT	BIT(1)
#define STROBE_LEVEL_TRIGGER_VAL	0
#define STROBE_EDGE_TRIGGER_VAL		1
#define FLASH_STROBE_POLARITY_BIT	BIT(0)
#define STROBE_ACTIVE_HIGH_VAL		1

#define FLASH_IRES_MASK_4CH		BIT(0)
#define FLASH_IRES_MASK_3CH		GENMASK(1, 0)
#define FLASH_IRES_12P5MA_VAL		0
#define FLASH_IRES_5MA_VAL_4CH		1
#define FLASH_IRES_5MA_VAL_3CH		3

/* constants */
#define FLASH_CURRENT_MAX_UA		1500000
#define TORCH_CURRENT_MAX_UA		500000
#define FLASH_TOTAL_CURRENT_MAX_UA	2000000
#define FLASH_CURRENT_DEFAULT_UA	1000000
#define TORCH_CURRENT_DEFAULT_UA	200000

#define FLASH_2CH_CURRENT_MAX_UA	1000000
#define FLASH_2CH_TORCH_CURRENT_MAX_UA	200000
#define FLASH_2CH_MAX_LEVEL		0x4f
#define FLASH_2CH_TORCH_MAX_LEVEL	0x0f

#define TORCH_IRES_UA			5000
#define FLASH_IRES_UA			12500

#define FLASH_TIMEOUT_MAX_US		1280000
#define FLASH_TIMEOUT_STEP_US		10000

#define UA_PER_MA			1000

/* thermal threshold constants */
#define OTST_3CH_MIN_VAL		3
#define OTST1_4CH_MIN_VAL		0
#define OTST1_4CH_V0P1_MIN_VAL		3
#define OTST2_4CH_MIN_VAL		0

#define OTST1_MAX_CURRENT_MA		1000
#define OTST2_MAX_CURRENT_MA		500
#define OTST3_MAX_CURRENT_MA		200

#define MVFLASH_FAULTS			(LED_FAULT_INPUT_VOLTAGE | \
					 LED_FAULT_OVER_CURRENT | \
					 LED_FAULT_SHORT_CIRCUIT | \
					 LED_FAULT_OVER_TEMPERATURE | \
					 LED_FAULT_TIMEOUT)

enum hw_type {
	QCOM_FLASH_2CH,
	QCOM_MVFLASH_3CH,
	QCOM_MVFLASH_4CH,
};

enum led_mode {
	FLASH_MODE,
	TORCH_MODE,
};

enum led_strobe {
	SW_STROBE,
	HW_STROBE,
};

enum {
	REG_STATUS1,
	REG_STATUS2,
	REG_STATUS3,
	REG_CHAN_TIMER,
	REG_ITARGET,
	REG_MODULE_EN,
	REG_IRESOLUTION,
	REG_CHAN_STROBE,
	REG_CHAN_EN,
	REG_THERM_THRSH1,
	REG_THERM_THRSH2,
	REG_THERM_THRSH3,
	REG_TORCH_CLAMP,
	REG_MAX_COUNT,
};

static const struct reg_field mvflash_3ch_pmi8998_regs[REG_MAX_COUNT] = {
	[REG_STATUS1]		= REG_FIELD(0x08, 0, 5),
	[REG_STATUS2]		= REG_FIELD(0x09, 0, 7),
	[REG_STATUS3]		= REG_FIELD(0x0a, 0, 7),
	[REG_CHAN_TIMER]	= REG_FIELD_ID(0x40, 0, 7, 3, 1),
	[REG_ITARGET]		= REG_FIELD_ID(0x43, 0, 6, 3, 1),
	[REG_MODULE_EN]		= REG_FIELD(0x46, 7, 7),
	[REG_IRESOLUTION]	= REG_FIELD(0x47, 0, 5),
	[REG_CHAN_STROBE]	= REG_FIELD_ID(0x49, 0, 2, 3, 1),
	[REG_CHAN_EN]		= REG_FIELD(0x4c, 0, 2),
	[REG_THERM_THRSH1]	= REG_FIELD(0x56, 0, 2),
	[REG_THERM_THRSH2]	= REG_FIELD(0x57, 0, 2),
	[REG_THERM_THRSH3]	= REG_FIELD(0x58, 0, 2),
	[REG_TORCH_CLAMP]	= REG_FIELD(0xea, 0, 6),
};

static const struct reg_field mvflash_3ch_regs[REG_MAX_COUNT] = {
	[REG_STATUS1]		= REG_FIELD(0x08, 0, 7),
	[REG_STATUS2]		= REG_FIELD(0x09, 0, 7),
	[REG_STATUS3]		= REG_FIELD(0x0a, 0, 7),
	[REG_CHAN_TIMER]	= REG_FIELD_ID(0x40, 0, 7, 3, 1),
	[REG_ITARGET]		= REG_FIELD_ID(0x43, 0, 6, 3, 1),
	[REG_MODULE_EN]		= REG_FIELD(0x46, 7, 7),
	[REG_IRESOLUTION]	= REG_FIELD(0x47, 0, 5),
	[REG_CHAN_STROBE]	= REG_FIELD_ID(0x49, 0, 2, 3, 1),
	[REG_CHAN_EN]		= REG_FIELD(0x4c, 0, 2),
	[REG_THERM_THRSH1]	= REG_FIELD(0x56, 0, 2),
	[REG_THERM_THRSH2]	= REG_FIELD(0x57, 0, 2),
	[REG_THERM_THRSH3]	= REG_FIELD(0x58, 0, 2),
	[REG_TORCH_CLAMP]	= REG_FIELD(0xec, 0, 6),
};

static const struct reg_field mvflash_4ch_regs[REG_MAX_COUNT] = {
	[REG_STATUS1]		= REG_FIELD(0x06, 0, 7),
	[REG_STATUS2]		= REG_FIELD(0x07, 0, 6),
	[REG_STATUS3]		= REG_FIELD(0x09, 0, 7),
	[REG_CHAN_TIMER]	= REG_FIELD_ID(0x3e, 0, 7, 4, 1),
	[REG_ITARGET]		= REG_FIELD_ID(0x42, 0, 6, 4, 1),
	[REG_MODULE_EN]		= REG_FIELD(0x46, 7, 7),
	[REG_IRESOLUTION]	= REG_FIELD(0x49, 0, 3),
	[REG_CHAN_STROBE]	= REG_FIELD_ID(0x4a, 0, 6, 4, 1),
	[REG_CHAN_EN]		= REG_FIELD(0x4e, 0, 3),
	[REG_THERM_THRSH1]	= REG_FIELD(0x7a, 0, 2),
	[REG_THERM_THRSH2]	= REG_FIELD(0x78, 0, 2),
	[REG_TORCH_CLAMP]	= REG_FIELD(0xed, 0, 6),
};

struct qcom_flash_data;
struct qcom_flash_led;

struct qcom_flash_hw_ops {
	int (*init)(struct device *dev, struct qcom_flash_data *flash_data);
	int (*flash_strobe_set)(struct qcom_flash_led *led, bool state);
	int (*flash_strobe_get)(struct qcom_flash_led *led, bool *state);
	int (*flash_fault_get)(struct qcom_flash_led *led, u32 *fault);
	int (*torch_brightness_set)(struct qcom_flash_led *led,
				    enum led_brightness brightness);
#if IS_ENABLED(CONFIG_V4L2_FLASH_LED_CLASS)
	int (*external_strobe_set)(struct qcom_flash_led *led, bool enable);
#endif
	void (*shutdown)(struct qcom_flash_data *flash_data);
};

struct qcom_flash_data {
	struct qcom_flash_led		*leds;
	struct regmap			*regmap;
	struct regmap_field		*r_fields[REG_MAX_COUNT];
	const struct qcom_flash_hw_ops	*hw_ops;
	struct mutex			lock; /* protects HW state and current accounting */
	enum hw_type			hw_type;
	u32				reg_base;
	u32				total_ma;
	u32				torch_ires_ua;
	u32				max_flash_current_ua;
	u32				max_torch_current_ua;
	u32				max_total_current_ua;
	u32				flash_faults;
	u8				leds_count;
	u8				max_channels;
	u8				chan_en_bits;
	u8				torch_chan_mask;
	u8				sw_strobe_mask;
	u8				hw_strobe_mask;
	u8				active_timer_reg;
	u8				revision;
	u8				torch_clamp;
	u8				max_flash_curr_reg;
	bool				shutting_down;
};

struct qcom_flash_led {
	struct qcom_flash_data		*flash_data;
	struct led_classdev_flash	flash;
	u32				max_flash_current_ua;
	u32				max_torch_current_ua;
	u32				max_timeout_ms;
	u32				flash_current_ua;
	u32				flash_timeout_ms;
	u32				current_in_use_ma;
	u8				*chan_id;
	u8				chan_count;
	bool				enabled;
};

static int set_flash_module_en(struct qcom_flash_led *led, bool en)
{
	struct qcom_flash_data *flash_data = led->flash_data;
	u8 led_mask = 0, enable;
	int i, rc;

	for (i = 0; i < led->chan_count; i++)
		led_mask |= BIT(led->chan_id[i]);

	if (en)
		flash_data->chan_en_bits |= led_mask;
	else
		flash_data->chan_en_bits &= ~led_mask;

	enable = !!flash_data->chan_en_bits;
	rc = regmap_field_write(flash_data->r_fields[REG_MODULE_EN], enable);
	if (rc)
		dev_err(led->flash.led_cdev.dev, "write module_en failed, rc=%d\n", rc);

	return rc;
}

static int update_allowed_flash_current(struct qcom_flash_led *led, u32 *current_ma, bool strobe)
{
	struct qcom_flash_data *flash_data = led->flash_data;
	u32 therm_ma, avail_ma, thrsh[3], min_thrsh, sts;
	int rc;

	/*
	 * Put previously allocated current into allowed budget in either of these two cases:
	 * 1) LED is disabled;
	 * 2) LED is enabled repeatedly
	 */
	if (!strobe || led->current_in_use_ma != 0) {
		if (flash_data->total_ma >= led->current_in_use_ma)
			flash_data->total_ma -= led->current_in_use_ma;
		else
			flash_data->total_ma = 0;

		led->current_in_use_ma = 0;
		if (!strobe)
			return 0;
	}

	/*
	 * Cache the default thermal threshold settings, and set them to the lowest levels before
	 * reading over-temp real time status. If over-temp has been triggered at the lowest
	 * threshold, it's very likely that it would be triggered at a higher (default) threshold
	 * when more flash current is requested. Prevent device from triggering over-temp condition
	 * by limiting the flash current for the new request.
	 */
	rc = regmap_field_read(flash_data->r_fields[REG_THERM_THRSH1], &thrsh[0]);
	if (rc < 0)
		return rc;

	rc = regmap_field_read(flash_data->r_fields[REG_THERM_THRSH2], &thrsh[1]);
	if (rc < 0)
		return rc;

	if (flash_data->hw_type == QCOM_MVFLASH_3CH) {
		rc = regmap_field_read(flash_data->r_fields[REG_THERM_THRSH3], &thrsh[2]);
		if (rc < 0)
			return rc;
	}

	min_thrsh = OTST_3CH_MIN_VAL;
	if (flash_data->hw_type == QCOM_MVFLASH_4CH)
		min_thrsh = (flash_data->revision == FLASH_4CH_REVISION_V0P1) ?
			OTST1_4CH_V0P1_MIN_VAL : OTST1_4CH_MIN_VAL;

	rc = regmap_field_write(flash_data->r_fields[REG_THERM_THRSH1], min_thrsh);
	if (rc < 0)
		return rc;

	if (flash_data->hw_type == QCOM_MVFLASH_4CH)
		min_thrsh = OTST2_4CH_MIN_VAL;

	/*
	 * The default thermal threshold settings have been updated hence
	 * restore them if any fault happens starting from here.
	 */
	rc = regmap_field_write(flash_data->r_fields[REG_THERM_THRSH2], min_thrsh);
	if (rc < 0)
		goto restore;

	if (flash_data->hw_type == QCOM_MVFLASH_3CH) {
		rc = regmap_field_write(flash_data->r_fields[REG_THERM_THRSH3], min_thrsh);
		if (rc < 0)
			goto restore;
	}

	/* Read thermal level status to get corresponding derating flash current */
	rc = regmap_field_read(flash_data->r_fields[REG_STATUS2], &sts);
	if (rc)
		goto restore;

	therm_ma = FLASH_TOTAL_CURRENT_MAX_UA / 1000;
	if (flash_data->hw_type == QCOM_MVFLASH_3CH) {
		if (sts & FLASH_STS_3CH_OTST3)
			therm_ma = OTST3_MAX_CURRENT_MA;
		else if (sts & FLASH_STS_3CH_OTST2)
			therm_ma = OTST2_MAX_CURRENT_MA;
		else if (sts & FLASH_STS_3CH_OTST1)
			therm_ma = OTST1_MAX_CURRENT_MA;
	} else {
		if (sts & FLASH_STS_4CH_OTST2)
			therm_ma = OTST2_MAX_CURRENT_MA;
		else if (sts & FLASH_STS_4CH_OTST1)
			therm_ma = OTST1_MAX_CURRENT_MA;
	}

	/* Calculate the allowed flash current for the request */
	if (therm_ma <= flash_data->total_ma)
		avail_ma = 0;
	else
		avail_ma = therm_ma - flash_data->total_ma;

	*current_ma = min_t(u32, *current_ma, avail_ma);
	led->current_in_use_ma = *current_ma;
	flash_data->total_ma += led->current_in_use_ma;

	dev_dbg(led->flash.led_cdev.dev, "allowed flash current: %dmA, total current: %dmA\n",
		led->current_in_use_ma, flash_data->total_ma);

restore:
	/* Restore to default thermal threshold settings */
	rc = regmap_field_write(flash_data->r_fields[REG_THERM_THRSH1], thrsh[0]);
	if (rc < 0)
		return rc;

	rc = regmap_field_write(flash_data->r_fields[REG_THERM_THRSH2], thrsh[1]);
	if (rc < 0)
		return rc;

	if (flash_data->hw_type == QCOM_MVFLASH_3CH)
		rc = regmap_field_write(flash_data->r_fields[REG_THERM_THRSH3], thrsh[2]);

	return rc;
}

static int set_flash_current(struct qcom_flash_led *led, u32 current_ma, enum led_mode mode)
{
	struct qcom_flash_data *flash_data = led->flash_data;
	u32 itarg_ua, ires_ua;
	u8 shift, ires_mask = 0, ires_val = 0, chan_id;
	int i, rc;

	/*
	 * Split the current across the channels and set the
	 * IRESOLUTION and ITARGET registers accordingly.
	 */
	itarg_ua = (current_ma * UA_PER_MA) / led->chan_count + 1;
	ires_ua = (mode == FLASH_MODE) ? FLASH_IRES_UA : TORCH_IRES_UA;

	for (i = 0; i < led->chan_count; i++) {
		u8 itarget = 0;

		if (itarg_ua > ires_ua)
			itarget = itarg_ua / ires_ua - 1;

		chan_id = led->chan_id[i];

		rc = regmap_fields_write(flash_data->r_fields[REG_ITARGET], chan_id, itarget);
		if (rc)
			return rc;

		if (flash_data->hw_type == QCOM_MVFLASH_3CH) {
			shift = chan_id * 2;
			ires_mask |= FLASH_IRES_MASK_3CH << shift;
			ires_val |= ((mode == FLASH_MODE) ?
				(FLASH_IRES_12P5MA_VAL << shift) :
				(FLASH_IRES_5MA_VAL_3CH << shift));
		} else if (flash_data->hw_type == QCOM_MVFLASH_4CH) {
			shift = chan_id;
			ires_mask |= FLASH_IRES_MASK_4CH << shift;
			ires_val |= ((mode == FLASH_MODE) ?
				(FLASH_IRES_12P5MA_VAL << shift) :
				(FLASH_IRES_5MA_VAL_4CH << shift));
		} else {
			dev_err(led->flash.led_cdev.dev,
				"HW type %d is not supported\n", flash_data->hw_type);
			return -EOPNOTSUPP;
		}
	}

	return regmap_field_update_bits(flash_data->r_fields[REG_IRESOLUTION], ires_mask, ires_val);
}

static int set_flash_timeout(struct qcom_flash_led *led, u32 timeout_ms)
{
	struct qcom_flash_data *flash_data = led->flash_data;
	u8 timer, chan_id;
	int rc, i;

	/* set SAFETY_TIMER for all the channels connected to the same LED */
	timeout_ms = min_t(u32, timeout_ms, led->max_timeout_ms);

	for (i = 0; i < led->chan_count; i++) {
		chan_id = led->chan_id[i];

		timer = timeout_ms / FLASH_TIMER_STEP_MS;
		timer = clamp_t(u8, timer, 0, FLASH_TIMER_VAL_MASK);

		if (timeout_ms)
			timer |= FLASH_TIMER_EN_BIT;

		rc = regmap_fields_write(flash_data->r_fields[REG_CHAN_TIMER], chan_id, timer);
		if (rc)
			return rc;
	}

	return 0;
}

static int set_flash_strobe(struct qcom_flash_led *led, enum led_strobe strobe, bool state)
{
	struct qcom_flash_data *flash_data = led->flash_data;
	u8 strobe_sel, chan_en, chan_id, chan_mask = 0;
	int rc, i;

	/* Set SW strobe config for all channels connected to the LED */
	for (i = 0; i < led->chan_count; i++) {
		chan_id = led->chan_id[i];

		if (strobe == SW_STROBE)
			strobe_sel = FIELD_PREP(FLASH_STROBE_HW_SW_SEL_BIT, SW_STROBE_VAL);
		else
			strobe_sel = FIELD_PREP(FLASH_STROBE_HW_SW_SEL_BIT, HW_STROBE_VAL);

		strobe_sel |=
			FIELD_PREP(FLASH_HW_STROBE_TRIGGER_SEL_BIT, STROBE_LEVEL_TRIGGER_VAL) |
			FIELD_PREP(FLASH_STROBE_POLARITY_BIT, STROBE_ACTIVE_HIGH_VAL);

		rc = regmap_fields_write(flash_data->r_fields[REG_CHAN_STROBE],
					 chan_id, strobe_sel);
		if (rc)
			return rc;

		chan_mask |= BIT(chan_id);
	}

	/* Enable/disable flash channels */
	chan_en = state ? chan_mask : 0;
	rc = regmap_field_update_bits(flash_data->r_fields[REG_CHAN_EN], chan_mask, chan_en);
	if (rc)
		return rc;

	led->enabled = state;
	return 0;
}

static int qcom_mvflash_init(struct device *dev, struct qcom_flash_data *flash_data)
{
	return regmap_field_write(flash_data->r_fields[REG_TORCH_CLAMP],
				  flash_data->torch_clamp);
}

static int qcom_mvflash_strobe_set(struct qcom_flash_led *led, bool state)
{
	struct qcom_flash_data *flash_data = led->flash_data;
	u32 current_ma = led->flash_current_ua / UA_PER_MA;
	int rc;

	mutex_lock(&flash_data->lock);
	if (flash_data->shutting_down) {
		rc = -ESHUTDOWN;
		goto unlock;
	}

	rc = set_flash_strobe(led, SW_STROBE, false);
	if (rc)
		goto unlock;

	rc = update_allowed_flash_current(led, &current_ma, state);
	if (rc < 0)
		goto unlock;

	rc = set_flash_current(led, current_ma, FLASH_MODE);
	if (rc)
		goto unlock;

	rc = set_flash_timeout(led, led->flash_timeout_ms);
	if (rc)
		goto unlock;

	rc = set_flash_module_en(led, state);
	if (rc)
		goto unlock;

	rc = set_flash_strobe(led, SW_STROBE, state);

unlock:
	mutex_unlock(&flash_data->lock);
	return rc;
}

static int qcom_mvflash_strobe_get(struct qcom_flash_led *led, bool *state)
{
	struct qcom_flash_data *flash_data = led->flash_data;

	mutex_lock(&flash_data->lock);
	*state = flash_data->shutting_down ? false : led->enabled;
	mutex_unlock(&flash_data->lock);
	return 0;
}

static int qcom_mvflash_fault_get(struct qcom_flash_led *led, u32 *fault)
{
	struct qcom_flash_data *flash_data = led->flash_data;
	u8 shift, chan_id, chan_mask = 0;
	u8 ot_mask = 0, oc_mask = 0, uv_mask = 0;
	u32 val, fault_sts = 0;
	int i, rc;

	mutex_lock(&flash_data->lock);
	if (flash_data->shutting_down) {
		rc = -ESHUTDOWN;
		goto unlock;
	}

	rc = regmap_field_read(flash_data->r_fields[REG_STATUS1], &val);
	if (rc)
		goto unlock;

	for (i = 0; i < led->chan_count; i++) {
		chan_id = led->chan_id[i];
		shift = chan_id * 2;

		if (val & BIT(shift))
			fault_sts |= LED_FAULT_SHORT_CIRCUIT;

		chan_mask |= BIT(chan_id);
	}

	rc = regmap_field_read(flash_data->r_fields[REG_STATUS2], &val);
	if (rc)
		goto unlock;

	if (flash_data->hw_type == QCOM_MVFLASH_3CH) {
		ot_mask = FLASH_STS_3CH_OTST1 |
			  FLASH_STS_3CH_OTST2 |
			  FLASH_STS_3CH_OTST3 |
			  FLASH_STS_3CH_BOB_THM_OVERLOAD;
		oc_mask = FLASH_STS_3CH_BOB_ILIM_S1 |
			  FLASH_STS_3CH_BOB_ILIM_S2 |
			  FLASH_STS_3CH_BCL_IBAT;
		uv_mask = FLASH_STS_3CH_VPH_DROOP;
	} else if (flash_data->hw_type == QCOM_MVFLASH_4CH) {
		ot_mask = FLASH_STS_4CH_OTST2 |
			  FLASH_STS_4CH_OTST1 |
			  FLASH_STS_4CHG_BOB_THM_OVERLOAD;
		oc_mask = FLASH_STS_4CH_BCL_IBAT |
			  FLASH_STS_4CH_BOB_ILIM_S1 |
			  FLASH_STS_4CH_BOB_ILIM_S2;
		uv_mask = FLASH_STS_4CH_VPH_LOW;
	}

	if (val & ot_mask)
		fault_sts |= LED_FAULT_OVER_TEMPERATURE;

	if (val & oc_mask)
		fault_sts |= LED_FAULT_OVER_CURRENT;

	if (val & uv_mask)
		fault_sts |= LED_FAULT_INPUT_VOLTAGE;

	rc = regmap_field_read(flash_data->r_fields[REG_STATUS3], &val);
	if (rc)
		goto unlock;

	if (flash_data->hw_type == QCOM_MVFLASH_3CH) {
		if (val & chan_mask)
			fault_sts |= LED_FAULT_TIMEOUT;
	} else if (flash_data->hw_type == QCOM_MVFLASH_4CH) {
		for (i = 0; i < led->chan_count; i++) {
			chan_id = led->chan_id[i];
			shift = chan_id * 2;

			if (val & BIT(shift))
				fault_sts |= LED_FAULT_TIMEOUT;
		}
	}

	*fault = fault_sts;

unlock:
	mutex_unlock(&flash_data->lock);
	return rc;
}

static int qcom_mvflash_torch_set(struct qcom_flash_led *led,
				  enum led_brightness brightness)
{
	struct qcom_flash_data *flash_data = led->flash_data;
	u32 current_ma = DIV_ROUND_CLOSEST(brightness * led->max_torch_current_ua,
					   LED_FULL * UA_PER_MA);
	bool enable = !!brightness;
	int rc;

	mutex_lock(&flash_data->lock);
	if (flash_data->shutting_down) {
		rc = -ESHUTDOWN;
		goto unlock;
	}

	rc = set_flash_strobe(led, SW_STROBE, false);
	if (rc)
		goto unlock;

	rc = set_flash_module_en(led, false);
	if (rc)
		goto unlock;

	rc = update_allowed_flash_current(led, &current_ma, enable);
	if (rc < 0)
		goto unlock;

	rc = set_flash_current(led, current_ma, TORCH_MODE);
	if (rc)
		goto unlock;

	/* Disable flash timeout for torch LED */
	rc = set_flash_timeout(led, 0);
	if (rc)
		goto unlock;

	rc = set_flash_module_en(led, enable);
	if (rc)
		goto unlock;

	rc = set_flash_strobe(led, SW_STROBE, enable);

unlock:
	mutex_unlock(&flash_data->lock);
	return rc;
}

#if IS_ENABLED(CONFIG_V4L2_FLASH_LED_CLASS)
static int qcom_mvflash_external_strobe_set(struct qcom_flash_led *led, bool enable)
{
	struct qcom_flash_data *flash_data = led->flash_data;
	int rc;

	mutex_lock(&flash_data->lock);
	if (flash_data->shutting_down) {
		rc = -ESHUTDOWN;
		goto unlock;
	}

	rc = set_flash_module_en(led, enable);
	if (rc)
		goto unlock;

	if (enable)
		rc = set_flash_strobe(led, HW_STROBE, true);
	else
		rc = set_flash_strobe(led, SW_STROBE, false);

unlock:
	mutex_unlock(&flash_data->lock);
	return rc;
}
#endif

static void qcom_mvflash_shutdown(struct qcom_flash_data *flash_data)
{
	int i;

	mutex_lock(&flash_data->lock);
	flash_data->shutting_down = true;
	regmap_field_write(flash_data->r_fields[REG_CHAN_EN], 0);
	regmap_field_write(flash_data->r_fields[REG_MODULE_EN], 0);
	flash_data->chan_en_bits = 0;
	flash_data->total_ma = 0;
	for (i = 0; i < flash_data->leds_count; i++) {
		flash_data->leds[i].enabled = false;
		flash_data->leds[i].current_in_use_ma = 0;
	}
	mutex_unlock(&flash_data->lock);
}

static const struct qcom_flash_hw_ops qcom_mvflash_ops = {
	.init = qcom_mvflash_init,
	.flash_strobe_set = qcom_mvflash_strobe_set,
	.flash_strobe_get = qcom_mvflash_strobe_get,
	.flash_fault_get = qcom_mvflash_fault_get,
	.torch_brightness_set = qcom_mvflash_torch_set,
#if IS_ENABLED(CONFIG_V4L2_FLASH_LED_CLASS)
	.external_strobe_set = qcom_mvflash_external_strobe_set,
#endif
	.shutdown = qcom_mvflash_shutdown,
};

/* 2-channel PMI8950 (subtype 0x01) helpers */
static u8 qcom_flash_2ch_chan_mask(const struct qcom_flash_led *led)
{
	u8 mask = 0;
	int i;

	for (i = 0; i < led->chan_count; i++)
		mask |= BIT(led->chan_id[i]);

	return mask;
}

static u8 qcom_flash_2ch_enable_bits(u8 chan_mask)
{
	u8 bits = 0;

	if (chan_mask & BIT(0))
		bits |= FLASH_2CH_ENABLE_LED0;
	if (chan_mask & BIT(1))
		bits |= FLASH_2CH_ENABLE_LED1;

	return bits;
}

static u8 qcom_flash_2ch_strobe_bits(u8 chan_mask)
{
	u8 bits = 0;

	if (chan_mask & BIT(0))
		bits |= FLASH_2CH_STROBE_LED0;
	if (chan_mask & BIT(1))
		bits |= FLASH_2CH_STROBE_LED1;

	return bits;
}

static u8 qcom_flash_2ch_status_on_bits(u8 chan_mask)
{
	u8 bits = 0;

	if (chan_mask & BIT(0))
		bits |= FLASH_2CH_STS_LED0_ON;
	if (chan_mask & BIT(1))
		bits |= FLASH_2CH_STS_LED1_ON;

	return bits;
}

static u8 qcom_flash_2ch_timeout_bits(u8 chan_mask)
{
	u8 bits = 0;

	if (chan_mask & BIT(0))
		bits |= FLASH_2CH_STS_LED0_TIMEDOUT;
	if (chan_mask & BIT(1))
		bits |= FLASH_2CH_STS_LED1_TIMEDOUT;

	return bits;
}

static u8 qcom_flash_2ch_ua_to_reg(u32 ua, u8 max_level)
{
	if (ua <= FLASH_IRES_UA)
		return 0;

	return min_t(u8, (ua - FLASH_IRES_UA) / FLASH_IRES_UA, max_level);
}

static int qcom_flash_2ch_torch_reg_set(struct qcom_flash_data *flash_data, bool enable)
{
	u32 val, target = enable ? FLASH_2CH_TORCH_ENABLE : FLASH_2CH_TORCH_DISABLE;
	int rc;

	rc = regmap_read(flash_data->regmap,
			 flash_data->reg_base + FLASH_2CH_LED_TORCH_REG, &val);
	if (rc)
		return rc;

	if ((val & FLASH_2CH_TORCH_MASK) == target)
		return 0;

	/*
	 * LED_TORCH (0xe4) is secure-access protected; SEC_ACCESS (0xd0) must
	 * be unlocked with 0xa5 immediately before the write with no
	 * intervening register access.
	 */
	const struct reg_sequence seq[] = {
		{
			.reg = flash_data->reg_base + FLASH_2CH_SEC_ACCESS_REG,
			.def = FLASH_2CH_SEC_ACCESS_UNLOCK,
		},
		{
			.reg = flash_data->reg_base + FLASH_2CH_LED_TORCH_REG,
			.def = (val & ~FLASH_2CH_TORCH_MASK) | target,
		},
	};

	return regmap_multi_reg_write(flash_data->regmap, seq, ARRAY_SIZE(seq));
}

static void qcom_flash_2ch_clear_state(struct qcom_flash_data *flash_data)
{
	int i;

	flash_data->chan_en_bits = 0;
	flash_data->torch_chan_mask = 0;
	flash_data->sw_strobe_mask = 0;
	flash_data->hw_strobe_mask = 0;
	flash_data->active_timer_reg = 0;
	for (i = 0; i < flash_data->leds_count; i++)
		flash_data->leds[i].enabled = false;
}

static int qcom_flash_2ch_clear_status(struct qcom_flash_data *flash_data)
{
	u32 enable_val;
	int rc;

	rc = regmap_read(flash_data->regmap,
			 flash_data->reg_base + FLASH_2CH_ENABLE_CTRL_REG,
			 &enable_val);
	if (rc)
		return rc;

	rc = regmap_update_bits(flash_data->regmap,
				flash_data->reg_base + FLASH_2CH_ENABLE_CTRL_REG,
				FLASH_2CH_ENABLE_MASK, 0);
	if (rc)
		return rc;

	return regmap_update_bits(flash_data->regmap,
				  flash_data->reg_base + FLASH_2CH_ENABLE_CTRL_REG,
				  FLASH_2CH_ENABLE_MASK, enable_val);
}

static int qcom_flash_2ch_reset_timeout(struct qcom_flash_data *flash_data)
{
	int rc_strobe, rc_en;

	if (flash_data->hw_strobe_mask)
		return -EBUSY;

	rc_strobe = regmap_update_bits(flash_data->regmap,
				       flash_data->reg_base + FLASH_2CH_STROBE_CTRL_REG,
				       FLASH_2CH_STROBE_MASK, 0);
	rc_en = regmap_update_bits(flash_data->regmap,
				   flash_data->reg_base + FLASH_2CH_ENABLE_CTRL_REG,
				   FLASH_2CH_ENABLE_MASK, 0);
	if (!rc_en)
		qcom_flash_2ch_clear_state(flash_data);

	return rc_strobe ? rc_strobe : rc_en;
}

static void qcom_flash_2ch_force_off(struct qcom_flash_data *flash_data)
{
	int rc_en;

	regmap_update_bits(flash_data->regmap,
			   flash_data->reg_base + FLASH_2CH_STROBE_CTRL_REG,
			   FLASH_2CH_STROBE_MASK, 0);
	rc_en = regmap_update_bits(flash_data->regmap,
				   flash_data->reg_base + FLASH_2CH_ENABLE_CTRL_REG,
				   FLASH_2CH_ENABLE_MASK, 0);
	qcom_flash_2ch_torch_reg_set(flash_data, false);
	if (!rc_en)
		qcom_flash_2ch_clear_state(flash_data);
}

static int qcom_flash_2ch_init(struct device *dev, struct qcom_flash_data *flash_data)
{
	u8 clamp_reg = min_t(u8, flash_data->torch_clamp, FLASH_2CH_TORCH_MAX_LEVEL);
	int rc;

	/*
	 * Ensure strobes and module are disabled and hardware safety timer mode
	 * is selected while preserving PMIC OTP headroom, ramp, and VPH droop
	 * configuration.
	 */
	rc = regmap_update_bits(flash_data->regmap,
				flash_data->reg_base + FLASH_2CH_STROBE_CTRL_REG,
				FLASH_2CH_STROBE_MASK, 0);
	if (rc)
		return rc;

	rc = regmap_update_bits(flash_data->regmap,
				flash_data->reg_base + FLASH_2CH_ENABLE_CTRL_REG,
				FLASH_2CH_ENABLE_MASK, 0);
	if (rc)
		return rc;

	rc = qcom_flash_2ch_torch_reg_set(flash_data, false);
	if (rc)
		return rc;

	rc = regmap_update_bits(flash_data->regmap,
				flash_data->reg_base + FLASH_2CH_TMR_CTRL_REG,
				FLASH_2CH_TMR_CTRL_MASK, FLASH_2CH_TMR_SAFETY);
	if (rc)
		return rc;

	return regmap_update_bits(flash_data->regmap,
				  flash_data->reg_base + FLASH_2CH_CLAMP_CURR_REG,
				  FLASH_2CH_CURR_MASK, clamp_reg);
}

static int qcom_flash_2ch_set_chan_curr(struct qcom_flash_led *led, u8 curr_reg)
{
	struct qcom_flash_data *flash_data = led->flash_data;
	int i, rc;

	for (i = 0; i < led->chan_count; i++) {
		u32 reg = flash_data->reg_base + FLASH_2CH_CURR_LED0_REG + led->chan_id[i];

		rc = regmap_update_bits(flash_data->regmap, reg,
					FLASH_2CH_CURR_MASK, curr_reg);
		if (rc)
			return rc;
	}

	return 0;
}

static int qcom_flash_2ch_program_flash(struct qcom_flash_led *led, u8 *timer_reg_out)
{
	struct qcom_flash_data *flash_data = led->flash_data;
	u8 chan_mask = qcom_flash_2ch_chan_mask(led);
	u32 status, chan_ua, max_chan_ua, timeout_ms;
	u8 curr_reg, max_reg, timer_reg, active_mask;
	int rc;

	rc = regmap_read(flash_data->regmap,
			 flash_data->reg_base + FLASH_2CH_STATUS_REG, &status);
	if (rc)
		return rc;

	if (!flash_data->hw_strobe_mask &&
	    (status & FLASH_2CH_STS_TIMEDOUT) &&
	    !(status & FLASH_2CH_STS_ANY_ON)) {
		rc = qcom_flash_2ch_reset_timeout(flash_data);
		if (rc)
			return rc;
	}

	timeout_ms = clamp_t(u32, led->flash_timeout_ms,
			     FLASH_TIMER_STEP_MS, led->max_timeout_ms);
	timer_reg = (timeout_ms >= FLASH_TIMER_STEP_MS) ?
		min_t(u32, (timeout_ms - FLASH_TIMER_STEP_MS) / FLASH_TIMER_STEP_MS,
		      FLASH_2CH_SAFETY_TIMER_MASK) : 0;

	active_mask = flash_data->sw_strobe_mask | flash_data->hw_strobe_mask;
	if ((active_mask & ~chan_mask) && timer_reg != flash_data->active_timer_reg)
		return -EBUSY;

	max_chan_ua = min_t(u32, led->max_flash_current_ua / led->chan_count,
			    FLASH_2CH_CURRENT_MAX_UA);
	chan_ua = clamp_t(u32, led->flash_current_ua / led->chan_count,
			  FLASH_IRES_UA, max_chan_ua);
	curr_reg = qcom_flash_2ch_ua_to_reg(chan_ua, FLASH_2CH_MAX_LEVEL);
	max_reg = min_t(u8, flash_data->max_flash_curr_reg, FLASH_2CH_MAX_LEVEL);

	rc = regmap_update_bits(flash_data->regmap,
				flash_data->reg_base + FLASH_2CH_MAX_CURR_REG,
				FLASH_2CH_CURR_MASK, max_reg);
	if (rc)
		return rc;

	rc = qcom_flash_2ch_set_chan_curr(led, curr_reg);
	if (rc)
		return rc;

	rc = regmap_update_bits(flash_data->regmap,
				flash_data->reg_base + FLASH_2CH_SAFETY_TIMER_REG,
				FLASH_2CH_SAFETY_TIMER_MASK, timer_reg);
	if (rc)
		return rc;

	rc = regmap_update_bits(flash_data->regmap,
				flash_data->reg_base + FLASH_2CH_TMR_CTRL_REG,
				FLASH_2CH_TMR_CTRL_MASK, FLASH_2CH_TMR_SAFETY);
	if (rc)
		return rc;

	*timer_reg_out = timer_reg;
	return 0;
}

static int qcom_flash_2ch_strobe_set(struct qcom_flash_led *led, bool state)
{
	struct qcom_flash_data *flash_data = led->flash_data;
	u8 chan_mask = qcom_flash_2ch_chan_mask(led);
	u8 strobe_bits = qcom_flash_2ch_strobe_bits(chan_mask);
	u8 en_val, prev_en_val, timer_reg;
	int rc;

	mutex_lock(&flash_data->lock);
	if (flash_data->shutting_down) {
		rc = -ESHUTDOWN;
		goto unlock;
	}

	if (!state) {
		u8 new_en, new_sw, clear_mask;

		if (!(flash_data->sw_strobe_mask & chan_mask)) {
			rc = 0;
			goto unlock;
		}

		new_en = flash_data->chan_en_bits & ~chan_mask;
		new_sw = flash_data->sw_strobe_mask & ~chan_mask;
		clear_mask = strobe_bits |
			     (flash_data->hw_strobe_mask ? 0 : FLASH_2CH_STROBE_HW);

		rc = regmap_update_bits(flash_data->regmap,
					flash_data->reg_base + FLASH_2CH_STROBE_CTRL_REG,
					clear_mask, 0);
		if (rc)
			goto unlock;

		en_val = new_en ? (FLASH_2CH_ENABLE_MODULE |
				   qcom_flash_2ch_enable_bits(new_en)) : 0;

		rc = regmap_update_bits(flash_data->regmap,
					flash_data->reg_base + FLASH_2CH_ENABLE_CTRL_REG,
					FLASH_2CH_ENABLE_MASK, en_val);
		if (rc)
			goto unlock;

		flash_data->chan_en_bits = new_en;
		flash_data->sw_strobe_mask = new_sw;
		if (!new_en)
			flash_data->active_timer_reg = 0;
		led->enabled = false;
		goto unlock;
	}

	if (flash_data->torch_chan_mask || flash_data->hw_strobe_mask) {
		rc = -EBUSY;
		goto unlock;
	}

	rc = qcom_flash_2ch_program_flash(led, &timer_reg);
	if (rc)
		goto unlock;

	prev_en_val = flash_data->chan_en_bits ?
		(FLASH_2CH_ENABLE_MODULE |
		 qcom_flash_2ch_enable_bits(flash_data->chan_en_bits)) : 0;
	en_val = FLASH_2CH_ENABLE_MODULE |
		 qcom_flash_2ch_enable_bits(flash_data->chan_en_bits | chan_mask);
	rc = regmap_update_bits(flash_data->regmap,
				flash_data->reg_base + FLASH_2CH_ENABLE_CTRL_REG,
				FLASH_2CH_ENABLE_MASK, en_val);
	if (rc)
		goto unlock;

	/* Force a rising edge if this channel's strobe bit is already asserted */
	rc = regmap_update_bits(flash_data->regmap,
				flash_data->reg_base + FLASH_2CH_STROBE_CTRL_REG,
				strobe_bits | FLASH_2CH_STROBE_HW, 0);
	if (rc) {
		regmap_update_bits(flash_data->regmap,
				   flash_data->reg_base + FLASH_2CH_ENABLE_CTRL_REG,
				   FLASH_2CH_ENABLE_MASK, prev_en_val);
		goto unlock;
	}

	rc = regmap_update_bits(flash_data->regmap,
				flash_data->reg_base + FLASH_2CH_STROBE_CTRL_REG,
				strobe_bits, strobe_bits);
	if (rc) {
		regmap_update_bits(flash_data->regmap,
				   flash_data->reg_base + FLASH_2CH_ENABLE_CTRL_REG,
				   FLASH_2CH_ENABLE_MASK, prev_en_val);
		goto unlock;
	}

	flash_data->chan_en_bits |= chan_mask;
	flash_data->sw_strobe_mask |= chan_mask;
	flash_data->active_timer_reg = timer_reg;
	led->enabled = true;

unlock:
	mutex_unlock(&flash_data->lock);
	return rc;
}

static int qcom_flash_2ch_strobe_get(struct qcom_flash_led *led, bool *state)
{
	struct qcom_flash_data *flash_data = led->flash_data;
	u8 on_bits = qcom_flash_2ch_status_on_bits(qcom_flash_2ch_chan_mask(led));
	u32 status;
	int rc = 0;

	mutex_lock(&flash_data->lock);
	if (flash_data->shutting_down || flash_data->torch_chan_mask) {
		*state = false;
		goto unlock;
	}

	rc = regmap_read(flash_data->regmap,
			 flash_data->reg_base + FLASH_2CH_STATUS_REG, &status);
	if (!rc)
		*state = !!(status & on_bits);

unlock:
	mutex_unlock(&flash_data->lock);
	return rc;
}

static int qcom_flash_2ch_fault_get(struct qcom_flash_led *led, u32 *fault)
{
	struct qcom_flash_data *flash_data = led->flash_data;
	u8 timeout_bits = qcom_flash_2ch_timeout_bits(qcom_flash_2ch_chan_mask(led));
	u32 status;
	int rc;

	mutex_lock(&flash_data->lock);
	if (flash_data->shutting_down) {
		rc = -ESHUTDOWN;
		goto unlock;
	}

	rc = regmap_read(flash_data->regmap,
			 flash_data->reg_base + FLASH_2CH_STATUS_REG, &status);
	if (!rc)
		*fault = (status & timeout_bits) ? LED_FAULT_TIMEOUT : 0;

unlock:
	mutex_unlock(&flash_data->lock);
	return rc;
}

static int qcom_flash_2ch_torch_set(struct qcom_flash_led *led,
				    enum led_brightness brightness)
{
	struct qcom_flash_data *flash_data = led->flash_data;
	u8 chan_mask = qcom_flash_2ch_chan_mask(led);
	u8 strobe_bits = qcom_flash_2ch_strobe_bits(chan_mask);
	u32 current_ua, max_chan_ua, chan_ua, status;
	u8 curr_reg, max_reg, max_curr_reg, strobe_mask;
	int rc;

	mutex_lock(&flash_data->lock);
	if (flash_data->shutting_down) {
		rc = -ESHUTDOWN;
		goto unlock;
	}

	if (brightness == LED_OFF) {
		u8 new_torch;

		if (!(flash_data->torch_chan_mask & chan_mask)) {
			rc = 0;
			goto unlock;
		}

		new_torch = flash_data->torch_chan_mask & ~chan_mask;
		rc = regmap_update_bits(flash_data->regmap,
					flash_data->reg_base + FLASH_2CH_STROBE_CTRL_REG,
					strobe_bits | (flash_data->hw_strobe_mask ?
						       0 : FLASH_2CH_STROBE_HW), 0);
		if (rc)
			goto unlock;

		if (!new_torch) {
			rc = regmap_update_bits(flash_data->regmap,
						flash_data->reg_base + FLASH_2CH_ENABLE_CTRL_REG,
						FLASH_2CH_ENABLE_MASK, 0);
			if (rc)
				goto unlock;
		}

		flash_data->torch_chan_mask = new_torch;
		led->enabled = false;

		if (!new_torch)
			rc = qcom_flash_2ch_torch_reg_set(flash_data, false);
		goto unlock;
	}

	if (flash_data->hw_strobe_mask) {
		rc = -EBUSY;
		goto unlock;
	}

	if (flash_data->sw_strobe_mask) {
		rc = regmap_read(flash_data->regmap,
				 flash_data->reg_base + FLASH_2CH_STATUS_REG, &status);
		if (rc)
			goto unlock;

		if ((status & FLASH_2CH_STS_TIMEDOUT) &&
		    !(status & FLASH_2CH_STS_ANY_ON)) {
			rc = qcom_flash_2ch_reset_timeout(flash_data);
			if (rc)
				goto unlock;
		} else {
			rc = -EBUSY;
			goto unlock;
		}
	}

	max_chan_ua = min_t(u32, led->max_torch_current_ua / led->chan_count,
			    FLASH_2CH_TORCH_CURRENT_MAX_UA);
	current_ua = DIV_ROUND_CLOSEST(brightness * led->max_torch_current_ua, LED_FULL);
	chan_ua = clamp_t(u32, DIV_ROUND_CLOSEST(current_ua, led->chan_count),
			  FLASH_IRES_UA, max_chan_ua);
	max_curr_reg = qcom_flash_2ch_ua_to_reg(max_chan_ua, FLASH_2CH_TORCH_MAX_LEVEL);
	curr_reg = (chan_ua >= FLASH_IRES_UA) ?
		min_t(u8, DIV_ROUND_CLOSEST(chan_ua - FLASH_IRES_UA, FLASH_IRES_UA),
		      max_curr_reg) : 0;

	rc = qcom_flash_2ch_set_chan_curr(led, curr_reg);
	if (rc)
		goto unlock;

	if (flash_data->torch_chan_mask) {
		rc = qcom_flash_2ch_clear_status(flash_data);
		if (rc)
			goto unlock;
	} else {
		rc = regmap_read(flash_data->regmap,
				 flash_data->reg_base + FLASH_2CH_STATUS_REG, &status);
		if (rc)
			goto unlock;

		if ((status & FLASH_2CH_STS_TIMEDOUT) &&
		    !(status & FLASH_2CH_STS_ANY_ON)) {
			rc = regmap_update_bits(flash_data->regmap,
						flash_data->reg_base + FLASH_2CH_ENABLE_CTRL_REG,
						FLASH_2CH_ENABLE_MASK, 0);
			if (rc)
				goto unlock;
		}

		max_reg = min_t(u8, flash_data->torch_clamp, FLASH_2CH_TORCH_MAX_LEVEL);
		rc = regmap_update_bits(flash_data->regmap,
					flash_data->reg_base + FLASH_2CH_MAX_CURR_REG,
					FLASH_2CH_CURR_MASK, max_reg);
		if (rc)
			goto unlock;
	}

	rc = qcom_flash_2ch_torch_reg_set(flash_data, true);
	if (rc)
		goto err_off;

	rc = regmap_update_bits(flash_data->regmap,
				flash_data->reg_base + FLASH_2CH_ENABLE_CTRL_REG,
				FLASH_2CH_ENABLE_MASK, FLASH_2CH_ENABLE_MODULE);
	if (rc)
		goto err_off;

	strobe_mask = strobe_bits |
		      (flash_data->hw_strobe_mask ? 0 : FLASH_2CH_STROBE_HW);
	rc = regmap_update_bits(flash_data->regmap,
				flash_data->reg_base + FLASH_2CH_STROBE_CTRL_REG,
				strobe_mask, strobe_bits);
	if (rc)
		goto err_off;

	flash_data->torch_chan_mask |= chan_mask;
	led->enabled = true;
	goto unlock;

err_off:
	if (!flash_data->torch_chan_mask)
		qcom_flash_2ch_force_off(flash_data);
unlock:
	mutex_unlock(&flash_data->lock);
	return rc;
}

#if IS_ENABLED(CONFIG_V4L2_FLASH_LED_CLASS)
static int qcom_flash_2ch_external_strobe_set(struct qcom_flash_led *led, bool enable)
{
	struct qcom_flash_data *flash_data = led->flash_data;
	u8 chan_mask = qcom_flash_2ch_chan_mask(led);
	u8 strobe_bits = qcom_flash_2ch_strobe_bits(chan_mask);
	u8 en_val, prev_en_val, timer_reg;
	int rc;

	mutex_lock(&flash_data->lock);
	if (flash_data->shutting_down) {
		rc = -ESHUTDOWN;
		goto unlock;
	}

	if (!enable) {
		u8 new_en, new_hw;

		if (!(flash_data->hw_strobe_mask & chan_mask)) {
			rc = 0;
			goto unlock;
		}

		new_hw = flash_data->hw_strobe_mask & ~chan_mask;
		if (!new_hw) {
			rc = regmap_update_bits(flash_data->regmap,
						flash_data->reg_base + FLASH_2CH_STROBE_CTRL_REG,
						FLASH_2CH_STROBE_HW, 0);
			if (rc)
				goto unlock;
		}

		new_en = flash_data->chan_en_bits & ~chan_mask;
		en_val = new_en ? (FLASH_2CH_ENABLE_MODULE |
				   qcom_flash_2ch_enable_bits(new_en)) : 0;

		rc = regmap_update_bits(flash_data->regmap,
					flash_data->reg_base + FLASH_2CH_ENABLE_CTRL_REG,
					FLASH_2CH_ENABLE_MASK, en_val);
		if (rc)
			goto unlock;

		flash_data->hw_strobe_mask = new_hw;
		flash_data->chan_en_bits = new_en;
		if (!new_en)
			flash_data->active_timer_reg = 0;
		led->enabled = false;
		goto unlock;
	}

	if (flash_data->torch_chan_mask || flash_data->sw_strobe_mask) {
		rc = -EBUSY;
		goto unlock;
	}

	rc = qcom_flash_2ch_program_flash(led, &timer_reg);
	if (rc)
		goto unlock;

	prev_en_val = flash_data->chan_en_bits ?
		(FLASH_2CH_ENABLE_MODULE |
		 qcom_flash_2ch_enable_bits(flash_data->chan_en_bits)) : 0;
	en_val = FLASH_2CH_ENABLE_MODULE |
		 qcom_flash_2ch_enable_bits(flash_data->chan_en_bits | chan_mask);
	rc = regmap_update_bits(flash_data->regmap,
				flash_data->reg_base + FLASH_2CH_ENABLE_CTRL_REG,
				FLASH_2CH_ENABLE_MASK, en_val);
	if (rc)
		goto unlock;

	rc = regmap_update_bits(flash_data->regmap,
				flash_data->reg_base + FLASH_2CH_STROBE_CTRL_REG,
				FLASH_2CH_STROBE_HW | strobe_bits,
				FLASH_2CH_STROBE_HW);
	if (rc) {
		regmap_update_bits(flash_data->regmap,
				   flash_data->reg_base + FLASH_2CH_ENABLE_CTRL_REG,
				   FLASH_2CH_ENABLE_MASK, prev_en_val);
		goto unlock;
	}

	flash_data->chan_en_bits |= chan_mask;
	flash_data->hw_strobe_mask |= chan_mask;
	flash_data->active_timer_reg = timer_reg;
	led->enabled = true;

unlock:
	mutex_unlock(&flash_data->lock);
	return rc;
}
#endif

static void qcom_flash_2ch_shutdown(struct qcom_flash_data *flash_data)
{
	mutex_lock(&flash_data->lock);
	flash_data->shutting_down = true;
	qcom_flash_2ch_force_off(flash_data);
	qcom_flash_2ch_clear_state(flash_data);
	mutex_unlock(&flash_data->lock);
}

static const struct qcom_flash_hw_ops qcom_flash_2ch_ops = {
	.init = qcom_flash_2ch_init,
	.flash_strobe_set = qcom_flash_2ch_strobe_set,
	.flash_strobe_get = qcom_flash_2ch_strobe_get,
	.flash_fault_get = qcom_flash_2ch_fault_get,
	.torch_brightness_set = qcom_flash_2ch_torch_set,
#if IS_ENABLED(CONFIG_V4L2_FLASH_LED_CLASS)
	.external_strobe_set = qcom_flash_2ch_external_strobe_set,
#endif
	.shutdown = qcom_flash_2ch_shutdown,
};

static inline struct qcom_flash_led *flcdev_to_qcom_fled(struct led_classdev_flash *flcdev)
{
	return container_of(flcdev, struct qcom_flash_led, flash);
}

static int qcom_flash_brightness_set(struct led_classdev_flash *fled_cdev, u32 brightness)
{
	struct qcom_flash_led *led = flcdev_to_qcom_fled(fled_cdev);

	led->flash_current_ua = min_t(u32, led->max_flash_current_ua, brightness);
	return 0;
}

static int qcom_flash_timeout_set(struct led_classdev_flash *fled_cdev, u32 timeout)
{
	struct qcom_flash_led *led = flcdev_to_qcom_fled(fled_cdev);

	led->flash_timeout_ms = timeout / USEC_PER_MSEC;
	return 0;
}

static int qcom_flash_strobe_set(struct led_classdev_flash *fled_cdev, bool state)
{
	struct qcom_flash_led *led = flcdev_to_qcom_fled(fled_cdev);

	return led->flash_data->hw_ops->flash_strobe_set(led, state);
}

static int qcom_flash_strobe_get(struct led_classdev_flash *fled_cdev, bool *state)
{
	struct qcom_flash_led *led = flcdev_to_qcom_fled(fled_cdev);

	return led->flash_data->hw_ops->flash_strobe_get(led, state);
}

static int qcom_flash_fault_get(struct led_classdev_flash *fled_cdev, u32 *fault)
{
	struct qcom_flash_led *led = flcdev_to_qcom_fled(fled_cdev);

	return led->flash_data->hw_ops->flash_fault_get(led, fault);
}

static int qcom_flash_led_brightness_set(struct led_classdev *led_cdev,
					 enum led_brightness brightness)
{
	struct led_classdev_flash *fled_cdev = lcdev_to_flcdev(led_cdev);
	struct qcom_flash_led *led = flcdev_to_qcom_fled(fled_cdev);

	return led->flash_data->hw_ops->torch_brightness_set(led, brightness);
}

static const struct led_flash_ops qcom_flash_ops = {
	.flash_brightness_set = qcom_flash_brightness_set,
	.strobe_set = qcom_flash_strobe_set,
	.strobe_get = qcom_flash_strobe_get,
	.timeout_set = qcom_flash_timeout_set,
	.fault_get = qcom_flash_fault_get,
};

#if IS_ENABLED(CONFIG_V4L2_FLASH_LED_CLASS)
static int qcom_flash_external_strobe_set(struct v4l2_flash *v4l2_flash, bool enable)
{
	struct led_classdev_flash *fled_cdev = v4l2_flash->fled_cdev;
	struct qcom_flash_led *led = flcdev_to_qcom_fled(fled_cdev);

	return led->flash_data->hw_ops->external_strobe_set(led, enable);
}

static enum led_brightness
qcom_flash_intensity_to_led_brightness(struct v4l2_flash *v4l2_flash, s32 intensity)
{
	struct led_classdev_flash *fled_cdev = v4l2_flash->fled_cdev;
	struct qcom_flash_led *led = flcdev_to_qcom_fled(fled_cdev);
	u32 current_ua;

	if (intensity <= 0)
		return LED_OFF;

	current_ua = min_t(u32, intensity, led->max_torch_current_ua);
	return DIV_ROUND_CLOSEST(current_ua * LED_FULL, led->max_torch_current_ua);
}

static s32 qcom_flash_brightness_to_led_intensity(struct v4l2_flash *v4l2_flash,
						  enum led_brightness brightness)
{
	struct led_classdev_flash *fled_cdev = v4l2_flash->fled_cdev;
	struct qcom_flash_led *led = flcdev_to_qcom_fled(fled_cdev);

	return DIV_ROUND_CLOSEST(brightness * led->max_torch_current_ua, LED_FULL);
}

static const struct v4l2_flash_ops qcom_v4l2_flash_ops = {
	.external_strobe_set = qcom_flash_external_strobe_set,
	.intensity_to_led_brightness = qcom_flash_intensity_to_led_brightness,
	.led_brightness_to_intensity = qcom_flash_brightness_to_led_intensity,
};

static void qcom_flash_v4l2_release(void *data)
{
	v4l2_flash_release(data);
}

static int
qcom_flash_v4l2_init(struct device *dev, struct qcom_flash_led *led,
		     struct fwnode_handle *fwnode)
{
	struct qcom_flash_data *flash_data = led->flash_data;
	struct v4l2_flash_config v4l2_cfg = { 0 };
	struct led_flash_setting *intensity = &v4l2_cfg.intensity;
	struct v4l2_flash *v4l2_flash;

	if (!(led->flash.led_cdev.flags & LED_DEV_CAP_FLASH))
		return 0;

	intensity->min = flash_data->torch_ires_ua * led->chan_count;
	intensity->step = intensity->min;
	intensity->max = led->max_torch_current_ua;
	intensity->val = min_t(u32, intensity->max, TORCH_CURRENT_DEFAULT_UA);

	strscpy(v4l2_cfg.dev_name, led->flash.led_cdev.dev->kobj.name,
		sizeof(v4l2_cfg.dev_name));

	v4l2_cfg.has_external_strobe = true;
	v4l2_cfg.flash_faults = flash_data->flash_faults;

	v4l2_flash = v4l2_flash_init(dev, fwnode, &led->flash, &qcom_v4l2_flash_ops, &v4l2_cfg);
	if (IS_ERR(v4l2_flash))
		return PTR_ERR(v4l2_flash);

	return devm_add_action_or_reset(dev, qcom_flash_v4l2_release, v4l2_flash);
}
#else
static int
qcom_flash_v4l2_init(struct device *dev, struct qcom_flash_led *led,
		     struct fwnode_handle *fwnode)
{
	return 0;
}
#endif

static int qcom_flash_parse_led_dt(struct device *dev,
				   struct fwnode_handle *node,
				   struct qcom_flash_led *led)
{
	struct qcom_flash_data *flash_data = led->flash_data;
	struct led_classdev_flash *flash = &led->flash;
	struct led_flash_setting *brightness, *timeout;
	u32 current_ua, timeout_us;
	u32 channels[4];
	int i, rc, count;
	u8 torch_clamp;

	count = fwnode_property_count_u32(node, "led-sources");
	if (count <= 0) {
		dev_err(dev, "No led-sources specified\n");
		return -ENODEV;
	}

	if (count > flash_data->max_channels) {
		dev_err(dev, "led-sources count %u exceeds maximum channel count %u\n",
			count, flash_data->max_channels);
		return -EINVAL;
	}

	rc = fwnode_property_read_u32_array(node, "led-sources", channels, count);
	if (rc < 0) {
		dev_err(dev, "Failed to read led-sources property, rc=%d\n", rc);
		return rc;
	}

	led->chan_count = count;
	led->chan_id = devm_kcalloc(dev, count, sizeof(u8), GFP_KERNEL);
	if (!led->chan_id)
		return -ENOMEM;

	for (i = 0; i < count; i++) {
		if (channels[i] == 0 || channels[i] > flash_data->max_channels) {
			dev_err(dev, "led-source out of HW support range [1-%u]\n",
				flash_data->max_channels);
			return -EINVAL;
		}

		/* Make chan_id indexing from 0 */
		led->chan_id[i] = channels[i] - 1;
	}

	rc = fwnode_property_read_u32(node, "led-max-microamp", &current_ua);
	if (rc < 0) {
		dev_err(dev, "Failed to read led-max-microamp property, rc=%d\n", rc);
		return rc;
	}

	if (current_ua < flash_data->torch_ires_ua * led->chan_count) {
		dev_err(dev, "led-max-microamp %u below minimum %u\n",
			current_ua, flash_data->torch_ires_ua * led->chan_count);
		return -EINVAL;
	}

	current_ua = min_t(u32, current_ua, flash_data->max_torch_current_ua * led->chan_count);
	led->max_torch_current_ua = current_ua;

	torch_clamp = (current_ua / led->chan_count) / flash_data->torch_ires_ua;
	if (torch_clamp != 0)
		torch_clamp--;

	flash_data->torch_clamp = max_t(u8, flash_data->torch_clamp, torch_clamp);

	if (fwnode_property_present(node, "flash-max-microamp")) {
		flash->led_cdev.flags |= LED_DEV_CAP_FLASH;

		rc = fwnode_property_read_u32(node, "flash-max-microamp", &current_ua);
		if (rc < 0) {
			dev_err(dev, "Failed to read flash-max-microamp property, rc=%d\n",
				rc);
			return rc;
		}

		if (current_ua < FLASH_IRES_UA * led->chan_count) {
			dev_err(dev, "flash-max-microamp %u below minimum %u\n",
				current_ua, FLASH_IRES_UA * led->chan_count);
			return -EINVAL;
		}

		current_ua = min_t(u32, current_ua,
				   flash_data->max_flash_current_ua * led->chan_count);
		current_ua = min_t(u32, current_ua, flash_data->max_total_current_ua);

		/* Initialize flash class LED device brightness settings */
		brightness = &flash->brightness;
		brightness->min = brightness->step = FLASH_IRES_UA * led->chan_count;
		brightness->max = current_ua;
		brightness->val = min_t(u32, current_ua, FLASH_CURRENT_DEFAULT_UA);

		led->max_flash_current_ua = current_ua;
		led->flash_current_ua = brightness->val;

		flash_data->max_flash_curr_reg =
			max_t(u8, flash_data->max_flash_curr_reg,
			      qcom_flash_2ch_ua_to_reg(current_ua / led->chan_count,
						       FLASH_2CH_MAX_LEVEL));

		rc = fwnode_property_read_u32(node, "flash-max-timeout-us", &timeout_us);
		if (rc < 0) {
			dev_err(dev, "Failed to read flash-max-timeout-us property, rc=%d\n",
				rc);
			return rc;
		}

		if (timeout_us < FLASH_TIMEOUT_STEP_US) {
			dev_err(dev, "flash-max-timeout-us %u below minimum %u\n",
				timeout_us, FLASH_TIMEOUT_STEP_US);
			return -EINVAL;
		}

		timeout_us = min_t(u32, timeout_us, FLASH_TIMEOUT_MAX_US);

		/* Initialize flash class LED device timeout settings */
		timeout = &flash->timeout;
		timeout->min = timeout->step = FLASH_TIMEOUT_STEP_US;
		timeout->val = timeout->max = timeout_us;

		led->max_timeout_ms = led->flash_timeout_ms = timeout_us / USEC_PER_MSEC;

		flash->ops = &qcom_flash_ops;
	}

	flash->led_cdev.brightness_set_blocking = qcom_flash_led_brightness_set;
	return 0;
}

static int qcom_flash_register_led_device(struct device *dev,
					  struct fwnode_handle *node,
					  struct qcom_flash_led *led)
{
	struct led_init_data init_data = {
		.fwnode = node,
		.devicename = NULL,
		.default_label = NULL,
		.devname_mandatory = false,
	};
	int rc;

	rc = devm_led_classdev_flash_register_ext(dev, &led->flash, &init_data);
	if (rc < 0) {
		dev_err(dev, "Register flash LED classdev failed, rc=%d\n", rc);
		return rc;
	}

	return qcom_flash_v4l2_init(dev, led, node);
}

static void qcom_flash_led_shutdown_action(void *data)
{
	struct qcom_flash_data *flash_data = data;

	if (flash_data->hw_ops->shutdown)
		flash_data->hw_ops->shutdown(flash_data);
}

static void qcom_mvflash_setup(struct qcom_flash_data *flash_data)
{
	flash_data->hw_ops = &qcom_mvflash_ops;
	flash_data->torch_ires_ua = TORCH_IRES_UA;
	flash_data->max_flash_current_ua = FLASH_CURRENT_MAX_UA;
	flash_data->max_torch_current_ua = TORCH_CURRENT_MAX_UA;
	flash_data->max_total_current_ua = FLASH_TOTAL_CURRENT_MAX_UA;
	flash_data->flash_faults = MVFLASH_FAULTS;
}

static int qcom_flash_led_probe(struct platform_device *pdev)
{
	struct qcom_flash_data *flash_data;
	struct device *dev = &pdev->dev;
	struct regmap *regmap;
	struct reg_field *regs;
	int count, i, rc;
	u32 val, reg_base;

	flash_data = devm_kzalloc_obj(dev, *flash_data);
	if (!flash_data)
		return -ENOMEM;

	regmap = dev_get_regmap(dev->parent, NULL);
	if (!regmap) {
		dev_err(dev, "Failed to get parent regmap\n");
		return -EINVAL;
	}

	rc = fwnode_property_read_u32(dev->fwnode, "reg", &reg_base);
	if (rc < 0) {
		dev_err(dev, "Failed to get register base address, rc=%d\n", rc);
		return rc;
	}

	flash_data->regmap = regmap;
	flash_data->reg_base = reg_base;

	rc = regmap_read(regmap, reg_base + FLASH_TYPE_REG, &val);
	if (rc < 0) {
		dev_err(dev, "Read flash LED module type failed, rc=%d\n", rc);
		return rc;
	}

	if (val != FLASH_TYPE_VAL) {
		dev_err(dev, "type %#x is not a flash LED module\n", val);
		return -ENODEV;
	}

	rc = regmap_read(regmap, reg_base + FLASH_SUBTYPE_REG, &val);
	if (rc < 0) {
		dev_err(dev, "Read flash LED module subtype failed, rc=%d\n", rc);
		return rc;
	}

	if (val == FLASH_SUBTYPE_2CH_PMI8950_VAL) {
		regs = NULL;
		flash_data->hw_type = QCOM_FLASH_2CH;
		flash_data->max_channels = 2;
		flash_data->hw_ops = &qcom_flash_2ch_ops;
		flash_data->torch_ires_ua = FLASH_IRES_UA;
		flash_data->max_flash_current_ua = FLASH_2CH_CURRENT_MAX_UA;
		flash_data->max_torch_current_ua = FLASH_2CH_TORCH_CURRENT_MAX_UA;
		flash_data->max_total_current_ua = FLASH_TOTAL_CURRENT_MAX_UA;
		flash_data->flash_faults = LED_FAULT_TIMEOUT;
	} else if (val == FLASH_SUBTYPE_3CH_PM8150_VAL) {
		flash_data->hw_type = QCOM_MVFLASH_3CH;
		flash_data->max_channels = 3;
		regs = devm_kmemdup(dev, mvflash_3ch_regs, sizeof(mvflash_3ch_regs),
				    GFP_KERNEL);
		if (!regs)
			return -ENOMEM;
	} else if (val == FLASH_SUBTYPE_3CH_PMI8998_VAL) {
		flash_data->hw_type = QCOM_MVFLASH_3CH;
		flash_data->max_channels = 3;
		regs = devm_kmemdup(dev, mvflash_3ch_pmi8998_regs,
				    sizeof(mvflash_3ch_pmi8998_regs), GFP_KERNEL);
		if (!regs)
			return -ENOMEM;
	} else if (val == FLASH_SUBTYPE_4CH_VAL) {
		flash_data->hw_type = QCOM_MVFLASH_4CH;
		flash_data->max_channels = 4;
		regs = devm_kmemdup(dev, mvflash_4ch_regs, sizeof(mvflash_4ch_regs),
				    GFP_KERNEL);
		if (!regs)
			return -ENOMEM;

		rc = regmap_read(regmap, reg_base + FLASH_REVISION_REG, &val);
		if (rc < 0) {
			dev_err(dev, "Failed to read flash LED module revision, rc=%d\n", rc);
			return rc;
		}

		flash_data->revision = val;
	} else {
		dev_err(dev, "flash LED subtype %#x is not yet supported\n", val);
		return -ENODEV;
	}

	if (regs) {
		qcom_mvflash_setup(flash_data);

		for (i = 0; i < REG_MAX_COUNT; i++)
			regs[i].reg += reg_base;

		rc = devm_regmap_field_bulk_alloc(dev, regmap, flash_data->r_fields,
						  regs, REG_MAX_COUNT);
		if (rc < 0) {
			dev_err(dev, "Failed to allocate regmap field, rc=%d\n", rc);
			return rc;
		}
		devm_kfree(dev, regs); /* devm_regmap_field_bulk_alloc() makes copies */
	}

	platform_set_drvdata(pdev, flash_data);

	rc = devm_mutex_init(dev, &flash_data->lock);
	if (rc)
		return rc;

	count = device_get_child_node_count(dev);
	if (count == 0 || count > flash_data->max_channels) {
		dev_err(dev, "No child or child count exceeds %d\n", flash_data->max_channels);
		return -EINVAL;
	}

	flash_data->leds = devm_kzalloc_objs(dev, *flash_data->leds, count);
	if (!flash_data->leds)
		return -ENOMEM;

	device_for_each_child_node_scoped(dev, child) {
		struct qcom_flash_led *led = &flash_data->leds[flash_data->leds_count];

		led->flash_data = flash_data;
		rc = qcom_flash_parse_led_dt(dev, child, led);
		if (rc < 0)
			return rc;

		flash_data->leds_count++;
	}

	rc = flash_data->hw_ops->init(dev, flash_data);
	if (rc < 0)
		return rc;

	rc = devm_add_action_or_reset(dev, qcom_flash_led_shutdown_action, flash_data);
	if (rc)
		return rc;

	i = 0;
	device_for_each_child_node_scoped(dev, child) {
		rc = qcom_flash_register_led_device(dev, child,
						    &flash_data->leds[i]);
		if (rc < 0)
			return rc;
		i++;
	}

	return 0;
}

static void qcom_flash_led_shutdown(struct platform_device *pdev)
{
	struct qcom_flash_data *flash_data = platform_get_drvdata(pdev);

	if (flash_data->hw_ops->shutdown)
		flash_data->hw_ops->shutdown(flash_data);
}

static const struct of_device_id qcom_flash_led_match_table[] = {
	{ .compatible = "qcom,spmi-flash-led" },
	{ }
};

MODULE_DEVICE_TABLE(of, qcom_flash_led_match_table);
static struct platform_driver qcom_flash_led_driver = {
	.driver = {
		.name = "leds-qcom-flash",
		.of_match_table = qcom_flash_led_match_table,
	},
	.probe = qcom_flash_led_probe,
	.shutdown = qcom_flash_led_shutdown,
};

module_platform_driver(qcom_flash_led_driver);

MODULE_DESCRIPTION("QCOM Flash LED driver");
MODULE_LICENSE("GPL");
