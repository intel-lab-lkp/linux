// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef __BACKEND_LZ4_H__
#define __BACKEND_LZ4_H__

#include <linux/errno.h>
#include <linux/lz4.h>

#include "zcomp.h"

static inline int lz4_decompress_split(struct zcomp_params *params,
				       struct zcomp_ctx *ctx,
				       const struct zcomp_req *head,
				       const void *tail, size_t tail_len)
{
	int decoded;

	if (params->dict_sz)
		return -EOPNOTSUPP;
	decoded = LZ4_decompress_safe_split(head->src, head->src_len, tail,
					    tail_len, head->dst, head->dst_len);
	if (decoded < 0)
		return decoded;
	return decoded == head->dst_len ? 0 : -EINVAL;
}

extern const struct zcomp_ops backend_lz4;

#endif /* __BACKEND_LZ4_H__ */
