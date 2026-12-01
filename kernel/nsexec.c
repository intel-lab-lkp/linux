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
#include <linux/freezer.h>
#include <linux/fs.h>
#include <linux/fs_struct.h>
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
#include <linux/proc_fs.h>
#include <linux/proc_ns.h>
#include <linux/time_namespace.h>
#include <linux/user_namespace.h>
#include <linux/uts_namespace.h>
#include <net/net_namespace.h>
#include <linux/idr.h>
#include <linux/security.h>
#include <uapi/linux/nsexec.h>

#include "exit.h"

static void nsexec_free(struct nsexec *c)
{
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

void nsexec_put(struct nsexec *c)
{
	if (!c || !refcount_dec_and_test(&c->usage))
		return;

	security_nsexec_free(c);
	nsexec_free(c);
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

static bool nsexec_may_use_ns(struct ns_common *ns)
{
	return is_current_namespace(ns) ||
	       ns_capable(ns->ops->owner(ns), CAP_SYS_ADMIN);
}

static long nsexec_share_nsfd(struct nsexec *c, unsigned long arg)
{
	struct ns_common *old_time_children = NULL;
	struct ns_common *old_ns = NULL;
	struct ns_common *ns;
	int ret;

	if (arg > INT_MAX)
		return -EBADF;

	CLASS(fd, f)((int)arg);
	if (fd_empty(f))
		return -EBADF;
	if (!proc_ns_file(fd_file(f)))
		return -EINVAL;

	ns = get_proc_ns(file_inode(fd_file(f)));
	switch (ns->ns_type) {
	case CLONE_NEWCGROUP:
	case CLONE_NEWIPC:
	case CLONE_NEWUTS:
	case CLONE_NEWNET:
		break;
	case CLONE_NEWTIME:
		if (!IS_ENABLED(CONFIG_TIME_NS))
			return -EOPNOTSUPP;
		break;
	default:
		return -EINVAL;
	}

	if (!ns_capable(c->user_ns, CAP_SYS_ADMIN))
		return -EPERM;
	if (!nsexec_may_use_ns(ns))
		return -EPERM;

	ret = security_nsexec_share(c, ns);
	if (ret)
		return ret;

	scoped_guard(spinlock, &c->lock) {
		if (c->state != NSEXEC_INIT)
			return -EBUSY;

		__ns_ref_inc(ns);
		__ns_ref_active_get(ns);

		switch (ns->ns_type) {
		case CLONE_NEWCGROUP:
			old_ns = to_ns_common(c->ns->cgroup_ns);
			c->ns->cgroup_ns = to_cg_ns(ns);
			break;
		case CLONE_NEWIPC:
			old_ns = to_ns_common(c->ns->ipc_ns);
			c->ns->ipc_ns = to_ipc_ns(ns);
			break;
		case CLONE_NEWUTS:
			old_ns = to_ns_common(c->ns->uts_ns);
			c->ns->uts_ns = to_uts_ns(ns);
			break;
		case CLONE_NEWNET:
			old_ns = to_ns_common(c->ns->net_ns);
			c->ns->net_ns = to_net_ns(ns);
			break;
#ifdef CONFIG_TIME_NS
		case CLONE_NEWTIME:
			__ns_ref_inc(ns);
			__ns_ref_active_get(ns);
			old_ns = to_ns_common(c->ns->time_ns);
			old_time_children =
				to_ns_common(c->ns->time_ns_for_children);
			c->ns->time_ns = to_time_ns(ns);
			c->ns->time_ns_for_children = to_time_ns(ns);
			break;
#endif
		default:
			WARN_ON_ONCE(1);
			break;
		}
	}

	__ns_ref_active_put(old_ns);
	old_ns->ops->put(old_ns);
	if (old_time_children) {
		__ns_ref_active_put(old_time_children);
		old_time_children->ops->put(old_time_children);
	}
	return 0;
}

/**
 * DOC: P_NSEXEC
 *
 * ``waitid(P_NSEXEC, nsexec_fd, infop, options, NULL)`` waits freezably until
 * ``nsexec_fd`` reaches ``NSEXEC_DEAD`` (unless ``WNOHANG`` or ``O_NONBLOCK`` is
 * set) and writes init's exit information into ``infop`` without consuming it.
 * ``options`` must include ``WEXITED`` and may include ``WNOHANG`` and
 * ``WNOWAIT``; ``rusage`` must be ``NULL``, and the caller must run in an
 * ancestor active PID namespace.
 */
long nsexec_waitid(int upid, struct waitid_info *infop, int options,
		    struct rusage *ru)
{
	struct pid_namespace *pid_ns;
	unsigned int f_flags;
	struct nsexec *nsexec;
	bool nonblock;
	int status;
	kuid_t uid;
	long ret;

	if (upid < 0 || ru)
		return -EINVAL;
	if (options & ~(WEXITED | WNOHANG | WNOWAIT))
		return -EINVAL;
	if (!(options & WEXITED))
		return -EINVAL;

	CLASS(fd, f)(upid);
	if (fd_empty(f) || !nsexec_is_file(fd_file(f)))
		return -EBADF;

	f_flags = READ_ONCE(fd_file(f)->f_flags);
	nonblock = (options & WNOHANG) || (f_flags & O_NONBLOCK);
	nsexec = fd_file(f)->private_data;
	pid_ns = task_active_pid_ns(current);

	if (!pidns_is_ancestor(nsexec->ns->pid_ns_for_children, pid_ns))
		return -ECHILD;
	for (;;) {
		enum nsexec_state state;

		scoped_guard(spinlock, &nsexec->lock) {
			state = nsexec->state;
			if (state == NSEXEC_INIT)
				return -ECHILD;
			if (state == NSEXEC_DEAD) {
				ret = pid_nr_ns(nsexec->init_pid, pid_ns);
				if (ret <= 0)
					return -ECHILD;
				status = nsexec->exit_code;
				uid = nsexec->init_uid;
			}
		}
		if (state == NSEXEC_DEAD)
			break;
		if (nonblock)
			return (options & WNOHANG) ? 0 : -EAGAIN;

		ret = wait_event_freezable(nsexec->waitq,
					   READ_ONCE(nsexec->state) ==
					   NSEXEC_DEAD ||
					   READ_ONCE(nsexec->state) ==
					   NSEXEC_INIT);
		if (ret)
			return ret;
	}

	if ((status & 0x7f) == 0) {
		infop->cause = CLD_EXITED;
		infop->status = status >> 8;
	} else {
		infop->cause = (status & 0x80) ? CLD_DUMPED : CLD_KILLED;
		infop->status = status & 0x7f;
	}
	infop->pid = ret;
	infop->uid = from_kuid_munged(current_user_ns(), uid);
	return ret;
}

/**
 * DOC: pidfd_send_signal
 *
 * ``pidfd_send_signal(nsexec_fd, sig, NULL, 0)`` delivers ``sig`` (or ``0`` for
 * a permission and existence probe) once to each member thread group in a
 * running nsexec. ``info`` must be ``NULL``, ``flags`` must be ``0``, and the
 * caller must run in an ancestor active PID namespace.
 */
int nsexec_send_signal(struct file *file, int sig,
			struct siginfo __user *info, unsigned int flags)
{
	struct nsexec *nsexec = file->private_data;
	struct pid_namespace *pid_ns = nsexec->ns->pid_ns_for_children;
	bool any_success = false;
	bool any_other = false;
	bool any_perm = false;
	int other_err = 0;
	struct pid *pid;
	int ret;
	int nr;

	if (info || flags || sig < 0 || !valid_signal(sig))
		return -EINVAL;
	if (!pidns_is_ancestor(pid_ns, task_active_pid_ns(current)))
		return -EXDEV;
	if (READ_ONCE(nsexec->state) != NSEXEC_RUNNING)
		return -ESRCH;

	ret = security_nsexec_kill(nsexec, sig);
	if (ret)
		return ret;

	scoped_guard(rcu) {
		read_lock(&tasklist_lock);
		idr_for_each_entry(&pid_ns->idr, pid, nr) {
			struct task_struct *task = pid_task(pid, PIDTYPE_TGID);
			int err;

			if (!task)
				continue;

			err = group_send_sig_info(sig, SEND_SIG_NOINFO, task,
						  PIDTYPE_MAX);
			if (!err) {
				any_success = true;
			} else if (err == -EPERM) {
				any_perm = true;
			} else if (err != -ESRCH && !any_other) {
				any_other = true;
				other_err = err;
			}
		}
		read_unlock(&tasklist_lock);
	}

	if (any_success)
		return 0;
	if (any_other)
		return other_err;
	if (any_perm)
		return -EPERM;
	return -ESRCH;
}

static long nsexec_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct nsexec *nsexec = file->private_data;

	switch (cmd) {
	case NSEXEC_GET_NSFD:
		return nsexec_get_nsfd(nsexec, arg);
	case NSEXEC_SHARE_NSFD:
		return nsexec_share_nsfd(nsexec, arg);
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
		goto err_free;
	}
	c->user_ns = user_ns;
	ns_ref_active_get(user_ns);

	if (!ns_capable(user_ns, CAP_SYS_ADMIN)) {
		ret = -EPERM;
		goto err_free;
	}

	ns = create_new_namespaces(clone_flags, current, user_ns, NULL);
	if (IS_ERR(ns)) {
		ret = PTR_ERR(ns);
		goto err_free;
	}

	if (ns->time_ns != ns->time_ns_for_children) {
		get_time_ns(ns->time_ns_for_children);
		put_time_ns(ns->time_ns);
		ns->time_ns = ns->time_ns_for_children;
	}
	c->ns = ns;
	nsproxy_ns_active_get(ns);

	ret = security_nsexec_alloc(c, flags);
	if (ret < 0)
		goto err_free;

	return c;

err_free:
	nsexec_free(c);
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

/**
 * DOC: CLONE_INTO_NSEXEC
 *
 * Passing ``CLONE_INTO_NSEXEC`` in ``struct clone_args.flags`` (with
 * ``size >= CLONE_ARGS_SIZE_VER3``) spawns the child into the nsexec identified
 * by ``struct clone_args.nsexec`` once ``"/"`` is mounted in its mount
 * namespace. The first caller bootstraps PID 1 while concurrent bootstrap
 * callers wait killably; subsequent callers join the running PID namespace
 * until teardown begins.
 *
 * Requires ``CAP_SYS_ADMIN`` and ``CAP_SYS_CHROOT`` in the target user
 * namespace (plus ``CAP_SYS_CHROOT`` in the caller's user namespace when
 * chrooted), membership or ``CAP_SYS_ADMIN`` in the owning user namespace of
 * any shared namespaces, and an ancestor active PID namespace. May be combined
 * with ``CLONE_VFORK``, ``CLONE_PIDFD``, ``CLONE_PIDFD_AUTOKILL``,
 * ``CLONE_AUTOREAP``, ``CLONE_CLEAR_SIGHAND``, ``CLONE_INTO_CGROUP``, and
 * ``CLONE_NNP``.
 *
 * When ``current`` is outside the nsexec's user namespace, the child's
 * credentials are copied from ``current`` and installed into the nsexec's
 * user namespace with capabilities recomputed as in ``setns(CLONE_NEWUSER)``,
 * retaining ``current``'s kernel UID, GID, and supplementary groups as mapped
 * there.
 *
 * ``CLONE_VM``, ``CLONE_FILES``, ``CLONE_FS``, and ``CLONE_SIGHAND`` are
 * rejected so the child never shares mutable task state with the caller.
 * Whenever the caller's ``exec_state`` originates outside the nsexec's user
 * namespace, the child keeps ``exec_state->user_ns`` in that outer user
 * namespace and resets dumpability to ``suid_dumpable``; until ``execve()``,
 * ``ptrace_may_access()`` checks ``CAP_SYS_PTRACE`` against the outer user
 * namespace, preventing processes already running inside the nsexec from
 * tracing the child or accessing ``/proc/<pid>/{exe,mem,fd}``.
 */
static bool nsexec_pidns_alive(struct pid_namespace *pid_ns)
{
	for (; pid_ns != &init_pid_ns; pid_ns = pid_ns->parent) {
		if (!(READ_ONCE(pid_ns->pid_allocated) & PIDNS_ADDING))
			return false;
	}
	return true;
}

static int nsexec_check_namespaces(struct nsexec *nsexec)
{
	struct nsproxy *ns = nsexec->ns;

	if (!nsexec_may_use_ns(to_ns_common(ns->cgroup_ns)) ||
	    !nsexec_may_use_ns(to_ns_common(ns->ipc_ns)) ||
	    !nsexec_may_use_ns(to_ns_common(ns->uts_ns)) ||
	    !nsexec_may_use_ns(to_ns_common(ns->net_ns)))
		return -EPERM;
#ifdef CONFIG_TIME_NS
	if (!nsexec_may_use_ns(to_ns_common(ns->time_ns)))
		return -EPERM;
#endif
	return 0;
}

int nsexec_prepare_fork(struct kernel_clone_args *args)
{
	struct file *file __free(fput) = fget(args->nsexec_fd);
	struct path root __free(path_put) = {};
	struct pid_namespace *pid_ns;
	bool bootstrapping = false;
	struct nsexec *nsexec;
	int ret;

	if (!file)
		return -EBADF;
	if (!nsexec_is_file(file))
		return -EINVAL;

	nsexec = file->private_data;
	if (!ns_capable(nsexec->user_ns, CAP_SYS_ADMIN) ||
	    !ns_capable(nsexec->user_ns, CAP_SYS_CHROOT))
		return -EPERM;
	if (current_chrooted() && !ns_capable(current_user_ns(), CAP_SYS_CHROOT))
		return -EPERM;

	pid_ns = nsexec->ns->pid_ns_for_children;
	if (!pidns_is_ancestor(pid_ns, task_active_pid_ns(current)))
		return -EXDEV;

	ret = mnt_ns_get_root(nsexec->ns->mnt_ns, &root);
	if (ret)
		return ret;

	for (;;) {
		bool wait = false;

		scoped_guard(spinlock, &nsexec->lock) {
			switch (nsexec->state) {
			case NSEXEC_INIT:
				if (!nsexec_pidns_alive(pid_ns))
					return -ESRCH;
				if (READ_ONCE(pid_ns->child_reaper))
					return -EBUSY;
				WRITE_ONCE(nsexec->state, NSEXEC_FORKING);
				bootstrapping = true;
				break;
			case NSEXEC_FORKING:
				wait = true;
				break;
			case NSEXEC_RUNNING:
				if (!nsexec_pidns_alive(pid_ns))
					return -ESRCH;
				break;
			case NSEXEC_DEAD:
				return -ESRCH;
			}
		}
		if (!wait)
			break;

		ret = wait_event_killable(nsexec->waitq,
					  READ_ONCE(nsexec->state) !=
					  NSEXEC_FORKING);
		if (ret)
			return ret;
	}

	ret = nsexec_check_namespaces(nsexec);
	if (ret)
		goto err_forking;

	ret = security_nsexec_clone(nsexec);
	if (ret)
		goto err_forking;

	args->nsexec_file = no_free_ptr(file);
	args->nsexec = nsexec;
	args->nsexec_bootstrapping = bootstrapping;
	return 0;

err_forking:
	if (bootstrapping) {
		scoped_guard(spinlock, &nsexec->lock) {
			if (nsexec->state == NSEXEC_FORKING)
				WRITE_ONCE(nsexec->state, NSEXEC_INIT);
		}
		wake_up_all(&nsexec->waitq);
	}
	return ret;
}

int nsexec_finish_fork(struct kernel_clone_args *args,
			struct task_struct *p)
{
	struct file *file __free(fput) = args->nsexec_file;
	struct nsexec *nsexec = args->nsexec;
	struct pid_namespace *pid_ns = nsexec->ns->pid_ns_for_children;
	int ret;

	args->nsexec_file = NULL;
	args->nsexec = NULL;
	if (!IS_ERR(p)) {
		if (args->nsexec_bootstrapping)
			wake_up_all(&nsexec->waitq);
		if (current->nsproxy->time_ns != nsexec->ns->time_ns)
			timens_commit(p, nsexec->ns->time_ns);
		return 0;
	}

	ret = PTR_ERR(p);
	if (args->nsexec_bootstrapping) {
		scoped_guard(spinlock, &nsexec->lock) {
			if (nsexec->state == NSEXEC_FORKING)
				WRITE_ONCE(nsexec->state, NSEXEC_INIT);
		}
		wake_up_all(&nsexec->waitq);
		if (ret == -EINVAL && !args->set_tid_size &&
		    (READ_ONCE(pid_ns->child_reaper) ||
		     (READ_ONCE(pid_ns->pid_allocated) & ~PIDNS_ADDING)))
			ret = -EBUSY;
	}
	if ((ret == -ENOMEM || ret == -EBUSY) &&
	    !nsexec_pidns_alive(pid_ns))
		return -ESRCH;

	return ret;
}
