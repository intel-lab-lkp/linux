/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2017-2019 Red Hat, Inc. All Rights Reserved.
 * Copyright (C) 2026 Opinsys Oy
 */

#ifndef _LINUX_NSEXEC_H
#define _LINUX_NSEXEC_H

#include <linux/refcount.h>
#include <linux/spinlock.h>
#include <linux/uidgid.h>
#include <linux/wait.h>
#include <uapi/linux/nsexec.h>

#define NSEXEC_ALL_FLAGS	NSEXEC_AUTOKILL

struct file;
struct kernel_clone_args;
struct nsproxy;
struct pid;
struct pid_namespace;
struct rusage;
struct siginfo;
struct task_struct;
struct user_namespace;
struct waitid_info;

/**
 * enum nsexec_state - nsexec lifecycle states
 * @NSEXEC_INIT:	Build phase after ``nsexec_open()`` before any
 *			process has entered. ``NSEXEC_SHARE_NSFD`` is
 *			permitted, ID mappings may be configured on the owning
 *			user namespace, and ``"/"`` must be mounted in the
 *			mount namespace before entry.
 * @NSEXEC_FORKING:	Bootstrap phase while the first
 *			``clone3(CLONE_INTO_NSEXEC)`` call creates PID 1.
 *			Concurrent callers wait killably; reverts to
 *			%NSEXEC_INIT if ``copy_process()`` fails, or advances
 *			to %NSEXEC_RUNNING once PID 1 is attached.
 * @NSEXEC_RUNNING:	Live phase while PID 1 is attached. Subsequent
 *			``clone3(CLONE_INTO_NSEXEC)`` calls join the PID
 *			namespace until teardown begins,
 *			``NSEXEC_GET_NSFD(CLONE_NEWPID)`` and
 *			``pidfd_send_signal()`` are enabled, and
 *			``NSEXEC_SHARE_NSFD`` returns ``-EBUSY``.
 * @NSEXEC_DEAD:	Terminal phase entered after PID 1 exits and the PID
 *			namespace has killed and reaped all member processes.
 *			``poll()`` reports ``EPOLLHUP`` and
 *			``waitid(P_NSEXEC, ...)`` reports PID 1's exit status
 *			without consuming it.
 *
 * State transitions advance from %NSEXEC_INIT through %NSEXEC_FORKING and
 * %NSEXEC_RUNNING to %NSEXEC_DEAD, reverting from %NSEXEC_FORKING to
 * %NSEXEC_INIT only if the initial bootstrap fork fails.
 */
enum nsexec_state {
	NSEXEC_INIT	= 0,
	NSEXEC_FORKING	= 1,
	NSEXEC_RUNNING	= 2,
	NSEXEC_DEAD	= 3,
};

struct nsexec {
	refcount_t		usage;
	int			exit_code;
#ifdef CONFIG_SECURITY
	void			*security;
#endif
	struct user_namespace	*user_ns;
	struct nsproxy		*ns;
	struct pid		*init_pid;
	kuid_t			init_uid;
	spinlock_t		lock;		/* Guards nsexec lifecycle state */
	wait_queue_head_t	waitq;
	unsigned int		flags;
	enum nsexec_state	state;
};

#ifdef CONFIG_NSEXEC
void nsexec_put(struct nsexec *c);
bool nsexec_is_file(struct file *file);
void nsexec_copy(struct pid *pid, struct nsexec *nsexec);
void nsexec_exit(struct pid_namespace *pid_ns, struct task_struct *tsk);
long nsexec_waitid(int upid, struct waitid_info *infop, int options,
		    struct rusage *ru);
int nsexec_send_signal(struct file *file, int sig,
			struct siginfo __user *info, unsigned int flags);
int nsexec_prepare_fork(struct kernel_clone_args *args);
int nsexec_finish_fork(struct kernel_clone_args *args,
			struct task_struct *p);
#else
static inline void nsexec_put(struct nsexec *c)
{
}

static inline bool nsexec_is_file(struct file *file)
{
	return false;
}

static inline void nsexec_copy(struct pid *pid, struct nsexec *nsexec)
{
}

static inline void nsexec_exit(struct pid_namespace *pid_ns,
				struct task_struct *tsk)
{
}

static inline long nsexec_waitid(int upid, struct waitid_info *infop,
				  int options, struct rusage *ru)
{
	return -EINVAL;
}

static inline int nsexec_send_signal(struct file *file, int sig,
				      struct siginfo __user *info,
				      unsigned int flags)
{
	return -EBADF;
}

static inline int nsexec_prepare_fork(struct kernel_clone_args *args)
{
	return -EINVAL;
}

static inline int nsexec_finish_fork(struct kernel_clone_args *args,
				      struct task_struct *p)
{
	return 0;
}
#endif /* CONFIG_NSEXEC */

#endif /* _LINUX_NSEXEC_H */
