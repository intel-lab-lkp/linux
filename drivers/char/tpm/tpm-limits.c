// SPDX-License-Identifier: GPL-2.0-only
/*
 * Handles time limits for a TPM chip.
 */

#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/moduleparam.h>
#include <linux/string.h>
#include <linux/tpm_ptp.h>
#include "tpm.h"

/* Bounds for the limits */
#define TPM_LIMIT_FLOOR_US	        (2 * TPM_POLL_DURATION_MAX_US)
#define TPM_LIMIT_INTF_CEILING_US	(60 * USEC_PER_SEC)
#define TPM_LIMIT_DURATION_CEILING_US	(30 * 60 * USEC_PER_SEC)

#define TPM_POLL_START_US		100
#define TPM_POLL_INTF_MAX_US		100
#define TPM_POLL_DURATION_MAX_US	1000

static const u32 tpm1_defaults[TPM_NR_LIMITS] = {
	[TPM_LIMIT_A]		= TIS_SHORT_TIMEOUT * USEC_PER_MSEC,
	[TPM_LIMIT_B]		= TIS_LONG_TIMEOUT * USEC_PER_MSEC,
	[TPM_LIMIT_C]		= TIS_SHORT_TIMEOUT * USEC_PER_MSEC,
	[TPM_LIMIT_D]		= TIS_SHORT_TIMEOUT * USEC_PER_MSEC,

	[TPM_LIMIT_SHORT]	= 120 * USEC_PER_SEC,
	[TPM_LIMIT_MEDIUM]	= 120 * USEC_PER_SEC,
	[TPM_LIMIT_LONG]	= 120 * USEC_PER_SEC,
	[TPM_LIMIT_LONG_LONG]	= 120 * USEC_PER_SEC,
	[TPM_LIMIT_DEFAULT]	= 120 * USEC_PER_SEC,
};

static const u32 tpm2_defaults[TPM_NR_LIMITS] = {
	[TPM_LIMIT_A]		= TPM2_TIMEOUT_A * USEC_PER_MSEC,
	[TPM_LIMIT_B]		= TPM2_TIMEOUT_B * USEC_PER_MSEC,
	[TPM_LIMIT_C]		= TPM2_TIMEOUT_C * USEC_PER_MSEC,
	[TPM_LIMIT_D]		= TPM2_TIMEOUT_D * USEC_PER_MSEC,

	[TPM_LIMIT_SHORT]	= 750 * USEC_PER_MSEC,
	[TPM_LIMIT_MEDIUM]	= 2000 * USEC_PER_MSEC,
	[TPM_LIMIT_LONG]	= 3000 * USEC_PER_MSEC,
	[TPM_LIMIT_LONG_LONG]	= TPM2_DURATION_LONG_LONG * USEC_PER_MSEC,
	[TPM_LIMIT_DEFAULT]	= TPM2_DURATION_DEFAULT * USEC_PER_MSEC,
};

static const char * const tpm_limit_names[TPM_NR_LIMITS] = {
	[TPM_LIMIT_A]		= "timeout_a",
	[TPM_LIMIT_B]		= "timeout_b",
	[TPM_LIMIT_C]		= "timeout_c",
	[TPM_LIMIT_D]		= "timeout_d",
	[TPM_LIMIT_SHORT]	= "short",
	[TPM_LIMIT_MEDIUM]	= "medium",
	[TPM_LIMIT_LONG]	= "long",
	[TPM_LIMIT_LONG_LONG]	= "long_long",
	[TPM_LIMIT_DEFAULT]	= "default",
};

static const char * const tpm_limit_labels[TPM_NR_LIMITS] = {
	[TPM_LIMIT_A]		= "TIMEOUT_A",
	[TPM_LIMIT_B]		= "TIMEOUT_B",
	[TPM_LIMIT_C]		= "TIMEOUT_C",
	[TPM_LIMIT_D]		= "TIMEOUT_D",
	[TPM_LIMIT_SHORT]	= "SHORT",
	[TPM_LIMIT_MEDIUM]	= "MEDIUM",
	[TPM_LIMIT_LONG]	= "LONG",
	[TPM_LIMIT_LONG_LONG]	= "LONG_LONG",
	[TPM_LIMIT_DEFAULT]	= "DEFAULT",
};

static const char * const tpm_limit_src_names[] = {
	[TPM_LSRC_DEFAULT]	= "DEFAULT",
	[TPM_LSRC_TPM]		= "TPM",
	[TPM_LSRC_DRIVER]	= "DRIVER",
	[TPM_LSRC_PARAM]	= "PARAM",
};

/* tpm.limits=, in usecs per limit; 0 leaves the limit alone. */
static u32 tpm_param_us[TPM_NR_LIMITS];

