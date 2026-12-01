// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2017-2019 Red Hat, Inc. All Rights Reserved.
 * Copyright (C) 2026 Opinsys Oy
 */

/**
 * DOC: Overview
 *
 * An nsexec is an anonymous-inode control object opened by ``nsexec_open()``
 * that binds a detached namespace set, an initially empty mount namespace, an
 * owning user namespace, and an init process lifecycle.
 */

#include <linux/poll.h>
#include <linux/wait.h>
#include <uapi/linux/wait.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/anon_inodes.h>
#include <linux/nsexec.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>
#include <linux/mnt_namespace.h>
#include <linux/nsproxy.h>
#include <linux/ns_common.h>
#include <linux/nsfs.h>
#include <linux/pid.h>
#include <linux/pid_namespace.h>
#include <linux/time_namespace.h>
#include <linux/user_namespace.h>
#include <linux/idr.h>
#include <uapi/linux/nsexec.h>

void nsexec_put(struct nsexec *c)
{
	if (!c || !refcount_dec_and_test(&c->usage))
		return;

	if (c->ns)
		put_nsproxy(c->ns);
	if (c->init_pid)
		put_pid(c->init_pid);
	if (c->user_ns) {
		ns_ref_active_put(c->user_ns);
		put_user_ns(c->user_ns);
	}
	kfree(c);
}

static __poll_t nsexec_poll(struct file *file, poll_table *wait)
{
	struct nsexec *nsexec = file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &nsexec->waitq, wait);

	if (READ_ONCE(nsexec->state) == NSEXEC_DEAD)
		mask |= EPOLLHUP;

	return mask;
}

static int nsexec_release(struct inode *inode, struct file *file)
{
	struct nsexec *nsexec = file->private_data;

	if (nsexec->flags & NSEXEC_AUTOKILL) {
		struct pid *pid = NULL;

		scoped_guard(spinlock, &nsexec->lock) {
			if (nsexec->state == NSEXEC_RUNNING)
				pid = get_pid(nsexec->init_pid);
		}
		if (pid) {
			kill_pid(pid, SIGKILL, true);
			put_pid(pid);
		}
	}
	nsexec_put(nsexec);
	return 0;
}

static const struct file_operations nsexec_fops = {
	.poll		= nsexec_poll,
	.release	= nsexec_release,
};

bool nsexec_is_file(struct file *file)
{
	return file->f_op == &nsexec_fops;
}
