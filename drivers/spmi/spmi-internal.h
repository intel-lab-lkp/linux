/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Google LLC
 */
#ifndef _SPMI_INTERNAL_H
#define _SPMI_INTERNAL_H

#include <linux/spmi.h>

int spmi_cmd(struct spmi_controller *ctrl, u8 opcode, u8 sid);
int spmi_read_cmd(struct spmi_controller *ctrl, u8 opcode,
		  u8 sid, u16 addr, u8 *buf, size_t len);
int spmi_write_cmd(struct spmi_controller *ctrl, u8 opcode,
		   u8 sid, u16 addr, const u8 *buf, size_t len);

#if IS_ENABLED(CONFIG_DEBUG_FS)
void spmi_debugfs_init(void);
void spmi_debugfs_exit(void);
void spmi_controller_debugfs_init(struct spmi_controller *ctrl);
void spmi_controller_debugfs_remove(struct spmi_controller *ctrl);
#else
static inline void spmi_debugfs_init(void) {}
static inline void spmi_debugfs_exit(void) {}
static inline void spmi_controller_debugfs_init(struct spmi_controller *ctrl) {}
static inline void spmi_controller_debugfs_remove(struct spmi_controller *ctrl) {}
#endif

#endif /* _SPMI_INTERNAL_H */