/*
 * Parse "name:usecs[,name:usecs...]" into @us. Built-in params are parsed
 * before slab is up, so parse a stack copy; over 255 characters is -E2BIG.
 */
static int tpm_limits_parse_param(const char *val, u32 *us)
{
	char buf[256], *cur = buf, *tok;
	int limit, rc;

	memset(us, 0, TPM_NR_LIMITS * sizeof(*us));
	if (strscpy(buf, val, sizeof(buf)) < 0)
		return -E2BIG;

	while ((tok = strsep(&cur, ",")) != NULL) {
		char *num;

		tok = strim(tok);
		if (!*tok)
			continue;

		num = strchr(tok, ':');
		if (!num)
			return -EINVAL;
		*num++ = '\0';

		limit = match_string(tpm_limit_names, TPM_NR_LIMITS, tok);
		if (limit < 0)
			return -EINVAL;

		rc = kstrtou32(num, 0, &us[limit]);
		if (rc)
			return rc;
	}

	return 0;
}

/* A rejected string applies none of its values. */
static int tpm_limits_param_set(const char *val,
				const struct kernel_param *kp)
{
	u32 us[TPM_NR_LIMITS];
	int rc;

	rc = tpm_limits_parse_param(val, us);
	if (!rc)
		memcpy(tpm_param_us, us, sizeof(us));

	return rc;
}

static int tpm_limits_param_get(char *buf, const struct kernel_param *kp)
{
	int len = 0;
	int limit;

	for (limit = 0; limit < TPM_NR_LIMITS; limit++) {
		if (!tpm_param_us[limit])
			continue;
		len += scnprintf(buf + len, PAGE_SIZE - len, "%s%s:%u",
				 len ? "," : "", tpm_limit_names[limit],
				 tpm_param_us[limit]);
	}

	return len + scnprintf(buf + len, PAGE_SIZE - len, "\n");
}

static const struct kernel_param_ops tpm_limits_param_ops = {
	.set = tpm_limits_param_set,
	.get = tpm_limits_param_get,
};
module_param_cb(limits, &tpm_limits_param_ops, NULL, 0444);
MODULE_PARM_DESC(limits,
		 "TPM wait limits in usecs, e.g. timeout_c:2000000,long:600000000");

static u32 tpm_limits_default_us(enum tpm_family family, enum tpm_limit limit)
{
	switch (family) {
	case TPM_FAMILY_1:
		return tpm1_defaults[limit];
	case TPM_FAMILY_2:
		return tpm2_defaults[limit];
	default:
		return max(tpm1_defaults[limit], tpm2_defaults[limit]);
	}
}

static u32 tpm_limits_ceiling_us(enum tpm_limit limit)
{
	if (TPM_LIMIT_INTF_MASK & BIT(limit))
		return TPM_LIMIT_INTF_CEILING_US;

	return TPM_LIMIT_DURATION_CEILING_US;
}

static void tpm_limits_store(struct tpm_limits *p, enum tpm_limit limit,
			     u32 us, enum tpm_limit_src src, u32 flags)
{
	p->entry[limit].time_us = us;
	p->entry[limit].src = src;
	p->entry[limit].flags = flags;
}

static void tpm_limits_raise(struct tpm_limits *p, enum tpm_limit limit,
			     u32 us)
{
	if (p->entry[limit].time_us < us) {
		p->entry[limit].time_us = us;
		p->entry[limit].flags |= TPM_LF_CLAMPED;
	}
}

static void tpm_limits_stage_defaults(struct tpm_limits *p,
				      enum tpm_family family)
{
	int limit;

	memset(p, 0, sizeof(*p));
	p->family = family;
	for (limit = 0; limit < TPM_NR_LIMITS; limit++)
		tpm_limits_store(p, limit,
				 tpm_limits_default_us(family, limit),
				 TPM_LSRC_DEFAULT, 0);
}

/* The values the TPM reported, in usecs; zero where it reported nothing. */
static void tpm_limits_stage_reported(struct tpm_limits *p,
				      const u32 *reported)
{
	int limit;

	for (limit = 0; limit < TPM_NR_LIMITS; limit++) {
		if (reported[limit])
			tpm_limits_store(p, limit, reported[limit],
					 TPM_LSRC_TPM, 0);
	}
}

static void tpm_limits_stage_param(struct tpm_limits *p)
{
	int limit;

	for (limit = 0; limit < TPM_NR_LIMITS; limit++) {
		if (tpm_param_us[limit])
			tpm_limits_store(p, limit, tpm_param_us[limit],
					 TPM_LSRC_PARAM, 0);
	}
}

