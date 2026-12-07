/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 *   Copyright (C) 2019 Samsung Electronics Co., Ltd.
 */

#ifndef __VFS_CACHE_H__
#define __VFS_CACHE_H__

#include <linux/file.h>
#include <linux/fs.h>
#include <linux/mutex.h>
#include <linux/refcount.h>
#include <linux/rwsem.h>
#include <linux/spinlock.h>
#include <linux/idr.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include "vfs.h"
#include "mgmt/share_config.h"

/* Windows style file permissions for extended response */
#define	FILE_GENERIC_ALL	0x1F01FF
#define	FILE_GENERIC_READ	0x120089
#define	FILE_GENERIC_WRITE	0x120116
#define	FILE_GENERIC_EXECUTE	0X1200a0

/*
 * Start volatile/persistent file id allocation at 1. A file id of 0 yields an
 * SMB2 FileId of {0, 0}, which clients (e.g. Windows, Samba) treat as a null
 * handle and never close, leaking the open on the server.
 */
#define KSMBD_START_FID		1
#define KSMBD_NO_FID		(INT_MAX)
#define SMB2_NO_FID		(0xFFFFFFFFFFFFFFFFULL)

struct ksmbd_conn;
struct ksmbd_session;
struct ksmbd_file;

struct ksmbd_lock {
	struct file_lock *fl;
	struct hlist_node hlist;
	struct list_head flist;
	struct list_head llist;
	unsigned int flags;
	int cmd;
	int zero_len;
	bool virtual_lock;
	bool vfs_locked;
	bool pending;
	unsigned long long start;
	unsigned long long end;
};

int ksmbd_file_lock_check(struct ksmbd_lock *lock);
void ksmbd_file_lock_add(struct ksmbd_file *fp, struct list_head *locks);
bool ksmbd_file_lock_conflict(struct ksmbd_lock *lock);
int ksmbd_file_lock_reserve(struct ksmbd_file *fp, struct ksmbd_lock *lock);
void ksmbd_file_lock_remove(struct ksmbd_lock *lock);
int ksmbd_file_lock_unlock(struct ksmbd_lock *lock);
extern wait_queue_head_t ksmbd_lock_wait;

struct stream {
	char *name;
	ssize_t size;
	loff_t pos;
};

/*
 * State of a named stream that its handles share, so that a deletion mark
 * holds for all of them (MS-FSA Stream.IsDeleted). Like ksmbd_inode, it is
 * kept per file name. It is on ksmbd_inode.m_streams while it has opens,
 * and after a last close that found it marked, until the removal. It leaves
 * earlier when its xattr is removed otherwise. entry, opens and the mark are
 * protected by m_lock. Once opens is zero, only holders of m_stream_lock can
 * unmark it.
 */
struct ksmbd_stream {
	struct list_head	entry;
	/* Attached handles. The last of them frees the object at its close. */
	refcount_t		refs;
	/* Attached handles whose close has not run yet */
	unsigned int		opens;
	u64			hash_len;
	/* The xattr name, which is stream.name of every attached handle */
	char			*name;
	bool			deleted;
	/* The xattr was removed while the stream had opens */
	bool			removed;
	/* Credentials and path of the handle that marked the stream */
	const struct cred	*del_cred;
	struct path		del_path;
};

struct ksmbd_inode {
	struct rw_semaphore		m_lock;
	atomic_t			m_count;
	atomic_t			op_count;
	/* opinfo count for streams */
	atomic_t			sop_count;
	struct dentry			*m_de;
	unsigned int			m_flags;
	struct hlist_node		m_hash;
	struct list_head		m_fp_list;
	struct list_head		m_op_list;
	/* Named streams with open handles, struct ksmbd_stream */
	struct list_head		m_streams;
	/*
	 * Held by an open of a named stream from its lookup of the xattr until
	 * it is attached, by the removal of a marked stream at close, and by an
	 * overwrite that removes the streams.
	 * Taken after freeze protection when that is needed, so that a freeze
	 * is not waited for with it, and before m_lock and the inode lock of
	 * an xattr operation.
	 */
	struct mutex			m_stream_lock;
	struct oplock_info		*m_opinfo;
	__le32				m_fattr;
};

enum {
	FP_NEW = 0,
	FP_INITED,
	FP_CLOSED
};

/* Owner information for durable handle reconnect */
struct durable_owner {
	unsigned int uid;
	unsigned int gid;
	char *name;
};

