/* SPDX-License-Identifier: GPL-2.0 */
/*
 * ope/params.h
 *
 * CAMSS ISP parameter buffer parser.
 *
 * Wraps the upstream v4l2_isp_params_validate_buffer() validation and adds
 * a dispatch layer: after validation each block is forwarded to a
 * driver-supplied handler.
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef CAMSS_PARAMS_H
#define CAMSS_PARAMS_H

#include <linux/string.h>
#include <linux/types.h>
#include <media/v4l2-isp.h>
#include <linux/media/qcom/camss-config.h>

#define CAMSS_ISP_PARAMS_FL_BLOCK_DIRTY   (1U << V4L2_ISP_FL_DRIVER_FLAGS(0))

struct device;
struct vb2_buffer;

union camss_isp_params_block {
	struct v4l2_isp_block_header            header;
	struct camss_params_wb_gain_v1_4        wb_gain;
	struct camss_params_chroma_enhan_v1_2   chroma_enhan;
	struct camss_params_color_correct_v1_3  color_correct;
	struct camss_params_glut_v1_5           glut;
};

typedef void (*camss_isp_params_handler_fn)(void *priv, const union camss_isp_params_block *block);

/**
 * camss_isp_params_copy_block - copy one validated block into driver state
 *
 * @dst:   destination block in the driver's shadow configuration
 * @block: validated source block
 * @size:  size of the destination block
 *
 * Returns true if the payload was copied, false if only the header was.
 */
static inline bool camss_isp_params_copy_block(void *dst,
					       const union camss_isp_params_block *block,
					       size_t size)
{
	const u16 state_mask = V4L2_ISP_PARAMS_FL_BLOCK_ENABLE | V4L2_ISP_PARAMS_FL_BLOCK_DISABLE;
	struct v4l2_isp_block_header *hdr = dst;
	bool header_only = block->header.size == sizeof(block->header);
	u16 state = hdr->flags & state_mask;

	if (header_only)
		*hdr = block->header;
	else
		memcpy(dst, block, size);

	/* Neither flag: update the parameters, keep the module enabled or disabled */
	if (!(block->header.flags & state_mask))
		hdr->flags = (hdr->flags & ~state_mask) | state;

	hdr->flags |= CAMSS_ISP_PARAMS_FL_BLOCK_DIRTY;

	return !header_only;
}

/**
 * camss_isp_params_apply - validate and dispatch a params buffer
 *
 * @dev:          device for error logging
 * @vb:           the vb2 buffer (used for size validation)
 * @scratch:      kernel-only bounce buffer, at least @max_size bytes
 * @max_size:     maximum size of a params buffer, header included
 * @type_info:    per-block-type validation info, indexed by block type
 * @handlers:     per-block-type handlers, indexed by block type
 * @num_handlers: number of entries in @type_info and @handlers
 * @priv:         opaque pointer forwarded to each handler
 *
 * Calls v4l2_isp_params_validate_buffer_size(), which bounds the copy, then
 * copies the buffer payload into @scratch, calls
 * v4l2_isp_params_validate_buffer() on it, then walks the validated block
 * stream dispatching each block to its handler.  Validation and dispatch
 * operate only on @scratch, never on the userspace-visible mapping.
 *
 * Returns 0 on success, negative errno on validation failure.
 */
int camss_isp_params_apply(struct device *dev,
			   struct vb2_buffer *vb,
			   struct v4l2_isp_buffer *scratch,
			   size_t max_size,
			   const struct v4l2_isp_params_block_type_info *type_info,
			   const camss_isp_params_handler_fn *handlers,
			   unsigned int num_handlers,
			   void *priv);

#endif /* CAMSS_PARAMS_H */
