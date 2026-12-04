/* SPDX-License-Identifier: GPL-2.0 */
// Copyright (c) 2026 Broadcom.

#ifndef __BNG_RE_VERBS_H__
#define __BNG_RE_VERBS_H__

#include <linux/refcount.h>
#include <rdma/ib_verbs.h>

#include "bng_sp.h"
#include "bng_re.h"

int bng_re_query_device(struct ib_device *ibdev, struct ib_device_attr *ib_attr,
			struct ib_udata *udata);
int bng_re_modify_device(struct ib_device *ibdev, int device_modify_mask,
			 struct ib_device_modify *device_modify);
void bng_re_query_fw_str(struct ib_device *ibdev, char *str);
int bng_re_query_port(struct ib_device *ibdev, u32 port_num,
		      struct ib_port_attr *port_attr);
int bng_re_get_port_immutable(struct ib_device *ibdev, u32 port_num,
			      struct ib_port_immutable *immutable);
int bng_re_query_pkey(struct ib_device *ibdev, u32 port_num, u16 index, u16 *pkey);
enum rdma_link_layer bng_re_get_link_layer(struct ib_device *ibdev, u32 port_num);
#endif /* __BNG_RE_VERBS_H__ */
