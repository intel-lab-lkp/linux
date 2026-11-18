// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2017-2019 Red Hat, Inc. All Rights Reserved.
 */

/**
 * DOC: Overview
 *
 * A root namespace binds a full set of detached namespaces, an initially empty
 * mount namespace, an owning user namespace, and an init process behind a
 * pollable control file descriptor:
 *
 * 1. ``rootns_create()`` allocates a detached ``rootns`` with a fresh user
 *    namespace and dedicated mount (``CLONE_EMPTY_MNTNS``), PID, UTS, IPC,
 *    network, cgroup, and time namespaces, returning its control fd.
 *
 * 2. Userspace configures superblocks via ``FSCONFIG_SET_ROOTNS``, retrieves
 *    the mount namespace fd via ``ioctl(rootnsfd, ROOTNS_GET_NSFD,
 *    CLONE_NEWNS)``, and installs ``"/"`` and relative submounts via
 *    ``MOVE_MOUNT_T_MNTNS``.
 *
 * 3. ``clone3()`` with ``CLONE_INTO_ROOTNS`` spawns processes into the
 *    ``rootns``; the first call commits PID 1 while concurrent bootstrap
 *    callers wait killably.
 *
 * 4. When PID 1 exits, the PID namespace zaps and reaps all remaining tasks,
 *    ``poll()`` reports ``EPOLLHUP``, and ``rootns_wait()`` returns the exit
 *    status and ``rusage``.
 */

#include <linux/poll.h>
#include <linux/wait.h>
#include <uapi/linux/wait.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/anon_inodes.h>
#include <linux/rootns.h>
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
#include <linux/compat.h>
#include <linux/idr.h>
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
	if (c->init_pid)
		put_pid(c->init_pid);
	if (c->user_ns) {
		ns_ref_active_put(c->user_ns);
		put_user_ns(c->user_ns);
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

static long rootns_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct rootns *rootns = file->private_data;

	if (cmd != ROOTNS_GET_NSFD)
		return -ENOIOCTLCMD;

	if (!ns_capable(rootns->user_ns, CAP_SYS_ADMIN))
		return -EPERM;

	if (arg == CLONE_NEWPID) {
		if (!pidns_is_ancestor(rootns->ns->pid_ns_for_children,
				       task_active_pid_ns(current)))
			return -EXDEV;
		if (READ_ONCE(rootns->state) != ROOTNS_RUNNING)
			return -ESRCH;
	}

	return nsproxy_open_namespace(rootns->ns, rootns->user_ns, arg);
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
	.unlocked_ioctl	= rootns_ioctl,
	.compat_ioctl	= rootns_ioctl,
	.release	= rootns_release,
};

/*
 * Returns true if the file is a rootns.
 */
bool is_rootns_file(struct file *file)
{
	return file->f_op == &rootns_fops;
}

void copy_rootns(struct task_struct *tsk, struct pid *pid, struct rootns *c)
{
	if (likely(!c || !is_child_reaper(pid)))
		return;

	scoped_guard(spinlock, &c->lock) {
		if (c->state != ROOTNS_FORKING)
			return;
		ns_of_pid(pid)->rootns = get_rootns(c);
		WRITE_ONCE(c->init_pid, get_pid(pid));
		WRITE_ONCE(c->state, ROOTNS_RUNNING);
	}
	wake_up_all(&c->waitq);
}

void exit_rootns(struct pid_namespace *pid_ns, struct task_struct *tsk)
{
	struct rootns *c = pid_ns->rootns;
	struct task_struct *leader;
	struct rusage rusage;
	int status;

	if (!c)
		return;

	leader = tsk->group_leader;
	status = (tsk->signal->flags & SIGNAL_GROUP_EXIT) ?
		 tsk->signal->group_exit_code : leader->exit_code;
	getrusage(leader, RUSAGE_BOTH, &rusage);

	scoped_guard(spinlock, &c->lock) {
		c->exit_code = status;
		c->rusage = rusage;
		WRITE_ONCE(c->state, ROOTNS_DEAD);
	}

	pid_ns->rootns = NULL;
	wake_up_poll(&c->waitq, EPOLLHUP);
	put_rootns(c);
}

