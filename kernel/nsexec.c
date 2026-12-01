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
#include <linux/cgroup_namespace.h>
#include <linux/ipc_namespace.h>
#include <linux/mnt_namespace.h>
#include <linux/nsproxy.h>
#include <linux/ns_common.h>
#include <linux/nsfs.h>
#include <linux/pid.h>
#include <linux/pid_namespace.h>
#include <linux/time_namespace.h>
#include <linux/user_namespace.h>
#include <linux/uts_namespace.h>
#include <net/net_namespace.h>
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

static long nsexec_get_nsfd(struct nsexec *nsexec, unsigned long nstype)
{
	struct ns_common *ns = NULL;

	if (nstype > UINT_MAX)
		return -EINVAL;
	if (!ns_capable(nsexec->user_ns, CAP_SYS_ADMIN))
		return -EPERM;

	if (nstype == CLONE_NEWPID) {
		if (!pidns_is_ancestor(nsexec->ns->pid_ns_for_children,
				       task_active_pid_ns(current)))
			return -EXDEV;
		if (READ_ONCE(nsexec->state) != NSEXEC_RUNNING)
			return -ESRCH;
	}

	scoped_guard(spinlock, &nsexec->lock) {
		switch (nstype) {
		case CLONE_NEWNS:
			ns = from_mnt_ns(nsexec->ns->mnt_ns);
			break;
		case CLONE_NEWCGROUP:
			ns = to_ns_common(nsexec->ns->cgroup_ns);
			break;
		case CLONE_NEWUTS:
			ns = to_ns_common(nsexec->ns->uts_ns);
			break;
		case CLONE_NEWIPC:
			ns = to_ns_common(nsexec->ns->ipc_ns);
			break;
		case CLONE_NEWUSER:
			ns = to_ns_common(nsexec->user_ns);
			break;
		case CLONE_NEWPID:
			ns = to_ns_common(nsexec->ns->pid_ns_for_children);
			break;
		case CLONE_NEWNET:
			ns = to_ns_common(nsexec->ns->net_ns);
			break;
		case CLONE_NEWTIME:
#ifdef CONFIG_TIME_NS
			ns = to_ns_common(nsexec->ns->time_ns);
			break;
#else
			return -EOPNOTSUPP;
#endif
		default:
			return -EINVAL;
		}

		if (!__ns_ref_get(ns))
			return -ESRCH;
	}

	return open_namespace(ns);
}

static long nsexec_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct nsexec *nsexec = file->private_data;

	switch (cmd) {
	case NSEXEC_GET_NSFD:
		return nsexec_get_nsfd(nsexec, arg);
	default:
		return -ENOIOCTLCMD;
	}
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
	.unlocked_ioctl	= nsexec_ioctl,
	.compat_ioctl	= nsexec_ioctl,
	.release	= nsexec_release,
};

bool nsexec_is_file(struct file *file)
{
	return file->f_op == &nsexec_fops;
}

void nsexec_copy(struct pid *pid, struct nsexec *c)
{
	if (likely(!c || !is_child_reaper(pid)))
		return;

	scoped_guard(spinlock, &c->lock) {
		if (c->state != NSEXEC_FORKING)
			return;
		refcount_inc(&c->usage);
		ns_of_pid(pid)->nsexec = c;
		WRITE_ONCE(c->init_pid, get_pid(pid));
		WRITE_ONCE(c->state, NSEXEC_RUNNING);
	}
}

void nsexec_exit(struct pid_namespace *pid_ns, struct task_struct *tsk)
{
	struct nsexec *c = pid_ns->nsexec;
	struct task_struct *leader;
	kuid_t uid;
	int status;

	if (!c)
		return;

	leader = tsk->group_leader;
	uid = task_uid(leader);
	status = (tsk->signal->flags & SIGNAL_GROUP_EXIT) ?
		 tsk->signal->group_exit_code : leader->exit_code;

	scoped_guard(spinlock, &c->lock) {
		c->exit_code = status;
		c->init_uid = uid;
		WRITE_ONCE(c->state, NSEXEC_DEAD);
	}

	pid_ns->nsexec = NULL;
	__wake_up(&c->waitq, TASK_NORMAL, 0, poll_to_key(EPOLLHUP));
	nsexec_put(c);
}

static struct user_namespace *nsexec_create_user_ns(void)
{
	struct user_namespace *user_ns;
	struct cred *new;
	int ret;

	new = prepare_creds();
	if (!new)
		return ERR_PTR(-ENOMEM);

	ret = create_user_ns(new);
	if (ret < 0) {
		abort_creds(new);
		return ERR_PTR(ret);
	}

	user_ns = get_user_ns(new->user_ns);
	abort_creds(new);
	return user_ns;
}

static struct nsexec *nsexec_create(unsigned int flags)
{
	u64 clone_flags = CLONE_NEWNS | CLONE_EMPTY_MNTNS | CLONE_NEWPID |
			  CLONE_NEWCGROUP | CLONE_NEWUTS | CLONE_NEWIPC |
			  CLONE_NEWNET |
			  (IS_ENABLED(CONFIG_TIME_NS) ? CLONE_NEWTIME : 0);
	struct user_namespace *user_ns;
	struct nsproxy *ns;
	struct nsexec *c;
	int ret;

	c = kzalloc_obj(*c, GFP_KERNEL);
	if (!c)
		return ERR_PTR(-ENOMEM);

	init_waitqueue_head(&c->waitq);
	spin_lock_init(&c->lock);
	refcount_set(&c->usage, 1);
	c->flags = flags;

	user_ns = nsexec_create_user_ns();
	if (IS_ERR(user_ns)) {
		ret = PTR_ERR(user_ns);
		goto err_put;
	}
	c->user_ns = user_ns;
	ns_ref_active_get(user_ns);

	if (!ns_capable(user_ns, CAP_SYS_ADMIN)) {
		ret = -EPERM;
		goto err_put;
	}

	ns = create_new_namespaces(clone_flags, current, user_ns, NULL);
	if (IS_ERR(ns)) {
		ret = PTR_ERR(ns);
		goto err_put;
	}

	if (ns->time_ns != ns->time_ns_for_children) {
		get_time_ns(ns->time_ns_for_children);
		put_time_ns(ns->time_ns);
		ns->time_ns = ns->time_ns_for_children;
	}
	c->ns = ns;
	nsproxy_ns_active_get(ns);

	return c;

err_put:
	nsexec_put(c);
	return ERR_PTR(ret);
}

/**
 * sys_nsexec_open - Open a new nsexec
 * @flags: Combination of &enum nsexec_flags values
 *
 * Allocate an nsexec owning a fresh child user namespace (with the caller's
 * effective UID and GID as owner and initially empty ID mappings) and dedicated
 * empty mount, PID, UTS, IPC, network, cgroup, and time namespaces. Control
 * operations authorize against capabilities in the nsexec's owning user
 * namespace.
 *
 * Return: Close-on-exec nsexec file descriptor on success, negative error code
 *         on failure.
 */
SYSCALL_DEFINE1(nsexec_open, unsigned int, flags)
{
	struct nsexec *c;
	int fd;

	if (flags & ~NSEXEC_ALL_FLAGS)
		return -EINVAL;

	c = nsexec_create(flags);
	if (IS_ERR(c))
		return PTR_ERR(c);

	fd = anon_inode_getfd("nsexec", &nsexec_fops, c, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		nsexec_put(c);

	return fd;
}