#define KSMBD_LOCK_SEQ_ARRAY_SIZE	64

struct ksmbd_lock_sequence {
	bool				valid;
	u8				sequence;
};

struct ksmbd_file {
	struct file			*filp;
	u64				persistent_id;
	u64				volatile_id;
	u64				durable_volatile_id;

	spinlock_t			f_lock;

	struct ksmbd_inode		*f_ci;
	struct ksmbd_inode		*f_parent_ci;
	struct oplock_info __rcu	*f_opinfo;
	struct ksmbd_conn		*conn;
	struct ksmbd_tree_connect	*tcon;
	/* Own a share reference independently of tcon; rebind under f_lock. */
	struct ksmbd_share_config	*share_conf;

	atomic_t			refcount;
	__le32				daccess;
	__le32				saccess;
	__le32				coption;
	__le32				cdoption;
	__le32				create_file_attributes;
	__u64				create_time;
	__u64				change_time;
	__u64				allocation_size;
	__u64				itime;
	__u64				open_mtime;

	bool				is_nt_open;
	bool				attrib_only;
	/* writes data on open, see ksmbd_sharing_daccess() */
	bool				implied_write;
	bool				allocation_size_set;

	char				client_guid[16];
	char				create_guid[16];
	char				app_instance_id[16];

	struct stream			stream;
	struct ksmbd_stream		*f_stream;
	/* Delete-on-close of a named stream, applied when the handle closes */
	bool				stream_del_on_close;
	struct list_head		node;
	struct list_head		blocked_works;
	struct list_head		lock_list;
	/*
	 * FileDispositionInformation set through this stream handle. It
	 * matters only for the durable reconnect. The deletion follows
	 * f_stream.
	 */
	bool				stream_del_pending;

	unsigned int			durable_timeout;
	u64				durable_scavenger_timeout;
	/* CREATE action returned when this durable handle was established. */
	__le32				create_action;

	/* if ls is happening on directory, below is valid*/
	struct ksmbd_readdir_data	readdir_data;
	struct mutex			readdir_lock;
	int				dot_dotdot[2];
	unsigned int			f_state;
	bool				reserve_lease_break;
	bool				is_durable;
	bool				is_persistent;
	bool				is_resilient;
	bool				has_app_instance_id;
	bool				app_instance_version_valid;
	u64				app_instance_version_high;
	u64				app_instance_version_low;
	bool				durable_reconnect_disabled;
	bool				durable_replay_consumed;

	bool                            is_posix_ctxt;
	bool				posix_append;
	struct durable_owner		owner;
	__le16				channel_sequence;
	unsigned int			outstanding_requests;
	unsigned int			outstanding_pre_requests;
	struct ksmbd_lock_sequence	lock_seq[KSMBD_LOCK_SEQ_ARRAY_SIZE];
};

static inline void set_ctx_actor(struct dir_context *ctx,
				 filldir_t actor)
{
	ctx->actor = actor;
}

#define KSMBD_NR_OPEN_DEFAULT BITS_PER_LONG

struct ksmbd_file_table {
	rwlock_t		lock;
	struct idr		*idr;
};

static inline bool has_file_id(u64 id)
{
	return id < KSMBD_NO_FID;
}

static inline bool ksmbd_stream_fd(struct ksmbd_file *fp)
{
	return fp->stream.name != NULL;
}

int ksmbd_init_file_table(struct ksmbd_file_table *ft);
void ksmbd_destroy_file_table(struct ksmbd_session *sess);
int ksmbd_close_fd(struct ksmbd_work *work, u64 id);
void ksmbd_unpublish_reopened_fd(struct ksmbd_work *work,
				 struct ksmbd_file *fp);
struct ksmbd_file *ksmbd_lookup_fd_fast(struct ksmbd_work *work, u64 id);
struct ksmbd_file *ksmbd_lookup_foreign_fd(struct ksmbd_work *work, u64 id);
struct ksmbd_file *ksmbd_lookup_fd_slow(struct ksmbd_work *work, u64 id,
					u64 pid);
int ksmbd_vfs_set_durable_owner(struct ksmbd_file *fp,
				struct ksmbd_user *user);