static struct user_namespace *create_rootns_user_ns(void)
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

/*
 * Create a new rootns.
 */
static struct rootns *create_rootns(unsigned int flags)
{
	u64 clone_flags = CLONE_NEWNS | CLONE_EMPTY_MNTNS | CLONE_NEWPID |
			  CLONE_NEWCGROUP | CLONE_NEWUTS | CLONE_NEWIPC |
			  CLONE_NEWNET |
			  (IS_ENABLED(CONFIG_TIME_NS) ? CLONE_NEWTIME : 0);
	struct user_namespace *user_ns;
	struct nsproxy *ns;
	struct rootns *c;
	int ret;

	c = kzalloc_obj(*c, GFP_KERNEL);
	if (!c)
		return ERR_PTR(-ENOMEM);

	init_waitqueue_head(&c->waitq);
	spin_lock_init(&c->lock);
	refcount_set(&c->usage, 1);
	c->flags = flags;

	user_ns = create_rootns_user_ns();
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

	ns = create_new_namespaces(clone_flags, current->nsproxy, user_ns,
				   NULL);
	if (IS_ERR(ns)) {
		ret = PTR_ERR(ns);
		goto err_put;
	}

	timens_activate_nsproxy(ns);
	c->ns = ns;
	nsproxy_ns_active_get(ns);

	return c;

err_put:
	put_rootns(c);
	return ERR_PTR(ret);
}

/**
 * sys_rootns_create - Create a detached root namespace
 * @flags: Combination of &enum rootns_flags values
 *
 * Allocate a detached root namespace owning a fresh user namespace and
 * dedicated empty mount, PID, UTS, IPC, network, cgroup, and time namespaces.
 *
 * Return: Control file descriptor on success, negative error code on failure.
 */
SYSCALL_DEFINE1(rootns_create, unsigned int, flags)
{
	struct rootns *c;
	int fd;

	if (flags & ~ROOTNS_ALL_FLAGS)
		return -EINVAL;
	if (unlikely(!current->nsproxy))
		return -EOPNOTSUPP;

	c = create_rootns(flags);
	if (IS_ERR(c))
		return PTR_ERR(c);

	fd = anon_inode_getfd("rootns", &rootns_fops, c,
			      O_RDWR | (flags & ROOTNS_CLOSE_ON_EXEC ? O_CLOEXEC : 0));
	if (fd < 0)
		put_rootns(c);

	return fd;
}

/*
 * Wait for rootns init to exit and report results for the caller.
 *
 * Returns caller-visible init TGID on success, 0 for WNOHANG when still
 * running, and -ECHILD when init pid is not visible in caller pidns.
 */
static long rootns_wait_common(int rootnsfd, unsigned int options,
			       int *status, struct rusage *ru)
{
	CLASS(fd, f)(rootnsfd);
	struct pid_namespace *pid_ns = task_active_pid_ns(current);
	struct rootns *rootns;
	long ret;

	if (fd_empty(f))
		return -EBADF;
	if (!is_rootns_file(fd_file(f)) || (options & ~WNOHANG))
		return -EINVAL;

	rootns = fd_file(f)->private_data;
	if (!(options & WNOHANG)) {
		ret = wait_event_killable(rootns->waitq,
					  READ_ONCE(rootns->state) == ROOTNS_DEAD);
		if (ret)
			return ret;
	}

	scoped_guard(spinlock, &rootns->lock) {
		if (rootns->state != ROOTNS_DEAD)
			return 0;
		if (!rootns->init_pid)
			return -ECHILD;
		ret = pid_nr_ns(rootns->init_pid, pid_ns);
		if (ret <= 0)
			return -ECHILD;
		if (status)
			*status = rootns->exit_code;
		if (ru)
			*ru = rootns->rusage;
	}

	return ret;
}

