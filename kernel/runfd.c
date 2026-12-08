// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2017-2019 Red Hat, Inc. All Rights Reserved.
 * Copyright (C) 2026 Opinsys Oy
 */

/**
 * DOC: Overview
 *
 * A run is one instance of a container, from setup through init exit.
 * ``runfd()`` creates a run and returns its control file descriptor before
 * any process starts. Namespaces can be configured through file descriptors
 * before ``clone3()`` starts init.
 */

#include <linux/poll.h>
#include <linux/refcount.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <linux/compat.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/fs_struct.h>
#include <linux/anon_inodes.h>
#include <linux/runfd.h>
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
#include <uapi/linux/runfd.h>

/**
 * enum runfd_state - run lifecycle states
 * @RUNFD_NEW:	Build phase after ``runfd()`` before any
 *			process has entered. ``RUNFD_SHARE_NSFD`` is
 *			permitted, and ``"/"`` must be mounted in the mount
 *			namespace before entry.
 * @RUNFD_STARTING:	Bootstrap phase while the first
 *			``clone3(CLONE_INTO_RUNFD)`` call creates PID 1.
 *			Concurrent callers wait killably; reverts to
 *			%RUNFD_NEW if ``copy_process()`` fails, or advances
 *			to %RUNFD_RUNNING once PID 1 is ready to run.
 * @RUNFD_RUNNING:	Live phase while PID 1 is attached. Subsequent
 *			``clone3(CLONE_INTO_RUNFD)`` calls join the PID
 *			namespace until teardown begins,
 *			``RUNFD_GET_NSFD(CLONE_NEWPID)`` and
 *			``pidfd_send_signal()`` are enabled, and
 *			``RUNFD_SHARE_NSFD`` returns ``-EBUSY``.
 * @RUNFD_DEAD:	Terminal phase entered after PID 1 exits and the PID
 *			namespace has killed and reaped all member processes.
 *			``poll()`` reports ``POLLHUP`` and
 *			``RUNFD_GET_EXIT_STATUS`` reports PID 1's exit status.
 *
 * State transitions advance from %RUNFD_NEW through %RUNFD_STARTING and
 * %RUNFD_RUNNING to %RUNFD_DEAD, reverting from %RUNFD_STARTING to
 * %RUNFD_NEW only if the initial bootstrap fork fails.
 */
enum runfd_state {
	RUNFD_NEW	= 0,
	RUNFD_STARTING	= 1,
	RUNFD_RUNNING	= 2,
	RUNFD_DEAD	= 3,
};

struct run {
	refcount_t		usage;
	int			exit_code;
	struct user_namespace	*user_ns;
	struct nsproxy		*ns;
	struct pid		*init_pid;
	spinlock_t		lock;		/* Guards run lifecycle state */
	wait_queue_head_t	waitq;
	unsigned int		flags;
	enum runfd_state	state;
};

/**
 * runfd_nsproxy() - Inspect the namespaces of a run from a runfd LSM hook
 * @run: the run passed to the hook
 *
 * The namespace set is stable for the duration of a runfd_alloc, runfd_free
 * or runfd_clone hook. The caller must not modify or retain the result.
 *
 * Return: The run's borrowed namespace set.
 */
const struct nsproxy *runfd_nsproxy(const struct run *run)
{
	return run->ns;
}

/**
 * runfd_flags() - Inspect the creation flags of a run from a runfd LSM hook
 * @run: the run passed to the hook
 *
 * Return: The flags passed to runfd().
 */
unsigned int runfd_flags(const struct run *run)
{
	return run->flags;
}

static void runfd_free(struct run *c)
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

static void runfd_put(struct run *c)
{
	if (!c || !refcount_dec_and_test(&c->usage))
		return;

	security_runfd_free(c);
	runfd_free(c);
}

static __poll_t runfd_poll(struct file *file, poll_table *wait)
{
	struct run *run = file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &run->waitq, wait);

	if (READ_ONCE(run->state) == RUNFD_DEAD)
		mask |= EPOLLHUP;

	return mask;
}

