/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __QDA_ACCEL_H__
#define __QDA_ACCEL_H__

#include "drm.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define DRM_QDA_QUERY		0x00

#define DRM_IOCTL_QDA_QUERY		DRM_IOWR(DRM_COMMAND_BASE + DRM_QDA_QUERY, \
					 struct drm_qda_query)

/* Query type definitions for drm_qda_query */
#define QDA_QUERY_DSP_NAME		1

/**
 * struct drm_qda_query - Device information query structure
 * @query_type: QDA_QUERY_* selector naming the property to query (input)
 * @payload: Per-query-type payload, selected by @query_type
 * @payload.dsp_name: Null-terminated name of the DSP domain behind this node,
 *                    one of the domain names the fastrpc devicetree binding
 *                    enumerates, for example "cdsp"
 *                    (output, QDA_QUERY_DSP_NAME)
 * @payload.reserved: Fixes the size of @payload; must be zero on input
 *
 * Used with DRM_IOCTL_QDA_QUERY to query a property of the device. One query
 * is made per call, and @query_type selects which member of @payload that
 * call uses:
 *
 * - QDA_QUERY_DSP_NAME: no input beyond @query_type, returns
 *   @payload.dsp_name.
 *
 * The whole of @payload must be zero on input for every query type defined so
 * far; a query type added later may take input in its own member, but never in
 * bytes another type has already defined. The driver rejects a non-zero value
 * where it expects zero with -EINVAL, and rejects an unknown @query_type the
 * same way, so that user space can tell an unsupported query on an older
 * kernel apart from one that returned nothing. @payload.reserved fixes the
 * size of the structure, so adding a query type does not change the ABI.
 */
struct drm_qda_query {
	__u32 query_type;
	union {
		__u8 dsp_name[16];
		__u8 reserved[28];
	} payload;
};

#if defined(__cplusplus)
}
#endif

#endif /* __QDA_ACCEL_H__ */
