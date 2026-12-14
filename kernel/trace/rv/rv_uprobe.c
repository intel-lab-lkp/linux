// SPDX-License-Identifier: GPL-2.0
/*
 * Generic uprobe infrastructure for RV monitors.
 */
#include <linux/dcache.h>
#include <linux/path.h>
#include <linux/uprobes.h>
#include <rv/rv_uprobe.h>

int rv_uprobe_register(const struct path *path, loff_t offset,
		       struct rv_uprobe *p)
{
	struct inode *inode = d_real_inode(path->dentry);
	int ret;

	p->uprobe = uprobe_register(inode, offset, 0, &p->uc);
	if (IS_ERR(p->uprobe)) {
		ret = PTR_ERR(p->uprobe);
		p->uprobe = NULL;
		return ret;
	}

	return 0;
}

bool rv_uprobe_is_registered(const struct rv_uprobe *p)
{
	return p->uprobe;
}

void rv_uprobe_unregister_nosync(struct rv_uprobe *p)
{
	if (!p->uprobe)
		return;

	uprobe_unregister_nosync(p->uprobe, &p->uc);
	p->uprobe = NULL;
}

/* Global barrier over every probe dequeued so far. */
void rv_uprobe_unregister_sync(void)
{
	uprobe_unregister_sync();
}
