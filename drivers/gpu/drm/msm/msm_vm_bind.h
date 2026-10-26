/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef __MSM_VM_BIND_H__
#define __MSM_VM_BIND_H__

#include <linux/types.h>

struct device;

int msm_vm_bind_check_op(struct device *dev, u32 op, u32 handle,
			 u64 obj_offset, u64 iova, u64 range, u32 flags,
			 u64 page_size, bool range_valid, bool prr_supported);
int msm_vm_bind_check_bo_range(struct device *dev, u64 obj_offset, u64 range,
			       u64 obj_size);

#endif /* __MSM_VM_BIND_H__ */
