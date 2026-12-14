/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (C) 2026 Wen Yang <wen.yang@linux.dev> */
/*
 * Generic uprobe infrastructure for RV monitors.
 */

#ifndef _RV_UPROBE_H
#define _RV_UPROBE_H

#include <linux/types.h>
#include <linux/uprobes.h>

struct path;

/*
 * The caller owns the probed struct path for the full uprobe lifetime.
 * Free the containing struct and release the path only after
 * rv_uprobe_unregister_nosync() + rv_uprobe_unregister_sync().
 */
struct rv_uprobe {
	struct uprobe_consumer	uc;
	struct uprobe		*uprobe;
};

bool rv_uprobe_is_registered(const struct rv_uprobe *p);
int rv_uprobe_register(const struct path *path, loff_t offset,
		       struct rv_uprobe *p);
void rv_uprobe_unregister_nosync(struct rv_uprobe *p);
void rv_uprobe_unregister_sync(void);

#endif /* _RV_UPROBE_H */
