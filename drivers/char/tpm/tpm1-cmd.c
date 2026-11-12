// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2004 IBM Corporation
 * Copyright (C) 2014 Intel Corporation
 *
 * Authors:
 * Leendert van Doorn <leendert@watson.ibm.com>
 * Dave Safford <safford@watson.ibm.com>
 * Reiner Sailer <sailer@watson.ibm.com>
 * Kylene Hall <kjhall@us.ibm.com>
 *
 * Device driver for TCG/TCPA TPM (trusted platform module).
 * Specifications at www.trustedcomputinggroup.org
 */

#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/freezer.h>
#include <linux/tpm_eventlog.h>

#include "tpm.h"

/*
 * Array with one entry per ordinal defining the maximum amount
 * of time the chip could take to return the result.  The ordinal
 * designation of short, medium or long is defined in a table in
 * TCG Specification TPM Main Part 2 TPM Structures Section 17. The
 * values of the SHORT, MEDIUM, and LONG durations are retrieved
 * from the chip during initialization with a call to tpm_get_timeouts.
 */
static const u8 tpm1_ordinal_duration[TPM_MAX_ORDINAL] = {
	TPM_LIMIT_DEFAULT,	/* 0 */
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,	/* 5 */
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_SHORT,	/* 10 */
	TPM_LIMIT_SHORT,
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_LONG,
	TPM_LIMIT_LONG,
	TPM_LIMIT_MEDIUM,	/* 15 */
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_LONG,
	TPM_LIMIT_SHORT,	/* 20 */
	TPM_LIMIT_SHORT,
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_SHORT,	/* 25 */
	TPM_LIMIT_SHORT,
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_MEDIUM,	/* 30 */
	TPM_LIMIT_LONG,
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,	/* 35 */
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_MEDIUM,	/* 40 */
	TPM_LIMIT_LONG,
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,	/* 45 */
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_LONG,
	TPM_LIMIT_MEDIUM,	/* 50 */
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,	/* 55 */
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_MEDIUM,	/* 60 */
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_MEDIUM,	/* 65 */
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_SHORT,	/* 70 */
	TPM_LIMIT_SHORT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,	/* 75 */
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_LONG,		/* 80 */
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_LONG,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_DEFAULT,	/* 85 */
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_SHORT,	/* 90 */
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_DEFAULT,	/* 95 */
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_MEDIUM,	/* 100 */
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,	/* 105 */
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_SHORT,	/* 110 */
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,	/* 115 */
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_LONG,		/* 120 */
	TPM_LIMIT_LONG,
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,	/* 125 */
	TPM_LIMIT_SHORT,
	TPM_LIMIT_LONG,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,	/* 130 */
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_DEFAULT,	/* 135 */
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_SHORT,	/* 140 */
	TPM_LIMIT_SHORT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,	/* 145 */
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_SHORT,	/* 150 */
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_DEFAULT,	/* 155 */
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_SHORT,	/* 160 */
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,	/* 165 */
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_LONG,		/* 170 */
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,	/* 175 */
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_MEDIUM,	/* 180 */
	TPM_LIMIT_SHORT,
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_MEDIUM,	/* 185 */
	TPM_LIMIT_SHORT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,	/* 190 */
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,	/* 195 */
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_SHORT,	/* 200 */
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,	/* 205 */
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_MEDIUM,	/* 210 */
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_DEFAULT,	/* 215 */
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,	/* 220 */
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_SHORT,
	TPM_LIMIT_DEFAULT,	/* 225 */
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_SHORT,	/* 230 */
	TPM_LIMIT_LONG,
	TPM_LIMIT_MEDIUM,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,	/* 235 */
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_SHORT,	/* 240 */
	TPM_LIMIT_DEFAULT,
	TPM_LIMIT_MEDIUM,
};

/**
 * tpm1_duration_limit() - the execution class of a TPM 1.x command
 * @ordinal: TPM command ordinal.
 *
 * Return: The limit that bounds the execution of @ordinal.
 */
enum tpm_limit tpm1_duration_limit(u32 ordinal)
{
	/*
	 * The table covers protected commands, where the upper 16 bits are 0.
	 * The few other ordinals use the DEFAULT limit.
	 */
	if (ordinal >= TPM_MAX_ORDINAL)
		return TPM_LIMIT_DEFAULT;

	return tpm1_ordinal_duration[ordinal];
}

