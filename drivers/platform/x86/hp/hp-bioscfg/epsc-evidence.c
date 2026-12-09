// SPDX-License-Identifier: GPL-2.0
/*
 * EpSC bootlog evidence interface for use with hp-bioscfg driver.
 *
 * Writing a 32-byte nonce to epsc_evidence and reading the file back returns
 * the evidence the HP Endpoint Security Controller produced for that nonce.
 *
 * Copyright (c) 2026 HP Development Company, L.P.
 */

#include "bioscfg.h"

#define EPSC_NONCE_SIZE		32
#define EPSC_INPUT_PREFIX	0x01
#define EPSC_EVIDENCE_MAX	645
#define EPSC_QUERY_OUT_SIZE	1024

static DEFINE_MUTEX(epsc_mutex);
static u8 epsc_nonce[EPSC_NONCE_SIZE];
static bool epsc_nonce_set;
static u8 epsc_evidence[EPSC_EVIDENCE_MAX];
static size_t epsc_evidence_len;

static ssize_t epsc_evidence_write(struct file *filp, struct kobject *kobj,
				   const struct bin_attribute *attr, char *buf,
				   loff_t off, size_t count)
{
	if (off || count != EPSC_NONCE_SIZE)
		return -EINVAL;

	mutex_lock(&epsc_mutex);
	memcpy(epsc_nonce, buf, EPSC_NONCE_SIZE);
	epsc_nonce_set = true;
	epsc_evidence_len = 0;
	mutex_unlock(&epsc_mutex);

	return count;
}

static ssize_t epsc_evidence_read(struct file *filp, struct kobject *kobj,
				  const struct bin_attribute *attr, char *buf,
				  loff_t off, size_t count)
{
	u8 *query;
	ssize_t ret;

	mutex_lock(&epsc_mutex);

	if (!epsc_nonce_set) {
		ret = -ENODATA;
		goto out;
	}

	/* The query runs once per nonce so that paged reads stay consistent. */
	if (!epsc_evidence_len) {
		query = kzalloc(EPSC_QUERY_OUT_SIZE, GFP_KERNEL);
		if (!query) {
			ret = -ENOMEM;
			goto out;
		}

		query[0] = EPSC_INPUT_PREFIX;
		memcpy(query + 1, epsc_nonce, EPSC_NONCE_SIZE);
		ret = hp_wmi_perform_query(0, HPWMI_GET_DEVICE_IDENTITY, query,
					   1 + EPSC_NONCE_SIZE,
					   EPSC_QUERY_OUT_SIZE);
		if (!ret) {
			memcpy(epsc_evidence, query, EPSC_EVIDENCE_MAX);
			epsc_evidence_len = EPSC_EVIDENCE_MAX;
		}
		kfree(query);
		if (ret) {
			ret = ret < 0 ? ret : -EIO;
			goto out;
		}
	}

	if (off >= epsc_evidence_len) {
		ret = 0;
		goto out;
	}

	ret = min_t(size_t, count, epsc_evidence_len - off);
	memcpy(buf, epsc_evidence + off, ret);
out:
	mutex_unlock(&epsc_mutex);
	return ret;
}

static const struct bin_attribute epsc_evidence_attr =
	__BIN_ATTR(epsc_evidence, 0600, epsc_evidence_read, epsc_evidence_write,
		   EPSC_EVIDENCE_MAX);

int hp_populate_epsc_evidence(void)
{
	return device_create_bin_file(bioscfg_drv.class_dev, &epsc_evidence_attr);
}
