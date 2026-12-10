// SPDX-License-Identifier: GPL-2.0
/*
 * EpSC bootlog evidence interface for use with hp-bioscfg driver.
 *
 * Writing a 32-byte nonce to epsc_evidence and reading the file back returns
 * the evidence the HP Endpoint Security Controller produced for that nonce.
 *
 * Copyright (c) 2026 HP Development Company, L.P.
 */

#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/minmax.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/sizes.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/types.h>

#include "bioscfg.h"

#define EPSC_NONCE_SIZE		32
#define EPSC_INPUT_PREFIX	0x01
#define EPSC_EVIDENCE_MAX	645
#define EPSC_QUERY_OUT_SIZE	SZ_1K

struct epsc_data {
	/* Protects all the fields below */
	struct mutex lock;
	u8 nonce[EPSC_NONCE_SIZE];
	bool nonce_set;
	u8 evidence[EPSC_EVIDENCE_MAX];
	size_t evidence_len;
};

static struct epsc_data epsc_data = {
	.lock = __MUTEX_INITIALIZER(epsc_data.lock),
};

static ssize_t epsc_evidence_write(struct file *filp, struct kobject *kobj,
				   const struct bin_attribute *attr, char *buf,
				   loff_t off, size_t count)
{
	if (off || count != EPSC_NONCE_SIZE)
		return -EINVAL;

	guard(mutex)(&epsc_data.lock);

	memcpy(epsc_data.nonce, buf, EPSC_NONCE_SIZE);
	epsc_data.nonce_set = true;
	epsc_data.evidence_len = 0;

	return count;
}

static ssize_t epsc_evidence_read(struct file *filp, struct kobject *kobj,
				  const struct bin_attribute *attr, char *buf,
				  loff_t off, size_t count)
{
	int ret;

	guard(mutex)(&epsc_data.lock);

	if (!epsc_data.nonce_set)
		return -ENODATA;

	/* The query runs once per nonce so that paged reads stay consistent. */
	if (!epsc_data.evidence_len) {
		u8 *query __free(kfree) = kzalloc(EPSC_QUERY_OUT_SIZE, GFP_KERNEL);
		if (!query)
			return -ENOMEM;

		query[0] = EPSC_INPUT_PREFIX;
		memcpy(query + 1, epsc_data.nonce, EPSC_NONCE_SIZE);
		ret = hp_wmi_perform_query(0, HPWMI_GET_DEVICE_IDENTITY, query,
					   1 + EPSC_NONCE_SIZE,
					   EPSC_QUERY_OUT_SIZE);
		if (ret)
			return ret < 0 ? ret : -EIO;

		memcpy(epsc_data.evidence, query, EPSC_EVIDENCE_MAX);
		epsc_data.evidence_len = EPSC_EVIDENCE_MAX;
	}

	if (off >= epsc_data.evidence_len)
		return 0;

	count = min_t(size_t, count, epsc_data.evidence_len - off);
	memcpy(buf, epsc_data.evidence + off, count);

	return count;
}

static const struct bin_attribute epsc_evidence_attr =
	__BIN_ATTR(epsc_evidence, 0600, epsc_evidence_read, epsc_evidence_write,
		   EPSC_EVIDENCE_MAX);

int hp_populate_epsc_evidence(void)
{
	return device_create_bin_file(bioscfg_drv.class_dev, &epsc_evidence_attr);
}
