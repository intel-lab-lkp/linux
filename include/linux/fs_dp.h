/* SPDX-License-Identifier: GPL-2.0 */
/*
 * BPF struct_ops for file data placement policies.
 *
 * Copyright (C) 2025 Western Digital Corporation or its affiliates.
 */
#ifndef _LINUX_FS_DP_H
#define _LINUX_FS_DP_H

#include <linux/fs.h>

#define FS_DP_OPS_NAME_MAX	16

struct bpf_prog;
struct file;
struct file_kattr;

/* Result a data placement policy returns from its file_open() callback. */
struct fs_dp_file_open_res {
	enum rw_hint i_write_hint;
};

/*
 * A data placement policy, implemented as a BPF struct_ops. @name identifies
 * a registered policy for fs_dp_ops_get().
 *
 * file_open() is called when a regular file is opened for writing
 * (FMODE_WRITE), from the filesystem's ->open().
 *
 * @file is the file being opened.
 * @parent_ino is the inode number of the parent directory.
 * @fa carries the file's attributes (project ID, xflags, ...) and may be NULL
 * if the filesystem does not provide them.
 */
struct fs_dp_ops {
	char name[FS_DP_OPS_NAME_MAX];
	int (*file_open)(const struct file *file, unsigned long parent_ino,
			 const struct file_kattr *fa,
			 struct fs_dp_file_open_res *res);
};

#ifdef CONFIG_FS_DP_BPF
struct fs_dp_ops *fs_dp_ops_get(const char *name);
void fs_dp_ops_put(struct fs_dp_ops *ops);
bool bpf_prog_is_fs_dp_ops(const struct bpf_prog *prog);
#else
static inline struct fs_dp_ops *fs_dp_ops_get(const char *name)
{
	return NULL;
}
static inline void fs_dp_ops_put(struct fs_dp_ops *ops) { }
static inline bool bpf_prog_is_fs_dp_ops(const struct bpf_prog *prog)
{
	return false;
}
#endif

#endif /* _LINUX_FS_DP_H */
