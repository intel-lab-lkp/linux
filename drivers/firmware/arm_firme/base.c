// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2026 Arm Ltd.
 */

#define DRIVER_NAME "ARM FIRME"
#define pr_fmt(fmt) DRIVER_NAME ": " fmt

#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/mm.h>

#include "firme.h"

int firme_base_service_init(struct firme_service_info *info)
{
	firme_value_t ret;
	unsigned long service_list;
	u8 shbuf_min_pgs;
	u16 max_pgcnt;
	size_t min_size;

	invoke_firme_service((firme_value_t) {
			     .a0 = FIRME_SERVICE_VERSION,
			     .a1 = FIRME_BASE_SERVICE_ID,
			     }, &ret);
	if (ret.a0 == FIRME_RET_NOT_SUPPORTED)
		goto err_out;

	info->version = (u32)ret.a0;

	invoke_firme_service((firme_value_t) {
			     .a0 = FIRME_SERVICE_FEATURES,
			     .a1 = FIRME_BASE_SERVICE_ID,
			     .a2 = 0x1,
			     }, &ret);
	if (ret.a0 != FIRME_RET_SUCCESS)
		goto err_out;

	service_list = FIELD_GET(FIRME_BASE_FEAT1_SERVICE_LIST_MASK, ret.a1);

	/* Base service is always supported */
	info->service_list = (service_list << 1) | 0x1;

	shbuf_min_pgs = FIELD_GET(FIRME_BASE_FEAT1_SH_BUF_MIN_SZ_MASK, ret.a1);
	max_pgcnt = FIELD_GET(FIRME_BASE_FEAT1_SH_BUF_MAX_PG_CNT_MASK, ret.a1);

	switch (shbuf_min_pgs) {
	case FIRME_PGS_4K:
		min_size = 1UL << 12;
		break;
	case FIRME_PGS_16K:
		min_size = 1UL << 14;
		break;
	case FIRME_PGS_64K:
		min_size = 1UL << 16;
		break;
	default:
		pr_err("Invalid minimum shared buffer size: 0x%x\n", shbuf_min_pgs);
		return -EINVAL;
	}

	info->shared_buf_info.min_size = min_size;
	info->shared_buf_info.max_size = min_size * (max_pgcnt + 1);

	WARN_ON_ONCE(info->shared_buf_info.min_size > info->shared_buf_info.max_size);

	pr_info("FIRME version %d.%d\n", FIRME_MAJOR_VERSION(info->version),
		FIRME_MINOR_VERSION(info->version));
	pr_info("shared buffer size: min: 0x%lx, max: 0x%lx\n",
		info->shared_buf_info.min_size, info->shared_buf_info.max_size);

err_out:
	return firme_status_to_errno(ret.a0);
}

static u32 firme_get_version(void)
{
	return firme_service_info->version;
}

static int firme_get_shared_buffer_info(struct firme_shared_buf_info *info)
{
	if (!info)
		return -EINVAL;

	memcpy(info, &firme_service_info->shared_buf_info,
	       sizeof(struct firme_shared_buf_info));

	return 0;
}

static void *firme_alloc_shared_buffer(size_t *size, gfp_t gfp_flags)
{
	struct firme_shared_buf_info *info;
	int order, min_order, max_order;
	size_t alloc_size;
	struct page *page;

	if (!size || (*size == 0))
		return NULL;

	info = &firme_service_info->shared_buf_info;

	alloc_size = clamp(*size, info->min_size, info->max_size);
	min_order = get_order(info->min_size);
	max_order = min(get_order(alloc_size), MAX_PAGE_ORDER);

	for (order = max_order; order >= min_order; order--) {
		page = alloc_pages(gfp_flags, order);
		if (page) {
			alloc_size = PAGE_SIZE << order;
			break;
		}
	}

	if (!page)
		return NULL;

	*size = alloc_size;

	return page_address(page);
}

static void firme_free_shared_buffer(void *buf, size_t size)
{
	struct firme_shared_buf_info *info;
	int order, min_order, max_order;

	info = &firme_service_info->shared_buf_info;
	min_order = get_order(info->min_size);
	max_order = min(get_order(info->max_size), MAX_PAGE_ORDER);
	order = get_order(size);

	WARN_ON_ONCE((order < min_order) || (order > max_order));

	free_pages((unsigned long)buf, order);
}

struct firme_base_ops base_ops = {
	.get_version = firme_get_version,
	.get_shared_buffer_info = firme_get_shared_buffer_info,
	.alloc_shared_buffer = firme_alloc_shared_buffer,
	.free_shared_buffer = firme_free_shared_buffer,
};