static long runfd_get_nsfd(struct run *run, unsigned long nstype)
{
	struct ns_common *ns = NULL;
	int ret;

	if (nstype > UINT_MAX)
		return -EINVAL;
	if (!ns_capable(run->user_ns, CAP_SYS_ADMIN))
		return -EPERM;

	if (nstype == CLONE_NEWPID) {
		if (!pidns_is_ancestor(run->ns->pid_ns_for_children,
				       task_active_pid_ns(current)))
			return -EXDEV;
		if (READ_ONCE(run->state) != RUNFD_RUNNING)
			return -ESRCH;
	}

	scoped_guard(spinlock, &run->lock) {
		switch (nstype) {
		case CLONE_NEWNS:
			ns = from_mnt_ns(run->ns->mnt_ns);
			break;
		case CLONE_NEWCGROUP:
			ns = to_ns_common(run->ns->cgroup_ns);
			break;
		case CLONE_NEWUTS:
			ns = to_ns_common(run->ns->uts_ns);
			break;
		case CLONE_NEWIPC:
			ns = to_ns_common(run->ns->ipc_ns);
			break;
		case CLONE_NEWUSER:
			ns = to_ns_common(run->user_ns);
			break;
		case CLONE_NEWPID:
			ns = to_ns_common(run->ns->pid_ns_for_children);
			break;
		case CLONE_NEWNET:
			ns = to_ns_common(run->ns->net_ns);
			break;
		case CLONE_NEWTIME:
#ifdef CONFIG_TIME_NS
			ns = to_ns_common(run->ns->time_ns);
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

	if (!is_current_namespace(ns)) {
		ret = security_namespace_use(ns);
		if (ret) {
			ns->ops->put(ns);
			return ret;
		}
	}

	return open_namespace(ns);
}

static bool runfd_may_use_ns(struct ns_common *ns)
{
	return is_current_namespace(ns) ||
	       ns_capable(ns->ops->owner(ns), CAP_SYS_ADMIN);
}

static long runfd_share_nsfd(struct run *c, unsigned long arg)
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
	if (!runfd_may_use_ns(ns))
		return -EPERM;

	ret = security_namespace_use(ns);
	if (ret)
		return ret;

	scoped_guard(spinlock, &c->lock) {
		if (c->state != RUNFD_NEW ||
		    refcount_read(&c->ns->count) != 1)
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

static long runfd_get_exit_status(struct run *run, u32 __user *statusp)
{
	u32 status;

	if (!pidns_is_ancestor(run->ns->pid_ns_for_children,
			       task_active_pid_ns(current)))
		return -EXDEV;

	scoped_guard(spinlock, &run->lock) {
		if (run->state != RUNFD_DEAD)
			return -EAGAIN;
		status = run->exit_code;
	}

	return put_user(status, statusp);
}

/**
 * DOC: pidfd_send_signal
 *
 * ``pidfd_send_signal(run_fd, sig, NULL, 0)`` attempts delivery once per
 * member thread group in a running run. Use ``sig == 0`` to probe existence
 * and permission without sending a signal. ``info`` must be ``NULL``,
 * ``flags`` must be ``0``, and the caller must run in an ancestor active
 * PID namespace.
 * Only groups published at the time of the operation are signaled. Children
 * whose fork has not yet been published are not targets.
 *
 * Permission is checked separately for each group. The call succeeds if
 * at least one group accepts the operation; others may have been denied.
 * If all attempts fail, the first error other than -ESRCH or -EPERM takes
 * precedence, then -EPERM if any group denied permission, otherwise -ESRCH.
 */
int runfd_send_signal(struct file *file, int sig,
		      struct siginfo __user *info, unsigned int flags)
{
	struct run *run = file->private_data;
	struct pid_namespace *pid_ns = run->ns->pid_ns_for_children;
	bool any_success = false;
	bool any_perm = false;
	int other_err = 0;
	struct pid *pid;
	int nr;

	if (info || flags || !valid_signal(sig))
		return -EINVAL;
	if (!pidns_is_ancestor(pid_ns, task_active_pid_ns(current)))
		return -EINVAL;
	if (READ_ONCE(run->state) != RUNFD_RUNNING)
		return -ESRCH;

	scoped_guard(rcu) {
		read_lock(&tasklist_lock);
		idr_for_each_entry(&pid_ns->idr, pid, nr) {
			struct task_struct *task = pid_task(pid, PIDTYPE_TGID);
			int err;

			if (!task)
				continue;

			err = group_send_sig_info(sig, SEND_SIG_NOINFO, task,
						  PIDTYPE_TGID);
			if (!err) {
				any_success = true;
				if (!sig)
					break;
			} else if (err == -EPERM) {
				any_perm = true;
			} else if (err != -ESRCH && !other_err) {
				other_err = err;
			}
		}
		read_unlock(&tasklist_lock);
	}

	if (any_success)
		return 0;
	if (other_err)
		return other_err;
	if (any_perm)
		return -EPERM;
	return -ESRCH;
}

static long runfd_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct run *run = file->private_data;

	switch (cmd) {
	case RUNFD_GET_NSFD:
		return runfd_get_nsfd(run, arg);
	case RUNFD_SHARE_NSFD:
		return runfd_share_nsfd(run, arg);
	case RUNFD_GET_EXIT_STATUS:
		return runfd_get_exit_status(run, (u32 __user *)arg);
	default:
		return -ENOIOCTLCMD;
	}
}

#ifdef CONFIG_COMPAT
static long runfd_compat_ioctl(struct file *file, unsigned int cmd,
			       unsigned long arg)
{
	if (cmd == RUNFD_GET_EXIT_STATUS)
		return compat_ptr_ioctl(file, cmd, arg);
	return runfd_ioctl(file, cmd, arg);
}
#endif

static int runfd_release(struct inode *inode, struct file *file)
{
	struct run *run = file->private_data;

	if (run->flags & RUNFD_AUTOKILL) {
		struct pid *pid = NULL;

		scoped_guard(spinlock, &run->lock) {
			if (run->state == RUNFD_RUNNING)
				pid = get_pid(run->init_pid);
		}
		if (pid) {
			kill_pid(pid, SIGKILL, true);
			put_pid(pid);
		}
	}
	runfd_put(run);
	return 0;
}

static const struct file_operations runfd_fops = {
	.poll		= runfd_poll,
	.unlocked_ioctl	= runfd_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= runfd_compat_ioctl,
#endif
	.release	= runfd_release,
};

/**
 * runfd_get_nsproxy() - Get the namespace set of a run
 * @file: a run file
 *
 * ``RUNFD_SHARE_NSFD`` fails with ``-EBUSY`` until the returned set is
 * released with put_nsproxy(), so its members stay fixed while it is held.
 *
 * Return: the namespace set, or %NULL if @file is not a run file.
 */
struct nsproxy *runfd_get_nsproxy(struct file *file)
{
	struct run *c;

	if (!runfd_is_file(file))
		return NULL;

	c = file->private_data;
	guard(spinlock)(&c->lock);
	get_nsproxy(c->ns);
	return c->ns;
}

bool runfd_is_file(struct file *file)
{
	return file->f_op == &runfd_fops;
}

void runfd_copy(struct pid *pid, struct file *file)
{
	struct run *c;

	if (likely(!file || !is_child_reaper(pid)))
		return;

	c = file->private_data;

	scoped_guard(spinlock, &c->lock) {
		if (c->state != RUNFD_STARTING)
			return;
		refcount_inc(&c->usage);
		ns_of_pid(pid)->run = c;
		WRITE_ONCE(c->init_pid, get_pid(pid));
	}
}

void runfd_exit(struct pid_namespace *pid_ns, struct task_struct *tsk)
{
	struct run *c = pid_ns->run;
	struct task_struct *leader;
	int status;

	if (!c)
		return;

	leader = tsk->group_leader;
	status = (tsk->signal->flags & SIGNAL_GROUP_EXIT) ?
		 tsk->signal->group_exit_code : leader->exit_code;

	scoped_guard(spinlock, &c->lock) {
		c->exit_code = status;
		WRITE_ONCE(c->state, RUNFD_DEAD);
	}

	pid_ns->run = NULL;
	__wake_up(&c->waitq, TASK_NORMAL, 0, poll_to_key(EPOLLHUP));
	runfd_put(c);
}

static struct user_namespace *runfd_create_user_ns(void)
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

static struct run *runfd_create(unsigned int flags)
{
	u64 clone_flags = CLONE_NEWNS | CLONE_EMPTY_MNTNS | CLONE_NEWPID |
			  CLONE_NEWCGROUP | CLONE_NEWUTS | CLONE_NEWIPC |
			  CLONE_NEWNET |
			  (IS_ENABLED(CONFIG_TIME_NS) ? CLONE_NEWTIME : 0);
	struct user_namespace *user_ns;
	struct nsproxy *ns;
	struct run *c;
	int ret;

	c = kzalloc_obj(*c, GFP_KERNEL_ACCOUNT);
	if (!c)
		return ERR_PTR(-ENOMEM);

	init_waitqueue_head(&c->waitq);
	spin_lock_init(&c->lock);
	refcount_set(&c->usage, 1);
	c->flags = flags;

	user_ns = runfd_create_user_ns();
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

	ret = security_runfd_alloc(c, flags);
	if (ret < 0)
		goto err_security;

	return c;

err_security:
	security_runfd_free(c);
err_free:
	runfd_free(c);
	return ERR_PTR(ret);
}

/**
 * sys_runfd - Create a run and return its file descriptor
 * @flags: Combination of &enum runfd_flags values
 *
 * Allocate a run owning a fresh child user namespace (with the caller's
 * effective UID and GID as owner and initially empty ID mappings), an empty
 * mount namespace, and new PID, UTS, IPC, network, cgroup, and time
 * namespaces. The time namespace requires ``CONFIG_TIME_NS``. Control
 * operations authorize against capabilities in the run's owning user
 * namespace.
 *
 * Return: Close-on-exec run file descriptor on success, negative error code
 *         on failure.
 */
SYSCALL_DEFINE1(runfd, unsigned int, flags)
{
	struct run *c;
	int fd;

	if (flags & ~RUNFD_AUTOKILL)
		return -EINVAL;

	c = runfd_create(flags);
	if (IS_ERR(c))
		return PTR_ERR(c);

	fd = anon_inode_getfd("runfd", &runfd_fops, c, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		runfd_put(c);

	return fd;
}

/**
 * DOC: CLONE_INTO_RUNFD
 *
 * Passing ``CLONE_INTO_RUNFD`` in ``struct clone_args.flags`` (with
 * ``size >= CLONE_ARGS_SIZE_VER3``) spawns the child into the run identified
 * by ``struct clone_args.runfd`` once ``"/"`` is mounted in its mount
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
 * When ``current`` is outside the run's user namespace, the child's
 * credentials are copied from ``current`` and installed into the run's
 * user namespace with capabilities recomputed as in ``setns(CLONE_NEWUSER)``,
 * retaining ``current``'s kernel UID, GID, and supplementary groups as mapped
 * there.
 *
 * Other flags are rejected with ``-EINVAL``, including ``CLONE_VM``,
 * ``CLONE_FILES``, ``CLONE_FS``, and ``CLONE_SIGHAND``, so the child never
 * shares mutable task state with the caller. Fails with ``-ENOENT`` while
 * ``"/"`` is not mounted.
 * Whenever the caller's ``exec_state`` originates outside the run's user
 * namespace, the child keeps ``exec_state->user_ns`` in that outer user
 * namespace and disables dumping until ``execve()``; until then,
 * ``ptrace_may_access()`` checks ``CAP_SYS_PTRACE`` against the outer user
 * namespace, preventing processes already running inside the run from
 * tracing the child or accessing ``/proc/<pid>/{exe,mem,fd}``.
 */
static void runfd_abort(struct run *run)
{
	scoped_guard(spinlock, &run->lock) {
		if (run->state == RUNFD_STARTING)
			WRITE_ONCE(run->state, RUNFD_NEW);
	}
	wake_up_all(&run->waitq);
}

static int runfd_check_namespaces(struct run *run)
{
	struct nsproxy *ns = run->ns;

	if (!runfd_may_use_ns(to_ns_common(ns->cgroup_ns)) ||
	    !runfd_may_use_ns(to_ns_common(ns->ipc_ns)) ||
	    !runfd_may_use_ns(to_ns_common(ns->uts_ns)) ||
	    !runfd_may_use_ns(to_ns_common(ns->net_ns)))
		return -EPERM;
#ifdef CONFIG_TIME_NS
	if (!runfd_may_use_ns(to_ns_common(ns->time_ns)))
		return -EPERM;
#endif
	return 0;
}

static int runfd_check_namespace_use(struct run *run)
{
	struct nsproxy *ns = run->ns;
	struct ns_common *namespaces[] = {
		to_ns_common(run->user_ns),
		from_mnt_ns(ns->mnt_ns),
		to_ns_common(ns->pid_ns_for_children),
		to_ns_common(ns->cgroup_ns),
		to_ns_common(ns->ipc_ns),
		to_ns_common(ns->uts_ns),
		to_ns_common(ns->net_ns),
#ifdef CONFIG_TIME_NS
		to_ns_common(ns->time_ns),
#endif
	};
	size_t i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(namespaces); i++) {
		if (is_current_namespace(namespaces[i]))
			continue;

		ret = security_namespace_use(namespaces[i]);
		if (ret)
			return ret;
	}
	return 0;
}

int runfd_prepare_fork(struct kernel_clone_args *args)
{
	struct file *file __free(fput) = fget(args->run_fd);
	struct pid_namespace *pid_ns;
	bool bootstrapping = false;
	struct run *run;
	int ret;

	if (!file)
		return -EBADF;
	if (!runfd_is_file(file))
		return -EINVAL;

	run = file->private_data;
	if (!ns_capable(run->user_ns, CAP_SYS_ADMIN) ||
	    !ns_capable(run->user_ns, CAP_SYS_CHROOT))
		return -EPERM;
	if (current_chrooted() && !ns_capable(current_user_ns(), CAP_SYS_CHROOT))
		return -EPERM;

	pid_ns = run->ns->pid_ns_for_children;
	if (!pidns_is_ancestor(pid_ns, task_active_pid_ns(current)))
		return -EXDEV;

	for (;;) {
		bool wait = false;

		scoped_guard(spinlock, &run->lock) {
			switch (run->state) {
			case RUNFD_NEW:
				if (!pidns_is_adding(pid_ns))
					return -ESRCH;
				if (READ_ONCE(pid_ns->child_reaper))
					return -EBUSY;
				WRITE_ONCE(run->state, RUNFD_STARTING);
				bootstrapping = true;
				break;
			case RUNFD_STARTING:
				wait = true;
				break;
			case RUNFD_RUNNING:
				if (!pidns_is_adding(pid_ns))
					return -ESRCH;
				break;
			case RUNFD_DEAD:
				return -ESRCH;
			}
		}
		if (!wait)
			break;

		ret = wait_event_killable(run->waitq,
					  READ_ONCE(run->state) !=
					  RUNFD_STARTING);
		if (ret)
			return ret;
	}

	ret = runfd_check_namespaces(run);
	if (!ret)
		ret = runfd_check_namespace_use(run);
	if (!ret)
		ret = security_runfd_clone(run);
	if (ret) {
		if (bootstrapping)
			runfd_abort(run);
		return ret;
	}

	args->run_file = no_free_ptr(file);
	args->nsproxy = run->ns;
	args->user_ns = run->user_ns;
	args->run_bootstrapping = bootstrapping;
	return 0;
}

int runfd_finish_fork(struct kernel_clone_args *args,
		      struct task_struct *p)
{
	struct file *file __free(fput) = args->run_file;
	struct run *run = file->private_data;
	struct pid_namespace *pid_ns = run->ns->pid_ns_for_children;
	int ret;

	args->run_file = NULL;
	args->nsproxy = NULL;
	args->user_ns = NULL;
	if (!IS_ERR(p)) {
		if (current->nsproxy->time_ns != run->ns->time_ns)
			timens_commit(p, run->ns->time_ns);
		if (args->run_bootstrapping) {
			scoped_guard(spinlock, &run->lock)
				WRITE_ONCE(run->state, RUNFD_RUNNING);
			wake_up_all(&run->waitq);
		}
		return 0;
	}

	ret = PTR_ERR(p);
	if (args->run_bootstrapping && ret == -EINVAL && !args->set_tid_size &&
	    (READ_ONCE(pid_ns->child_reaper) ||
	     (READ_ONCE(pid_ns->pid_allocated) & ~PIDNS_ADDING)))
		ret = -EBUSY;
	if ((ret == -ENOMEM || ret == -EBUSY) && !pidns_is_adding(pid_ns))
		ret = -ESRCH;
	if (args->run_bootstrapping)
		runfd_abort(run);

	return ret;
}
