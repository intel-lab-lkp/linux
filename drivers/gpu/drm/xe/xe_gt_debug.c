// SPDX-License-Identifier: MIT
/*
 * Copyright © 2023 Intel Corporation
 */

#include "regs/xe_gt_regs.h"
#include "xe_device.h"
#include "xe_force_wake.h"
#include "xe_gt.h"
#include "xe_gt_topology.h"
#include "xe_gt_debug.h"
#include "xe_gt_mcr.h"
#include "xe_pm.h"
#include "xe_macros.h"

unsigned int xe_gt_eu_att_regs(struct xe_gt *gt)
{
	return (GRAPHICS_VERx100(gt_to_xe(gt)) >= 3000) ? 2u : 1u;
}

int xe_gt_foreach_dss_group_instance(struct xe_gt *gt,
				     int (*fn)(struct xe_gt *gt,
					       void *data,
					       u16 group,
					       u16 instance,
					       bool present),
				     void *data)
{
	struct xe_device *xe = gt_to_xe(gt);
	xe_dss_mask_t dss_mask;
	unsigned int dss, fw_gt, fw_render;
	u16 group, instance;
	int ret = 0;

	/* EUs, and the render forcewake domain, exist on the main GT only */
	if (!xe_gt_is_main_type(gt))
		return -EINVAL;

	if (!xe_pm_runtime_get_if_active(xe))
		return -EIO;

	/*
	 * The EU attention registers sit in the render forcewake domain.
	 * xe_force_wake_get() wakes one domain per call, so take GT and
	 * render separately.
	 */
	fw_gt = xe_force_wake_get(gt_to_fw(gt), XE_FW_GT);
	fw_render = xe_force_wake_get(gt_to_fw(gt), XE_FW_RENDER);
	if (!fw_gt || !fw_render) {
		ret = -ETIMEDOUT;
		goto out_fw;
	}

	bitmap_or(dss_mask, gt->fuse_topo.g_dss_mask, gt->fuse_topo.c_dss_mask,
		  XE_MAX_DSS_FUSE_BITS);

	/* If by any chance dss_mask is all 0s */
	if (!bitmap_weight(dss_mask, XE_MAX_DSS_FUSE_BITS)) {
		ret = -EINVAL;
		goto out_fw;
	}

	/*
	 * Note: This removes terminating zeros when last dss is fused out!
	 * In order bitmask to be exactly the same as on with i915 we would
	 * need to figure out max dss for given platform, most probably by
	 * querying hwconfig
	 */

	for (dss = 0;
	     dss <= find_last_bit(dss_mask, XE_MAX_DSS_FUSE_BITS);
	     dss++) {
		xe_gt_mcr_get_dss_steering(gt, dss, &group, &instance);

		ret = fn(gt, data, group, instance, test_bit(dss, dss_mask));
		if (ret)
			break;
	}

out_fw:
	xe_force_wake_put(gt_to_fw(gt), fw_render);
	xe_force_wake_put(gt_to_fw(gt), fw_gt);
	xe_pm_runtime_put(xe);

	return ret;
}

static int read_first_attention_mcr(struct xe_gt *gt, void *data,
				    u16 group, u16 instance, bool present)
{
	unsigned int reg, row;

	if (!present)
		return 0;

	for (reg = 0; reg < xe_gt_eu_att_regs(gt); reg++) {
		for (row = 0; row < XE_GT_EU_ATT_ROWS; row++) {
			u32 val;

			val = xe_gt_mcr_unicast_read(gt, EU_ATT(reg, row), group, instance);

			if (val)
				return 1;
		}
	}

	return 0;
}

#define MAX_EUS_PER_ROW 4u
#define MAX_THREADS 8u

/**
 * xe_gt_eu_attention_bitmap_size - query size of the attention bitmask
 *
 * @gt: pointer to struct xe_gt
 *
 * The bitmask is u32 sized hardware register content, one bit per thread,
 * in native endianness. It is a byte array rather than a kernel bitmap:
 * it crosses to userspace as one, and its size is expressed in bytes.
 *
 * Return: size in bytes, always a multiple of sizeof(u32).
 */
