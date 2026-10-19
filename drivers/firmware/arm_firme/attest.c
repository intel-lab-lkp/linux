// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2026 Arm Ltd.
 */

#define DRIVER_NAME "ARM FIRME"
#define pr_fmt(fmt) DRIVER_NAME ": " fmt

#include <crypto/sha2.h>

#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/mm.h>

#include "firme.h"

static DEFINE_STATIC_KEY_TRUE(attest_service_disabled);

int firme_attest_service_init(struct firme_service_info *info)
{
	firme_value_t ret;
	u8 max_pat_pgcnt;

	if (!test_bit(FIRME_ATTEST_SERVICE_ID, &info->service_list)) {
		pr_info("Attestation service is not supported\n");
		return 0;
	}

	invoke_firme_service((firme_value_t) {
			     .a0 = FIRME_SERVICE_VERSION,
			     .a1 = FIRME_ATTEST_SERVICE_ID,
			     }, &ret);
	if (ret.a0 == FIRME_RET_NOT_SUPPORTED)
		goto err_out;

	info->attest_info.version = (u32)ret.a0;

	invoke_firme_service((firme_value_t) {
			     .a0 = FIRME_SERVICE_FEATURES,
			     .a1 = FIRME_ATTEST_SERVICE_ID,
			     .a2 = 0x1,
			     }, &ret);
	if (ret.a0 != FIRME_RET_SUCCESS)
		goto err_out;

	max_pat_pgcnt = FIELD_GET(FIRME_ATTEST_FEAT1_MAX_PAT_PG_CNT_MASK, ret.a1);

	/*
	 * According to Realm Management Monitor specification, S-PNCRK,
	 * maximum chanllege size should be 64 bytes (SHA512_DIGEST_SIZE).
	 * If less than, pad with zero.
	 */
	info->attest_info.max_challenge_size = SHA512_DIGEST_SIZE;
	info->attest_info.max_pat_size = (max_pat_pgcnt + 1) *
					 info->shared_buf_info.min_size;

	pr_info("FIRME attest service version %d.%d\n",
		FIRME_MAJOR_VERSION(info->attest_info.version),
		FIRME_MINOR_VERSION(info->attest_info.version));
	pr_info("Maximum challenge size: 0x%lx\n",
		info->attest_info.max_challenge_size);
	pr_info("Maximum PAT size: 0x%lx\n", info->attest_info.max_pat_size);

	static_branch_disable(&attest_service_disabled);

	return 0;

err_out:
	static_branch_enable(&attest_service_disabled);
	clear_bit(FIRME_ATTEST_SERVICE_ID, &info->service_list);
	return firme_status_to_errno(ret.a0);
}

static int firme_get_attest_info(struct firme_attest_info *info)
{
	if (static_branch_unlikely(&attest_service_disabled))
		return -EOPNOTSUPP;
			
	if (!info)
		return -EINVAL;

	memcpy(info, &firme_service_info->attest_info,
	       sizeof(struct firme_attest_info));

	return 0;
}

static int firme_get_platform_attestion_token(void *challenge,
					      size_t challenge_size,
					      void *token, size_t *token_size)
{
	firme_status_t status;
	firme_value_t ret;
	struct firme_instance *fi;
	struct firme_attest_info *attest_info;
	struct firme_shared_buf_info *shbuf_info;
	void *buffer;
	size_t alloc_size, buffer_size, buffer_pgcnt;
	size_t read_size, total_size;

	if (static_branch_unlikely(&attest_service_disabled))
		return -EOPNOTSUPP;

	shbuf_info = &firme_service_info->shared_buf_info;
	attest_info = &firme_service_info->attest_info;

	if (!token || !token_size || (*token_size < attest_info->max_pat_size))
		return -EINVAL;

	if ((challenge_size > attest_info->max_challenge_size) ||
	    ((challenge_size > 0) && !challenge))
		return -EINVAL;

	fi = firme_get_instance();
	if (WARN_ON_ONCE(IS_ERR (fi)))
		return -EOPNOTSUPP;

	buffer_size = min(attest_info->max_pat_size, shbuf_info->max_size);
	if (WARN_ON_ONCE(buffer_size & (shbuf_info->min_size - 1)))
		return -ENOBUFS;

	alloc_size = buffer_size;

	buffer = fi->ops->base_ops->alloc_shared_buffer(&alloc_size,
							GFP_KERNEL | __GFP_ZERO);
	if (!buffer)
		return -ENOMEM;

	if (alloc_size < buffer_size)
		buffer_size = alloc_size;

	buffer_pgcnt = buffer_size / shbuf_info->min_size;

	if (challenge_size > 0)
		memcpy(buffer, challenge, challenge_size);

	guard(migrate)();

	total_size = 0;

	do {
		invoke_firme_service((firme_value_t) {
				     .a0 = FIRME_ATTEST_PAT_GET,
				     .a1 = virt_to_phys(buffer),
				     .a2 = 0,
				     .a3 = buffer_pgcnt - 1,
				     .a4 = challenge_size,
				     .a5 = 0,  /**< binding size must be 0 for normal world. */
				     }, &ret);
		status = ret.a0;
		if ((status != FIRME_RET_SUCCESS) &&
		    (status != FIRME_RET_INCOMPLETE))
			break;

		challenge_size = 0;
		read_size = ret.a1;
		memcpy(token + total_size, buffer, read_size);
		total_size += read_size;
	} while (status == FIRME_RET_INCOMPLETE);

	if (status == FIRME_RET_SUCCESS)
		*token_size = total_size;

	fi->ops->base_ops->free_shared_buffer(buffer, alloc_size);

	return firme_status_to_errno(status);
}

struct firme_attest_ops attest_ops = {
	.get_attest_info = firme_get_attest_info,
	.get_platform_attestion_token = firme_get_platform_attestion_token,
};