/**
 * sys_rootns_wait - Wait for root namespace termination and collect init status
 * @rootnsfd: Root namespace control file descriptor
 * @status: Optional user pointer to receive wait status of init
 * @options: Wait options (0 or %WNOHANG)
 * @ru: Optional user pointer to receive resource usage of init
 *
 * Wait killably (unless %WNOHANG is set in @options) until @rootnsfd reaches
 * %ROOTNS_DEAD, then copy out the recorded exit status and resource usage of
 * the rootns init thread group.
 *
 * Return: Caller-visible init TGID on success, 0 if %WNOHANG is set and the
 * rootns has not terminated, %-ECHILD if init was never started or is not
 * visible in the caller's active PID namespace, or negative error code.
 */
SYSCALL_DEFINE4(rootns_wait, int, rootnsfd, int __user *, status,
		unsigned int, options, struct rusage __user *, ru)
{
	int code;
	long ret;
	struct rusage rusage;

	ret = rootns_wait_common(rootnsfd, options,
				 status ? &code : NULL,
				 ru ? &rusage : NULL);
	if (ret <= 0)
		return ret;

	if (status && put_user(code, status))
		return -EFAULT;
	if (ru && copy_to_user(ru, &rusage, sizeof(rusage)))
		return -EFAULT;
	return ret;
}

#ifdef CONFIG_COMPAT
COMPAT_SYSCALL_DEFINE4(rootns_wait, int, rootnsfd,
		       compat_int_t __user *, status,
		       unsigned int, options,
		       struct compat_rusage __user *, ru)
{
	int code;
	long ret;
	struct rusage rusage;

	ret = rootns_wait_common(rootnsfd, options,
				 status ? &code : NULL,
				 ru ? &rusage : NULL);
	if (ret <= 0)
		return ret;

	if (status && put_user(code, status))
		return -EFAULT;
	if (ru && put_compat_rusage(&rusage, ru))
		return -EFAULT;
	return ret;
}
#endif

