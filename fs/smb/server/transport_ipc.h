/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 *   Copyright (C) 2018 Samsung Electronics Co., Ltd.
 */

#ifndef __KSMBD_TRANSPORT_IPC_H__
#define __KSMBD_TRANSPORT_IPC_H__

#include <linux/jiffies.h>
#include <linux/percpu-rwsem.h>
#include <linux/wait.h>

#define KSMBD_IPC_MAX_PAYLOAD	4096
/* One deadline covers all IPC round trips belonging to an SMB quota request. */
#define KSMBD_QUOTA_TIMEOUT		(30 * HZ)
#define KSMBD_QUOTA_PROBE_TIMEOUT	(2 * HZ)

extern struct percpu_rw_semaphore ksmbd_ipc_daemon_lock;

struct ksmbd_login_response *
ksmbd_ipc_login_request(const char *account);
struct ksmbd_login_response_ext *
ksmbd_ipc_login_request_ext(const char *account);

struct ksmbd_session;
struct ksmbd_session_rpc;
struct ksmbd_share_config;
struct ksmbd_tree_connect;
struct sockaddr;
struct path;
struct ksmbd_work;
struct ksmbd_quota_entry;
struct ksmbd_quota_request;
struct ksmbd_quota_response;

struct ksmbd_quota_request *
ksmbd_ipc_quota_alloc(struct ksmbd_work *work, const struct path *path);
int ksmbd_ipc_quota_request(struct ksmbd_work *work,
			    struct ksmbd_quota_request *req,
			    struct ksmbd_quota_response *resp,
			    unsigned long deadline);
int ksmbd_ipc_quota_batch(struct ksmbd_work *work,
			  struct ksmbd_quota_request *req,
			  struct ksmbd_quota_entry *entries,
			  unsigned int count, unsigned long deadline);
int ksmbd_ipc_quota_probe(struct ksmbd_work *work);

struct ksmbd_tree_connect_response *
ksmbd_ipc_tree_connect_request(struct ksmbd_session *sess,
			       struct ksmbd_share_config *share,
			       struct ksmbd_tree_connect *tree_conn,
			       struct sockaddr *peer_addr);
int ksmbd_ipc_tree_disconnect_request(unsigned long long session_id,
				      unsigned long long connect_id);
int ksmbd_ipc_logout_request(const char *account, int flags);
struct ksmbd_share_config_response *
ksmbd_ipc_share_config_request(const char *name);
struct ksmbd_spnego_authen_response *
ksmbd_ipc_spnego_authen_request(const char *spnego_blob, int blob_len);
int ksmbd_ipc_id_alloc(void);
void ksmbd_rpc_id_free(int handle);
struct ksmbd_rpc_command *ksmbd_rpc_open(struct ksmbd_session_rpc *entry);
struct ksmbd_rpc_command *ksmbd_rpc_close(struct ksmbd_session_rpc *entry);
struct ksmbd_rpc_command *ksmbd_rpc_write(struct ksmbd_session *sess,
					  struct ksmbd_session_rpc *entry,
					  void *payload, size_t payload_sz);
struct ksmbd_rpc_command *ksmbd_rpc_read(struct ksmbd_session *sess,
					 struct ksmbd_session_rpc *entry);
struct ksmbd_rpc_command *ksmbd_rpc_ioctl(struct ksmbd_session *sess,
					  struct ksmbd_session_rpc *entry,
					  void *payload, size_t payload_sz);
void ksmbd_ipc_release(void);
void ksmbd_ipc_soft_reset(void);
bool ksmbd_ipc_daemon_connected(void);
int ksmbd_ipc_init(void);
#endif /* __KSMBD_TRANSPORT_IPC_H__ */