static void tpm_limits_stage_validate(struct tpm_limits *p)
{
	int limit;

	for (limit = 0; limit < TPM_NR_LIMITS; limit++) {
		struct tpm_limit_entry *e = &p->entry[limit];
		u32 lo = TPM_LIMIT_FLOOR_US;
		u32 hi = tpm_limits_ceiling_us(limit);

		if (e->time_us < lo) {
			e->time_us = lo;
			e->flags |= TPM_LF_CLAMPED;
		} else if (e->time_us > hi) {
			e->time_us = hi;
			e->flags |= TPM_LF_CLAMPED;
		}
	}

	/*
	 * Keep SHORT to LONG_LONG in increasing order, and DEFAULT no shorter
	 * than LONG.
	 */
	for (limit = TPM_LIMIT_MEDIUM; limit <= TPM_LIMIT_LONG_LONG; limit++)
		tpm_limits_raise(p, limit, p->entry[limit - 1].time_us);

	tpm_limits_raise(p, TPM_LIMIT_DEFAULT,
			 p->entry[TPM_LIMIT_LONG].time_us);
}

static void tpm_limits_commit(struct tpm_chip *chip,
			      const struct tpm_limits *p)
{
	const struct tpm_limit_entry *e = p->entry;
	int limit;

	chip->limits = *p;

	for (limit = 0; limit < TPM_NR_LIMITS; limit++)
		dev_dbg(&chip->dev, "limit %s = %u us (%s%s)\n",
			tpm_limit_names[limit], e[limit].time_us,
			tpm_limit_src_names[e[limit].src],
			e[limit].flags & TPM_LF_CLAMPED ? ", clamped" : "");
}

/**
 * tpm_limits_init() - set the boot limits of a new chip
 * @chip: the chip tpm_chip_alloc() is setting up
 *
 * The family is not known yet, so each limit gets the larger of the two
 * families' defaults before the tpm.limits= parameter and validation apply.
 * The driver's data is not attached yet, so its ->adjust_limits() hook first
 * runs from tpm_limits_update().
 */
void tpm_limits_init(struct tpm_chip *chip)
{
	struct tpm_limits p;

	tpm_limits_stage_defaults(&p, TPM_FAMILY_UNKNOWN);
	tpm_limits_stage_param(&p);
	tpm_limits_stage_validate(&p);
	tpm_limits_commit(chip, &p);
}

/**
 * tpm_limits_update() - build the limits once the TPM family is known
 * @chip:	the TPM chip, started, with TPM_CHIP_FLAG_TPM2 set on TPM 2.0
 * @reported:	TPM_NR_LIMITS values in usecs, indexed by enum tpm_limit,
 *		zero where the TPM reported nothing; or NULL
 *
 * Runs the stages in order: the family defaults, @reported, the driver's
 * ->adjust_limits() hook, the tpm.limits= parameter, then validation. The
 * hook may send commands, so the chip must be started. Call it before the
 * chip is registered or with tpm_mutex held, so that no command sees
 * half-built limits.
 */
void tpm_limits_update(struct tpm_chip *chip, const u32 *reported)
{
	enum tpm_family family = chip->flags & TPM_CHIP_FLAG_TPM2 ?
				 TPM_FAMILY_2 : TPM_FAMILY_1;
	struct tpm_limits p;

	tpm_limits_stage_defaults(&p, family);
	if (reported)
		tpm_limits_stage_reported(&p, reported);
	if (chip->ops->adjust_limits)
		chip->ops->adjust_limits(chip, &p);
	tpm_limits_stage_param(&p);
	tpm_limits_stage_validate(&p);
	tpm_limits_commit(chip, &p);
}

/**
 * tpm_limits_driver_set() - set a limit from a driver's ->adjust_limits() hook
 * @p:		the limits the hook received
 * @limit:	the limit to set
 * @us:		the new value in microseconds
 *
 * Marks the driver as the source of @limit. Validation runs after the hook,
 * so the value can still be clamped.
 */
void tpm_limits_driver_set(struct tpm_limits *p, enum tpm_limit limit, u32 us)
{
	if (WARN_ON_ONCE(limit >= TPM_NR_LIMITS))
		return;

	tpm_limits_store(p, limit, us, TPM_LSRC_DRIVER, 0);
}
EXPORT_SYMBOL_GPL(tpm_limits_driver_set);

/**
 * tpm_limits_apply_quirks() - apply the first matching quirk entry
 * @p:		the limits the ->adjust_limits() hook received
 * @quirks:	the driver's quirk table
 * @n:		the number of entries in @quirks
 * @id:		the device identity to match, as the driver defines it
 *
 * Applies the first entry whose id is @id. Each non-zero value in the entry
 * is set as tpm_limits_driver_set() does.
 */
