/* SPDX-License-Identifier: (GPL-2.0 OR BSD-3-Clause) */
/*
 * Wave6 series multi-standard codec IP - wave6 backend interface
 *
 * Copyright (C) 2026 CHIPS&MEDIA INC
 */

#ifndef __WAVE6_HW_H__
#define __WAVE6_HW_H__

enum product_id {
	PRODUCT_ID_617,
	PRODUCT_ID_627,
	PRODUCT_ID_637,
	PRODUCT_ID_NONE,
};

bool wave6_vpu_is_init(struct vpu_core_device *core);
int wave6_vpu_get_version(struct vpu_core_device *core);
void wave6_vpu_enable_interrupt(struct vpu_core_device *core);

#endif /* __WAVE6_HW_H__ */