struct ksmbd_file *ksmbd_file_get(struct ksmbd_file *fp);
void ksmbd_fd_put(struct ksmbd_work *work, struct ksmbd_file *fp);
struct ksmbd_inode *ksmbd_inode_lookup_lock(struct dentry *d);
__le32 ksmbd_inode_fattr(struct dentry *d);
void ksmbd_inode_put(struct ksmbd_inode *ci);
bool ksmbd_close_disconnected_durable_delete_on_close(struct dentry *dentry);
struct ksmbd_file *ksmbd_lookup_global_fd(unsigned long long id);
struct ksmbd_file *ksmbd_lookup_durable_fd(unsigned long long id);
void ksmbd_put_durable_fd(struct ksmbd_file *fp);
int ksmbd_invalidate_durable_fd(unsigned long long id);
bool ksmbd_has_other_active_fd(struct ksmbd_file *fp);
bool ksmbd_has_stream_without_delete_share(struct ksmbd_file *fp);
bool ksmbd_app_instance_id_matches(struct ksmbd_work *work,
				   struct ksmbd_file *fp);
struct ksmbd_file *
ksmbd_lookup_fd_app_instance_id_next(char *app_instance_id, int *cursor);
int ksmbd_close_fd_app_instance_id(struct ksmbd_work *work,
				 struct ksmbd_file *fp, bool *closed);
struct ksmbd_file *ksmbd_lookup_fd_cguid(char *cguid);
bool ksmbd_dir_blocks_rename(struct dentry *dir);
bool ksmbd_has_other_nonposix_open(struct dentry *dentry);
bool ksmbd_has_nonposix_open_child(struct ksmbd_file *old_fp);
unsigned int ksmbd_open_durable_fd(struct ksmbd_file *fp);
struct ksmbd_file *ksmbd_open_fd(struct ksmbd_work *work, struct file *filp);
void ksmbd_launch_ksmbd_durable_scavenger(void);
void ksmbd_stop_durable_scavenger(void);
bool ksmbd_durable_scavenger_active(void);
void ksmbd_close_tree_conn_fds(struct ksmbd_work *work);
void ksmbd_close_session_fds(struct ksmbd_work *work);
void ksmbd_wake_session_blocked_works(struct ksmbd_session *sess);
int ksmbd_close_inode_fds(struct ksmbd_work *work, struct inode *inode);
int ksmbd_init_global_file_table(void);
void ksmbd_free_global_file_table(void);
void ksmbd_schedule_oplock_break_timer(unsigned long timeout);
void ksmbd_set_fd_limit(unsigned long limit);
int ksmbd_update_fstate(struct ksmbd_file_table *ft, struct ksmbd_file *fp,
			unsigned int state);
bool ksmbd_vfs_compare_durable_owner(struct ksmbd_file *fp,
		struct ksmbd_user *user);

/*
 * INODE hash
 */
int __init ksmbd_inode_hash_init(void);
void ksmbd_release_inode_hash(void);

enum KSMBD_INODE_STATUS {
	KSMBD_INODE_STATUS_OK,
	KSMBD_INODE_STATUS_UNKNOWN,
	KSMBD_INODE_STATUS_PENDING_DELETE,
};

int ksmbd_query_inode_status(struct dentry *dentry);
bool ksmbd_inode_file_pending_delete(struct ksmbd_file *fp);
bool ksmbd_inode_pending_delete(struct ksmbd_file *fp);
bool ksmbd_stream_pending_delete(struct ksmbd_file *fp);
int ksmbd_stream_attach(struct ksmbd_file *fp, struct stream *stream,
			bool missing, struct ksmbd_stream *new);
void ksmbd_stream_removed(struct ksmbd_inode *ci, const char *name);
void ksmbd_set_inode_pending_delete(struct ksmbd_file *fp);
void ksmbd_clear_inode_pending_delete(struct ksmbd_file *fp);
void ksmbd_fd_set_delete_on_close(struct ksmbd_file *fp,
				  int file_info);
void ksmbd_fd_set_delete_pending(struct ksmbd_file *fp);
void ksmbd_fd_clear_delete_pending(struct ksmbd_file *fp);
int ksmbd_reopen_durable_fd(struct ksmbd_work *work, struct ksmbd_file *fp);
int ksmbd_rebind_replay_fd(struct ksmbd_work *work, struct ksmbd_file *fp);
int ksmbd_validate_name_reconnect(struct ksmbd_share_config *share,
				  struct ksmbd_file *fp, char *name);
int ksmbd_init_file_cache(void);
void ksmbd_exit_file_cache(void);
#endif /* __VFS_CACHE_H__ */