void tpm_limits_apply_quirks(struct tpm_limits *p,
			     const struct tpm_limits_quirk *quirks, size_t n,
			     u32 id)
{
	size_t i;
	int limit;

	for (i = 0; i < n; i++) {
		if (quirks[i].id != id)
			continue;

		for (limit = 0; limit < TPM_NR_LIMITS; limit++) {
			if (quirks[i].time_us[limit])
				tpm_limits_driver_set(p, limit,
						      quirks[i].time_us[limit]);
		}
		return;
	}
}
EXPORT_SYMBOL_GPL(tpm_limits_apply_quirks);

/**
 * tpm_limits_retry_us() - the total sleep allowed between resubmissions
 * @chip:	the TPM chip
 *
 * The LONG duration bounds how long tpm_transmit() keeps resubmitting a
 * command the TPM asked to retry. Until the timing query sets the family,
 * LONG holds the larger TPM 1.x default, so use the TPM 2.0 one: only a
 * TPM 2.0 chip asks for a retry.
 *
 * Return: the bound in microseconds.
 */
u32 tpm_limits_retry_us(struct tpm_chip *chip)
{
	if (chip->limits.family == TPM_FAMILY_UNKNOWN)
		return tpm2_defaults[TPM_LIMIT_LONG];

	return chip->limits.entry[TPM_LIMIT_LONG].time_us;
}

static u32 tpm_limits_us(struct tpm_chip *chip, enum tpm_limit limit)
{
	if (!chip)
		return tpm_limits_default_us(TPM_FAMILY_UNKNOWN, limit);

	return chip->limits.entry[limit].time_us;
}

static int tpm_poll(struct tpm_chip *chip, u32 timeout_us,
		    enum tpm_limit limit,
		    bool (*cond)(struct tpm_chip *chip, void *arg), void *arg)
{
	ktime_t timeout = ktime_add_us(ktime_get(), timeout_us);
	unsigned int max_us = TPM_POLL_INTF_MAX_US;
	unsigned int delay = TPM_POLL_START_US;
	const char *label = "fixed timeout";
	const char *src = "CALLER";

	might_sleep();

	if (limit < TPM_NR_LIMITS && !(TPM_LIMIT_INTF_MASK & BIT(limit)))
		max_us = TPM_POLL_DURATION_MAX_US;

	for (;;) {
		if (cond(chip, arg))
			return 0;
		if (ktime_after(ktime_get(), timeout))
			break;

		usleep_range(delay / 2, delay);
		delay = min(delay * 2, max_us);
	}

	if (cond(chip, arg))
		return 0;
	if (!chip)
		return -ETIME;

	if (limit < TPM_NR_LIMITS) {
		label = tpm_limit_labels[limit];
		src = tpm_limit_src_names[chip->limits.entry[limit].src];
	}
	dev_warn_ratelimited(&chip->dev, "%s expired after %u us (source %s)\n",
			     label, timeout_us, src);
	return -ETIME;
}

/**
 * tpm_poll_timeout() - poll a condition until it holds or a limit passes
 * @chip:	the TPM chip, or NULL before tpm_chip_alloc()
 * @limit:	the limit that bounds the wait
 * @cond:	returns true once the wait is over
 * @arg:	passed to @cond
 *
 * Drivers pass an interface timeout, TPM_LIMIT_A to TPM_LIMIT_D, and the core
 * passes a command's execution limit. Without a chip, the larger of the two
 * families' defaults applies, @cond gets a NULL @chip and nothing is printed
 * on expiry. @cond is checked once more after the deadline, so a TPM that
 * finished while the caller was descheduled does not time out.
 *
 * Return: 0 once @cond holds, -ETIME if @limit passes first, or -EINVAL for
 * a limit out of range.
 */
int tpm_poll_timeout(struct tpm_chip *chip, enum tpm_limit limit,
		     bool (*cond)(struct tpm_chip *chip, void *arg), void *arg)
{
	if (WARN_ON_ONCE(limit >= TPM_NR_LIMITS))
		return -EINVAL;

	return tpm_poll(chip, tpm_limits_us(chip, limit), limit, cond, arg);
}
EXPORT_SYMBOL_GPL(tpm_poll_timeout);

/**
 * tpm_poll_timeout_us() - poll a condition with a driver-chosen timeout
 * @chip:	the TPM chip, or NULL before tpm_chip_alloc()
 * @timeout_us:	the timeout in microseconds
 * @cond:	returns true once the wait is over
 * @arg:	passed to @cond
 *
 * For a wait no TCG spec names, such as a mailbox doorbell. Otherwise as
 * tpm_poll_timeout().
 *
 * Return: 0 once @cond holds, or -ETIME if @timeout_us passes first.
 */
int tpm_poll_timeout_us(struct tpm_chip *chip, u32 timeout_us,
			bool (*cond)(struct tpm_chip *chip, void *arg),
			void *arg)
{
	return tpm_poll(chip, timeout_us, TPM_NR_LIMITS, cond, arg);
}
EXPORT_SYMBOL_GPL(tpm_poll_timeout_us);
