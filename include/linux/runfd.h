/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2017-2019 Red Hat, Inc. All Rights Reserved.
 * Copyright (C) 2026 Opinsys Oy
 */

#ifndef _LINUX_RUNFD_H
#define _LINUX_RUNFD_H

#include <linux/errno.h>
#include <linux/types.h>

struct file;
struct kernel_clone_args;
struct nsproxy;
struct pid;
struct pid_namespace;
struct run;
struct siginfo;
struct task_struct;

#ifdef CONFIG_RUNFD
bool runfd_is_file(struct file *file);
struct nsproxy *runfd_get_nsproxy(struct file *file);
const struct nsproxy *runfd_nsproxy(const struct run *run);
unsigned int runfd_flags(const struct run *run);
void runfd_copy(struct pid *pid, struct file *file);
void runfd_exit(struct pid_namespace *pid_ns, struct task_struct *tsk);
int runfd_send_signal(struct file *file, int sig,
		      struct siginfo __user *info, unsigned int flags);
int runfd_prepare_fork(struct kernel_clone_args *args);
int runfd_finish_fork(struct kernel_clone_args *args,
		      struct task_struct *p);
#else
static inline bool runfd_is_file(struct file *file)
{
	return false;
}

static inline struct nsproxy *runfd_get_nsproxy(struct file *file)
{
	return NULL;
}

static inline void runfd_copy(struct pid *pid, struct file *file)
{
}

static inline void runfd_exit(struct pid_namespace *pid_ns,
			      struct task_struct *tsk)
{
}

static inline int runfd_send_signal(struct file *file, int sig,
				    struct siginfo __user *info,
				    unsigned int flags)
{
	return -EBADF;
}

static inline int runfd_prepare_fork(struct kernel_clone_args *args)
{
	return -EINVAL;
}

static inline int runfd_finish_fork(struct kernel_clone_args *args,
				    struct task_struct *p)
{
	return 0;
}
#endif /* CONFIG_RUNFD */

#endif /* _LINUX_RUNFD_H */
