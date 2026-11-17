// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2017-2019 Red Hat, Inc. All Rights Reserved.
 */

#include <linux/poll.h>
#include <linux/wait.h>
#include <linux/fs.h>
#include <linux/anon_inodes.h>
#include <linux/rootns.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>
#include <linux/nsproxy.h>
#include <linux/ns_common.h>
#include <linux/nsfs.h>
#include <linux/pid.h>
#include <linux/user_namespace.h>
#include <linux/compat.h>
#include <uapi/linux/rootns.h>

/*
 * Get a reference to a rootns.
 */
struct rootns *get_rootns(struct rootns *c)
{
	refcount_inc(&c->usage);
	return c;
}

/*
 * Drop a reference on a rootns and clear it if it is no longer in use.
 */
void put_rootns(struct rootns *c)
{
	if (!c || !refcount_dec_and_test(&c->usage))
		return;

	if (c->ns)
		put_nsproxy(c->ns);
	path_put(&c->root);

	if (c->init_pid)
		put_pid(c->init_pid);
	if (c->cred) {
		ns_ref_active_put(c->cred->user_ns);
		put_cred(c->cred);
	}
	kfree(c);
}

/*
 * Allow the user to poll for the rootns dying.
 */
static __poll_t rootns_poll(struct file *file, poll_table *wait)
{
	struct rootns *rootns = file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &rootns->waitq, wait);

	if (READ_ONCE(rootns->state) == ROOTNS_DEAD)
		mask |= EPOLLHUP;

	return mask;
}

static int __rootns_kill(struct rootns *rootns, int sig, bool priv)
{
	struct pid *pid = NULL;
	int ret;

	scoped_guard(spinlock, &rootns->lock) {
		if (rootns->state == ROOTNS_RUNNING)
			pid = get_pid(rootns->init_pid);
	}
	if (!pid)
		return -ESRCH;

	ret = kill_pid(pid, sig, priv);
	put_pid(pid);
	return ret;
}

static int rootns_release(struct inode *inode, struct file *file)
{
	struct rootns *rootns = file->private_data;

	if (rootns->flags & ROOTNS_KILL_ON_CLOSE)
		__rootns_kill(rootns, SIGKILL, true);
	put_rootns(rootns);
	return 0;
}

static const struct file_operations rootns_fops = {
	.poll		= rootns_poll,
	.release	= rootns_release,
};

/*
 * Returns true if the file is a rootns.
 */
bool is_rootns_file(struct file *file)
{
	return file->f_op == &rootns_fops;
}
