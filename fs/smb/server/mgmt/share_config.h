/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 *   Copyright (C) 2018 Samsung Electronics Co., Ltd.
 */

#ifndef __SHARE_CONFIG_MANAGEMENT_H__
#define __SHARE_CONFIG_MANAGEMENT_H__

#include <linux/workqueue.h>
#include <linux/hashtable.h>
#include <linux/mutex.h>
#include <linux/path.h>
#include <linux/seqlock.h>
#include <linux/unicode.h>
#include <linux/wait.h>

struct ksmbd_work;

struct ksmbd_share_config {
	char			*name;
	char			*path;
	char			*real_path;

	unsigned int		path_sz;
	unsigned int		real_path_sz;
	unsigned int		flags;
	struct list_head	veto_list;

	struct path		vfs_path;

	struct mutex		quota_probe_lock;
	wait_queue_head_t	quota_probe_wait;
	unsigned long		quota_probe_expires;
	seqcount_mutex_t	quota_probe_seq;
	u64			quota_probe_generation;
	u64			quota_probe_session_id;
	int			quota_probe_tree_id;
	int			quota_probe_status;
	bool			quota_probe_inflight;

	atomic_t		refcount;
#ifdef CONFIG_PROC_FS
	atomic_t		tree_connections;
#endif
	struct hlist_node	hlist;
	unsigned short		create_mask;
	unsigned short		directory_mask;
	unsigned short		force_create_mode;
	unsigned short		force_directory_mode;
	unsigned short		force_uid;
	unsigned short		force_gid;
};

#define KSMBD_SHARE_INVALID_UID	((__u16)-1)
#define KSMBD_SHARE_INVALID_GID	((__u16)-1)

static inline umode_t
share_config_create_mode(struct ksmbd_share_config *share,
			 umode_t posix_mode)
{
	umode_t mode = posix_mode & share->create_mask;

	return mode | share->force_create_mode;
}

static inline umode_t
share_config_directory_mode(struct ksmbd_share_config *share,
			    umode_t posix_mode)
{
	umode_t mode = posix_mode & share->directory_mask;

	return mode | share->force_directory_mode;
}

static inline int test_share_config_flag(struct ksmbd_share_config *share,
					 int flag)
{
	return share->flags & flag;
}

#ifdef CONFIG_PROC_FS
static inline void ksmbd_share_tree_conn_init(struct ksmbd_share_config *share)
{
	atomic_set(&share->tree_connections, 0);
}

static inline void ksmbd_share_tree_conn_inc(struct ksmbd_share_config *share)
{
	atomic_inc(&share->tree_connections);
}

static inline void ksmbd_share_tree_conn_dec(struct ksmbd_share_config *share)
{
	atomic_dec(&share->tree_connections);
}
#else
static inline void ksmbd_share_tree_conn_init(struct ksmbd_share_config *share) {}
static inline void ksmbd_share_tree_conn_inc(struct ksmbd_share_config *share) {}
static inline void ksmbd_share_tree_conn_dec(struct ksmbd_share_config *share) {}
#endif

void ksmbd_share_config_del(struct ksmbd_share_config *share);
void __ksmbd_share_config_put(struct ksmbd_share_config *share);

static inline void ksmbd_share_config_put(struct ksmbd_share_config *share)
{
	if (!atomic_dec_and_test(&share->refcount))
		return;
	__ksmbd_share_config_put(share);
}

struct ksmbd_share_config *ksmbd_share_config_get(struct ksmbd_work *work,
						  const char *name);
bool ksmbd_share_veto_filename(struct ksmbd_share_config *share,
			       const char *filename);
bool ksmbd_share_veto_filename_len(struct ksmbd_share_config *share,
				   const char *name, size_t len);
int create_proc_shares(void);
#endif /* __SHARE_CONFIG_MANAGEMENT_H__ */