int xe_gt_eu_attention_bitmap_size(struct xe_gt *gt)
{
	xe_dss_mask_t dss_mask;

	/*
	 * The readers move through the buffer one u32 register at a time, so
	 * every dss/register/row has to contribute a whole number of them.
	 * Everything else in the size below is integer multiplication, which
	 * makes the total u32 aligned by construction rather than by luck.
	 */
	BUILD_BUG_ON(MAX_THREADS * MAX_EUS_PER_ROW / 8 != sizeof(u32));

	bitmap_or(dss_mask, gt->fuse_topo.c_dss_mask,
		  gt->fuse_topo.g_dss_mask, XE_MAX_DSS_FUSE_BITS);

	if (XE_WARN_ON(bitmap_empty(dss_mask, XE_MAX_DSS_FUSE_BITS)))
		return 0;

	return (find_last_bit(dss_mask, XE_MAX_DSS_FUSE_BITS) + 1) *
		XE_GT_EU_ATT_ROWS * xe_gt_eu_att_regs(gt) * MAX_THREADS *
		MAX_EUS_PER_ROW / 8;
}

struct attn_read_iter {
	struct xe_gt *gt;
	unsigned int i;
	unsigned int size;
	u8 *bits;
};

static int read_eu_attentions_mcr(struct xe_gt *gt, void *data,
				  u16 group, u16 instance, bool present)
{
	struct attn_read_iter * const iter = data;
	unsigned int reg, row;

	for (reg = 0; reg < xe_gt_eu_att_regs(gt); reg++) {
		for (row = 0; row < XE_GT_EU_ATT_ROWS; row++) {
			u32 val;

			if (iter->i + sizeof(val) > iter->size)
				return 0;

			if (present)
				val = xe_gt_mcr_unicast_read(gt, EU_ATT(reg, row), group, instance);
			else
				val = 0;

			memcpy(&iter->bits[iter->i], &val, sizeof(val));
			iter->i += sizeof(val);
		}
	}

	return 0;
}

/**
 * xe_gt_eu_attention_bitmap - query host attention
 *
 * @gt: pointer to struct xe_gt
 * @bits: buffer to fill with the attention bits, one u32 per dss, register
 *	and row, in the order xe_gt_foreach_dss_group_instance() walks them
 * @bitmap_size: size of @bits in bytes, a multiple of sizeof(u32)
 *
 * Return: 0 on success, negative otherwise.
 */
int xe_gt_eu_attention_bitmap(struct xe_gt *gt, u8 *bits,
			      unsigned int bitmap_size)
{
	struct attn_read_iter iter = {
		.gt = gt,
		.i = 0,
		.size = bitmap_size,
		.bits = bits
	};

	/* One u32 of attention state per dss, register and row */
	BUILD_BUG_ON(MAX_THREADS * MAX_EUS_PER_ROW / 8 != sizeof(u32));

	if (XE_WARN_ON(!IS_ALIGNED(bitmap_size, sizeof(u32))))
		return -EINVAL;

	return xe_gt_foreach_dss_group_instance(gt, read_eu_attentions_mcr, &iter);
}

/**
 * xe_gt_eu_threads_needing_attention - Query host attention
 *
 * @gt: pointer to struct xe_gt
 *
 * Return: 1 if threads waiting host attention, 0 otherwise.
 */
int xe_gt_eu_threads_needing_attention(struct xe_gt *gt)
{
	int err;

	err = xe_gt_foreach_dss_group_instance(gt, read_first_attention_mcr, NULL);

	/*
	 * Negative is a suspended device, a forcewake timeout, a GT without
	 * EUs or an empty dss mask. Report no attention, the next scan looks
	 * again.
	 */
	return err < 0 ? 0 : err;
}
