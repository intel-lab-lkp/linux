// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2026 Arm Ltd.
 */

#define DRIVER_NAME "ARM FIRME"
#define pr_fmt(fmt) DRIVER_NAME ": " fmt

#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/tsm.h>

#include "firme.h"

static bool report_registered;

static int firme_report_new(struct tsm_report *report, void *data)
{
	int err;
	const struct firme_instance *fi;
	struct firme_attest_info info;
	void *token;
	size_t token_size;
	struct tsm_report_desc *desc = &report->desc;

	fi = data;

	err = fi->ops->attest_ops->get_attest_info(&info);
	if (err)
		return err;

	if (desc->inblob_len > info.max_challenge_size)
		return -EINVAL;

	token_size = info.max_pat_size;

	token = kvzalloc(token_size, GFP_KERNEL);
	if (!token)
		return -ENOMEM;

	err = fi->ops->attest_ops->get_platform_attestion_token(desc->inblob,
								desc->inblob_len,
								token, &token_size);
	if (err)
		goto err_out;

	report->outblob = token;
	report->outblob_len = token_size;

	return 0;

err_out:
	kvfree(token);

	return err;
}

static const struct tsm_report_ops firme_tsm_report_ops = {
	.name = FIRME_DEV_NAME,
	.report_new = firme_report_new,
};

int firme_tsm_report_register(void)
{
	int ret;
	struct firme_instance *fi;
	struct firme_attest_info info;

	fi = firme_get_instance();
	if (IS_ERR(fi))
		return PTR_ERR(fi);

	ret = fi->ops->attest_ops->get_attest_info(&info);
	if (ret)
		return ret;

	ret = tsm_report_register(&firme_tsm_report_ops, fi);
	if (!ret)
		report_registered = true;

	return ret;
}

void firme_tsm_report_unregister(void)
{
	if (report_registered)
		tsm_report_unregister(&firme_tsm_report_ops);
}