/**
 * tpm1_startup() - turn on the TPM
 * @chip: TPM chip to use
 *
 * Normally the firmware should start the TPM. This function is provided as a
 * workaround if this does not happen. A legal case for this could be for
 * example when a TPM emulator is used.
 *
 * Return: same as tpm_transmit_cmd()
 */
static int tpm1_startup(struct tpm_chip *chip)
{
	struct tpm_buf *buf __free(kfree) = NULL;

	dev_info(&chip->dev, "starting up the TPM manually\n");

	buf = kzalloc(TPM_BUFSIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	tpm_buf_init(buf, TPM_BUFSIZE);
	tpm_buf_reset(buf, TPM_TAG_RQU_COMMAND, TPM_ORD_STARTUP);
	tpm_buf_append_u16(buf, TPM_ST_CLEAR);
	return tpm_transmit_cmd(chip, buf, 0, "attempting to start the TPM");
}

/*
 * Set the "[adjusted]" flags that sysfs shows, and log the reported and final
 * values, when a final value differs from what the chip sent.
 */
static void tpm1_report_adjusted(struct tpm_chip *chip, const u32 *raw,
				 unsigned long mask)
{
	const struct tpm_limit_entry *e = chip->limits.entry;
	unsigned long changed = 0;
	int limit;

	for_each_set_bit(limit, &mask, TPM_NR_LIMITS) {
		if (e[limit].time_us != raw[limit])
			changed |= BIT(limit);
	}

	chip->timeout_adjusted = changed & TPM_LIMIT_INTF_MASK;
	chip->duration_adjusted = changed & TPM1_LIMIT_DURATION_MASK;

	if (chip->timeout_adjusted)
		dev_info(&chip->dev, HW_ERR "Adjusting reported timeouts: A %u->%uus B %u->%uus C %u->%uus D %u->%uus\n",
			 raw[TPM_LIMIT_A], e[TPM_LIMIT_A].time_us,
			 raw[TPM_LIMIT_B], e[TPM_LIMIT_B].time_us,
			 raw[TPM_LIMIT_C], e[TPM_LIMIT_C].time_us,
			 raw[TPM_LIMIT_D], e[TPM_LIMIT_D].time_us);

	if (chip->duration_adjusted)
		dev_info(&chip->dev, HW_ERR "Adjusting reported durations: SHORT %u->%uus MEDIUM %u->%uus LONG %u->%uus\n",
			 raw[TPM_LIMIT_SHORT], e[TPM_LIMIT_SHORT].time_us,
			 raw[TPM_LIMIT_MEDIUM], e[TPM_LIMIT_MEDIUM].time_us,
			 raw[TPM_LIMIT_LONG], e[TPM_LIMIT_LONG].time_us);
}

int tpm1_get_timeouts(struct tpm_chip *chip)
{
	unsigned long mask = TPM_LIMIT_INTF_MASK;
	u32 reported[TPM_NR_LIMITS] = {};
	u32 raw[TPM_NR_LIMITS] = {};
	u64 val[TPM_NR_LIMITS];	/* u64 so the scaling by 1000 cannot overflow */
	cap_t cap;
	ssize_t rc;
	int limit;

	rc = tpm1_getcap(chip, TPM_CAP_PROP_TIS_TIMEOUT, &cap, NULL,
			 sizeof(cap.timeout));
	if (rc == TPM_ERR_INVALID_POSTINIT) {
		if (tpm1_startup(chip))
			return rc;

		rc = tpm1_getcap(chip, TPM_CAP_PROP_TIS_TIMEOUT, &cap,
				 "attempting to determine the timeouts",
				 sizeof(cap.timeout));
	}

	if (rc) {
		dev_err(&chip->dev, "A TPM error (%zd) occurred attempting to determine the timeouts\n",
			rc);
		return rc;
	}

	raw[TPM_LIMIT_A] = be32_to_cpu(cap.timeout.a);
	raw[TPM_LIMIT_B] = be32_to_cpu(cap.timeout.b);
	raw[TPM_LIMIT_C] = be32_to_cpu(cap.timeout.c);
	raw[TPM_LIMIT_D] = be32_to_cpu(cap.timeout.d);

	rc = tpm1_getcap(chip, TPM_CAP_PROP_TIS_DURATION, &cap,
			 "attempting to determine the durations",
			  sizeof(cap.duration));
	if (!rc) {
		raw[TPM_LIMIT_SHORT] = be32_to_cpu(cap.duration.tpm_short);
		raw[TPM_LIMIT_MEDIUM] = be32_to_cpu(cap.duration.tpm_medium);
		raw[TPM_LIMIT_LONG] = be32_to_cpu(cap.duration.tpm_long);
		mask |= TPM1_LIMIT_DURATION_MASK;
	}

	for (limit = 0; limit < TPM_NR_LIMITS; limit++)
		val[limit] = raw[limit];

	/* TIMEOUT_A below 1000 means the four timeouts are in milliseconds. */
	if (val[TPM_LIMIT_A] && val[TPM_LIMIT_A] < 1000) {
		for (limit = TPM_LIMIT_A; limit <= TPM_LIMIT_D; limit++)
			val[limit] *= 1000;
	}

	/* The Broadcom BCM0102 chipset in a Dell Latitude D820 gets the above
	 * value wrong and apparently reports msecs rather than usecs. So we
	 * fix up the resulting too-small TPM_SHORT value to make things work.
	 * We also scale the TPM_MEDIUM and -_LONG values by 1000.
	 */
	if ((mask & BIT(TPM_LIMIT_SHORT)) &&
	    val[TPM_LIMIT_SHORT] < 10 * USEC_PER_MSEC) {
		val[TPM_LIMIT_SHORT] = USEC_PER_SEC;
		val[TPM_LIMIT_MEDIUM] *= 1000;
		val[TPM_LIMIT_LONG] *= 1000;
	}

	for_each_set_bit(limit, &mask, TPM_NR_LIMITS)
		reported[limit] = min_t(u64, val[limit], U32_MAX);

	/* The reported timeouts apply even when the durations query failed. */
	tpm_limits_update(chip, reported);
	tpm1_report_adjusted(chip, raw, mask);
	if (rc)
		return rc;

	chip->flags |= TPM_CHIP_FLAG_HAVE_TIMEOUTS;
	return 0;
}

int tpm1_pcr_extend(struct tpm_chip *chip, u32 pcr_idx, const u8 *hash,
		    const char *log_msg)
{
	struct tpm_buf *buf __free(kfree) = kzalloc(TPM_BUFSIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	tpm_buf_init(buf, TPM_BUFSIZE);
	tpm_buf_reset(buf, TPM_TAG_RQU_COMMAND, TPM_ORD_PCR_EXTEND);
	tpm_buf_append_u32(buf, pcr_idx);
	tpm_buf_append(buf, hash, TPM_DIGEST_SIZE);

	return tpm_transmit_cmd(chip, buf, TPM_DIGEST_SIZE, log_msg);
}

ssize_t tpm1_getcap(struct tpm_chip *chip, u32 subcap_id, cap_t *cap,
		    const char *desc, size_t min_cap_length)
{
	int rc;

	struct tpm_buf *buf __free(kfree) = kzalloc(TPM_BUFSIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	tpm_buf_init(buf, TPM_BUFSIZE);
	tpm_buf_reset(buf, TPM_TAG_RQU_COMMAND, TPM_ORD_GET_CAP);

	if (subcap_id == TPM_CAP_VERSION_1_1 ||
	    subcap_id == TPM_CAP_VERSION_1_2) {
		tpm_buf_append_u32(buf, subcap_id);
		tpm_buf_append_u32(buf, 0);
	} else {
		if (subcap_id == TPM_CAP_FLAG_PERM ||
		    subcap_id == TPM_CAP_FLAG_VOL)
			tpm_buf_append_u32(buf, TPM_CAP_FLAG);
		else
			tpm_buf_append_u32(buf, TPM_CAP_PROP);

		tpm_buf_append_u32(buf, 4);
		tpm_buf_append_u32(buf, subcap_id);
	}

	rc = tpm_transmit_cmd(chip, buf, min_cap_length, desc);
	if (!rc)
		*cap = *(cap_t *)&buf->data[TPM_HEADER_SIZE + 4];

	return rc;
}
EXPORT_SYMBOL_GPL(tpm1_getcap);

/**
 * tpm1_get_random() - get random bytes from the TPM's RNG
 * @chip:	a &struct tpm_chip instance
 * @dest:	destination buffer for the random bytes
 * @max:	the maximum number of bytes to write to @dest
 *
 * Return:
 * *  number of bytes read
 * * -errno (positive TPM return codes are masked to -EIO)
 */
int tpm1_get_random(struct tpm_chip *chip, u8 *dest, size_t max)
{
	struct tpm1_get_random_out *out;
	struct tpm_buf *buf __free(kfree) = NULL;
	u32 num_bytes =  min_t(u32, max, TPM_MAX_RNG_DATA);
	u32 total = 0;
	int retries = 5;
	u32 recd;
	int rc;

	buf = kzalloc(TPM_BUFSIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	tpm_buf_init(buf, TPM_BUFSIZE);
	tpm_buf_reset(buf, TPM_TAG_RQU_COMMAND, TPM_ORD_GET_RANDOM);

	do {
		tpm_buf_append_u32(buf, num_bytes);

		rc = tpm_transmit_cmd(chip, buf, sizeof(out->rng_data_len),
				      "attempting get random");
		if (rc) {
			if (rc > 0)
				rc = -EIO;
			return rc;
		}

		out = (struct tpm1_get_random_out *)&buf->data[TPM_HEADER_SIZE];

		recd = be32_to_cpu(out->rng_data_len);
		if (recd > num_bytes)
			return -EFAULT;

		if (tpm_buf_length(buf) < TPM_HEADER_SIZE +
					  sizeof(out->rng_data_len) + recd)
			return -EFAULT;

		memcpy(dest, out->rng_data, recd);

		dest += recd;
		total += recd;
		num_bytes -= recd;

		tpm_buf_reset(buf, TPM_TAG_RQU_COMMAND, TPM_ORD_GET_RANDOM);
	} while (retries-- && total < max);

	rc = total ? (int)total : -EIO;

	return rc;
}

int tpm1_pcr_read(struct tpm_chip *chip, u32 pcr_idx, u8 *res_buf)
{
	int rc;

	struct tpm_buf *buf __free(kfree) = kzalloc(TPM_BUFSIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	tpm_buf_init(buf, TPM_BUFSIZE);
	tpm_buf_reset(buf, TPM_TAG_RQU_COMMAND, TPM_ORD_PCR_READ);
	tpm_buf_append_u32(buf, pcr_idx);

	rc = tpm_transmit_cmd(chip, buf, TPM_DIGEST_SIZE,
			      "attempting to read a pcr value");
	if (rc)
		return rc;

	if (tpm_buf_length(buf) < TPM_DIGEST_SIZE)
		return -EFAULT;

	memcpy(res_buf, &buf->data[TPM_HEADER_SIZE], TPM_DIGEST_SIZE);

	return rc;
}

/**
 * tpm1_continue_selftest() - run TPM's selftest
 * @chip: TPM chip to use
 *
 * Returns 0 on success, < 0 in case of fatal error or a value > 0 representing
 * a TPM error code.
 */
static int tpm1_continue_selftest(struct tpm_chip *chip)
{
	struct tpm_buf *buf __free(kfree) = kzalloc(TPM_BUFSIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	tpm_buf_init(buf, TPM_BUFSIZE);
	tpm_buf_reset(buf, TPM_TAG_RQU_COMMAND, TPM_ORD_CONTINUE_SELFTEST);
	return tpm_transmit_cmd(chip, buf, 0, "continue selftest");
}

/**
 * tpm1_do_selftest - have the TPM continue its selftest and wait until it
 *                   can receive further commands
 * @chip: TPM chip to use
 *
 * Returns 0 on success, < 0 in case of fatal error or a value > 0 representing
 * a TPM error code.
 */
int tpm1_do_selftest(struct tpm_chip *chip)
{
	int rc;
	unsigned int loops;
	unsigned int delay_msec = 100;
	unsigned long duration;
	u8 dummy[TPM_DIGEST_SIZE];

	duration = tpm_calc_ordinal_duration(chip, TPM_ORD_CONTINUE_SELFTEST);

	loops = jiffies_to_msecs(duration) / delay_msec;

	rc = tpm1_continue_selftest(chip);
	if (rc == TPM_ERR_INVALID_POSTINIT) {
		chip->flags |= TPM_CHIP_FLAG_ALWAYS_POWERED;
		dev_info(&chip->dev, "TPM not ready (%d)\n", rc);
	}
	/* This may fail if there was no TPM driver during a suspend/resume
	 * cycle; some may return 10 (BAD_ORDINAL), others 28 (FAILEDSELFTEST)
	 */
	if (rc)
		return rc;

	do {
		/* Attempt to read a PCR value */
		rc = tpm1_pcr_read(chip, 0, dummy);

		/* Some buggy TPMs will not respond to tpm_tis_ready() for
		 * around 300ms while the self test is ongoing, keep trying
		 * until the self test duration expires.
		 */
		if (rc == -ETIME) {
			dev_info(&chip->dev, HW_ERR "TPM command timed out during continue self test");
			tpm_msleep(delay_msec);
			continue;
		}

		if (rc == TPM_ERR_DISABLED || rc == TPM_ERR_DEACTIVATED) {
			dev_info(&chip->dev, "TPM is disabled/deactivated (0x%X)\n",
				 rc);
			/* TPM is disabled and/or deactivated; driver can
			 * proceed and TPM does handle commands for
			 * suspend/resume correctly
			 */
			return 0;
		}
		if (rc != TPM_WARN_DOING_SELFTEST)
			return rc;
		tpm_msleep(delay_msec);
	} while (--loops > 0);

	return rc;
}
EXPORT_SYMBOL_GPL(tpm1_do_selftest);

/**
 * tpm1_auto_startup - Perform the standard automatic TPM initialization
 *                     sequence
 * @chip: TPM chip to use
 *
 * Returns 0 on success, < 0 in case of fatal error.
 */
int tpm1_auto_startup(struct tpm_chip *chip)
{
	int rc;

	rc = tpm1_get_timeouts(chip);
	if (rc)
		goto out;
	rc = tpm1_do_selftest(chip);
	if (rc == TPM_ERR_FAILEDSELFTEST) {
		dev_warn(&chip->dev, "TPM self test failed, switching to the firmware upgrade mode\n");
		/* A TPM in this state possibly allows or needs a firmware upgrade */
		chip->flags |= TPM_CHIP_FLAG_FIRMWARE_UPGRADE;
		return 0;
	} else if (rc) {
		dev_err(&chip->dev, "TPM self test failed\n");
		goto out;
	}

	return rc;
out:
	if (rc > 0)
		rc = -ENODEV;
	return rc;
}

/**
 * tpm1_pm_suspend() - pm suspend handler
 * @chip: TPM chip to use.
 * @tpm_suspend_pcr: flush pcr for buggy TPM chips.
 *
 * The functions saves the TPM state to be restored on resume.
 *
 * Return:
 * * 0 on success,
 * * < 0 on error.
 */
int tpm1_pm_suspend(struct tpm_chip *chip, u32 tpm_suspend_pcr)
{
	u8 dummy_hash[TPM_DIGEST_SIZE] = { 0 };
	unsigned int try;
	struct tpm_buf *buf __free(kfree) = NULL;
	int rc;

	/* for buggy tpm, flush pcrs with extend to selected dummy */
	if (tpm_suspend_pcr)
		rc = tpm1_pcr_extend(chip, tpm_suspend_pcr, dummy_hash,
				     "extending dummy pcr before suspend");
	buf = kzalloc(TPM_BUFSIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	tpm_buf_init(buf, TPM_BUFSIZE);
	tpm_buf_reset(buf, TPM_TAG_RQU_COMMAND, TPM_ORD_SAVESTATE);

	/* now do the actual savestate */
	for (try = 0; try < TPM_RETRY; try++) {
		rc = tpm_transmit_cmd(chip, buf, 0, NULL);
		/*
		 * If the TPM indicates that it is too busy to respond to
		 * this command then retry before giving up.  It can take
		 * several seconds for this TPM to be ready.
		 *
		 * This can happen if the TPM has already been sent the
		 * SaveState command before the driver has loaded.  TCG 1.2
		 * specification states that any communication after SaveState
		 * may cause the TPM to invalidate previously saved state.
		 */
		if (rc != TPM_WARN_RETRY)
			break;
		tpm_msleep(TPM_TIMEOUT_RETRY);

		tpm_buf_reset(buf, TPM_TAG_RQU_COMMAND, TPM_ORD_SAVESTATE);
	}

	if (rc)
		dev_err(&chip->dev, "Error (%d) sending savestate before suspend\n",
			rc);
	else if (try > 0)
		dev_warn(&chip->dev, "TPM savestate took %dms\n",
			 try * TPM_TIMEOUT_RETRY);

	return rc;
}

/**
 * tpm1_get_pcr_allocation() - initialize the allocated bank
 * @chip: TPM chip to use.
 *
 * The function initializes the SHA1 allocated bank to extend PCR
 *
 * Return:
 * * 0 on success,
 * * < 0 on error.
 */
int tpm1_get_pcr_allocation(struct tpm_chip *chip)
{
	chip->allocated_banks[0].alg_id = TPM_ALG_SHA1;
	chip->allocated_banks[0].digest_size = hash_digest_size[HASH_ALGO_SHA1];
	chip->allocated_banks[0].crypto_id = HASH_ALGO_SHA1;
	chip->nr_allocated_banks = 1;

	return 0;
}