static int rootns_kill_members(struct rootns *rootns, int sig)
{
	struct pid_namespace *pid_ns = rootns->ns->pid_ns_for_children;
	bool any_success = false;
	bool any_other = false;
	bool any_perm = false;
	int other_err = 0;
	struct pid *pid;
	int nr;

	if (!pidns_is_ancestor(pid_ns, task_active_pid_ns(current)))
		return -EXDEV;
	if (READ_ONCE(rootns->state) != ROOTNS_RUNNING)
		return -ESRCH;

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

/**
 * sys_rootns_kill - Send a signal to all thread groups in a root namespace
 * @rootnsfd: Root namespace control file descriptor
 * @sig: Signal number to deliver (or 0 for permission check)
 *
 * Walk the target root namespace's PID namespace IDR under ``tasklist_lock``
 * and deliver @sig once to each member thread group.
 *
 * Return: 0 if at least one thread group was signaled, %-EXDEV if the caller's
 * active PID namespace is not an ancestor, %-ESRCH if the rootns is not
 * running or has no members, or negative error code on failure.
 */
SYSCALL_DEFINE2(rootns_kill, int, rootnsfd, int, sig)
{
	CLASS(fd, f)(rootnsfd);

	if (fd_empty(f))
		return -EBADF;
	if (!is_rootns_file(fd_file(f)) || !valid_signal(sig))
		return -EINVAL;

	return rootns_kill_members(fd_file(f)->private_data, sig);
}

/**
 * DOC: CLONE_INTO_ROOTNS
 *
 * Passing ``CLONE_INTO_ROOTNS`` in ``struct clone_args.flags`` (with
 * ``size >= CLONE_ARGS_SIZE_VER3``) spawns the child process into the root
 * namespace identified by ``struct clone_args.rootns``.
 *
 * Once ``"/"`` is mounted in the root namespace's mount namespace, the first
 * caller transitions the ``rootns`` from ``ROOTNS_INIT`` through
 * ``ROOTNS_FORKING`` to ``ROOTNS_RUNNING`` as PID 1 of its PID namespace
 * while concurrent bootstrap callers wait killably. Subsequent callers join
 * the running PID namespace until teardown begins.
 *
 * The caller must hold ``CAP_SYS_ADMIN`` in the target user namespace and run
 * in an ancestor active PID namespace. The child inherits the caller's
 * credentials and switches to the target user namespace.
 *
 * ``CLONE_INTO_ROOTNS`` may be combined with the following ``CLONE_*`` flags:
 *
 * - ``CLONE_VFORK``
 * - ``CLONE_VM`` (requires ``CLONE_VFORK``)
 * - ``CLONE_PIDFD``
 * - ``CLONE_PIDFD_AUTOKILL``
 * - ``CLONE_AUTOREAP``
 * - ``CLONE_CLEAR_SIGHAND``
 * - ``CLONE_INTO_CGROUP``
 * - ``CLONE_NNP``
 *
 * Returns ``-EBADF`` if ``rootns`` is not an open file descriptor, ``-EINVAL``
 * for unsupported flags, invalid argument size, or non-``rootns`` file
 * descriptors, ``-ENOENT`` before ``"/"`` is installed, ``-EXDEV`` if the
 * caller's active PID namespace is not an ancestor, ``-EPERM`` without
 * ``CAP_SYS_ADMIN`` in the target user namespace, ``-EBUSY`` if the PID
 * namespace already has an external init process, and ``-ESRCH`` once teardown
 * has started.
 */
int rootns_prepare_fork(struct kernel_clone_args *args)
{
	struct file *file __free(fput) = fget(args->rootns_fd);
	struct path root __free(path_put) = {};
	struct pid_namespace *pid_ns;
	bool bootstrapping = false;
	struct rootns *rootns;
	int ret;

	if (!file)
		return -EBADF;
	if (!is_rootns_file(file))
		return -EINVAL;

	rootns = file->private_data;
	if (!ns_capable(rootns->user_ns, CAP_SYS_ADMIN))
		return -EPERM;

	pid_ns = rootns->ns->pid_ns_for_children;
	if (!pidns_is_ancestor(pid_ns, task_active_pid_ns(current)))
		return -EXDEV;

	ret = mnt_ns_get_root(rootns->ns->mnt_ns, &root);
	if (ret)
		return ret;

	for (;;) {
		bool wait = false;

		scoped_guard(spinlock, &rootns->lock) {
			switch (rootns->state) {
			case ROOTNS_INIT:
				if (READ_ONCE(pid_ns->child_reaper))
					return -EBUSY;
				if (!(READ_ONCE(pid_ns->pid_allocated) & PIDNS_ADDING))
					return -ESRCH;
				WRITE_ONCE(rootns->state, ROOTNS_FORKING);
				bootstrapping = true;
				break;
			case ROOTNS_FORKING:
				wait = true;
				break;
			case ROOTNS_RUNNING:
				if (!(READ_ONCE(pid_ns->pid_allocated) & PIDNS_ADDING))
					return -ESRCH;
				break;
			case ROOTNS_DEAD:
				return -ESRCH;
			}
		}
		if (!wait)
			break;

		ret = wait_event_killable(rootns->waitq,
					  READ_ONCE(rootns->state) != ROOTNS_FORKING);
		if (ret)
			return ret;
	}

	args->rootns_file = no_free_ptr(file);
	args->rootns = rootns;
	args->rootns_bootstrapping = bootstrapping;
	return 0;
}

int rootns_finish_fork(struct kernel_clone_args *args, struct task_struct *p)
{
	struct file *file __free(fput) = args->rootns_file;
	struct rootns *rootns = args->rootns;
	struct pid_namespace *pid_ns = rootns->ns->pid_ns_for_children;
	int ret;

	args->rootns_file = NULL;
	args->rootns = NULL;
	if (!IS_ERR(p))
		return 0;

	ret = PTR_ERR(p);
	if (args->rootns_bootstrapping) {
		scoped_guard(spinlock, &rootns->lock) {
			if (rootns->state == ROOTNS_FORKING)
				WRITE_ONCE(rootns->state, ROOTNS_INIT);
		}
		wake_up_all(&rootns->waitq);
	} else if (ret == -ENOMEM &&
		   !(READ_ONCE(pid_ns->pid_allocated) & PIDNS_ADDING)) {
		return -ESRCH;
	}

	return ret;
}
