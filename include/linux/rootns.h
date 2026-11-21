/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2017-2019 Red Hat, Inc. All Rights Reserved.
 * Copyright (C) 2026 Opinsys Oy
 */

#ifndef _LINUX_ROOTNS_H
#define _LINUX_ROOTNS_H

#include <linux/refcount.h>
#include <linux/spinlock.h>
#include <linux/wait.h>

struct file;
struct kernel_clone_args;
struct nsproxy;
struct pid;
struct pid_namespace;
struct task_struct;
struct user_namespace;

enum rootns_state {
	ROOTNS_INIT	= 0,
	ROOTNS_FORKING	= 1,
	ROOTNS_RUNNING	= 2,
	ROOTNS_DEAD	= 3,
};

/*
 * The rootns object.
 */
struct rootns {
	refcount_t		usage;
	int			exit_code;	/* The exit code of 'init' */
#ifdef CONFIG_SECURITY
	void			*security;	/* LSM security blob */
#endif
	struct user_namespace	*user_ns;	/* Owning user namespace */
	struct nsproxy		*ns;		/* This rootns's namespaces */
	struct pid		*init_pid;	/* The 'init' task's TGID (pid ref) */
	spinlock_t		lock;		/* Guards rootns lifecycle state */
	wait_queue_head_t	waitq;		/* Someone waiting for init to exit waits here */
	unsigned int		flags;		/* Validated rootns() flags */
	enum rootns_state	state;		/* Root namespace lifecycle state */
};

#ifdef CONFIG_ROOTNS
struct rootns *get_rootns(struct rootns *c);
void put_rootns(struct rootns *c);
bool is_rootns_file(struct file *file);
void copy_rootns(struct task_struct *tsk, struct pid *pid,
		 struct rootns *rootns);
void exit_rootns(struct pid_namespace *pid_ns, struct task_struct *tsk);
int rootns_prepare_fork(struct kernel_clone_args *args);
int rootns_finish_fork(struct kernel_clone_args *args, struct task_struct *p);
#else
static inline struct rootns *get_rootns(struct rootns *c)
{
	return NULL;
}

static inline void put_rootns(struct rootns *c)
{
}

static inline bool is_rootns_file(struct file *file)
{
	return false;
}

static inline void copy_rootns(struct task_struct *tsk, struct pid *pid,
			       struct rootns *rootns)
{
}

static inline void exit_rootns(struct pid_namespace *pid_ns,
			       struct task_struct *tsk)
{
}

static inline int rootns_prepare_fork(struct kernel_clone_args *args)
{
	return -EINVAL;
}

static inline int rootns_finish_fork(struct kernel_clone_args *args,
				     struct task_struct *p)
{
	return 0;
}
#endif /* CONFIG_ROOTNS */

#endif /* _LINUX_ROOTNS_H */
