// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *   Copyright (C) 2018 Samsung Electronics Co., Ltd.
 */

#include <linux/jhash.h>
#include <linux/slab.h>
#include <linux/rwsem.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/hashtable.h>
#include <net/net_namespace.h>
#include <net/genetlink.h>
#include <linux/socket.h>
#include <linux/workqueue.h>
#include <linux/overflow.h>
#include <linux/statfs.h>
#include <linux/kdev_t.h>
#include <linux/fs.h>
#include <linux/fs_struct.h>

#include "vfs_cache.h"
#include "transport_ipc.h"
#include "server.h"
#include "smb_common.h"
#include "ksmbd_work.h"

#include "mgmt/user_config.h"
#include "mgmt/share_config.h"
#include "mgmt/user_session.h"
#include "mgmt/tree_connect.h"
#include "mgmt/ksmbd_ida.h"
#include "connection.h"
#include "transport_tcp.h"
#include "transport_rdma.h"

#define IPC_WAIT_TIMEOUT	(2 * HZ)
#define QUOTA_PROBE_CACHE_TIMEOUT	(5 * HZ)
#define QUOTA_PROBE_RETRY_TIMEOUT	HZ

#define IPC_MSG_HASH_BITS	3
static DEFINE_HASHTABLE(ipc_msg_table, IPC_MSG_HASH_BITS);
static DECLARE_RWSEM(ipc_msg_table_lock);
static DEFINE_MUTEX(startup_lock);
/* Only daemon replacement and reset need to wait for IPC readers. */
struct percpu_rw_semaphore ksmbd_ipc_daemon_lock;

static DEFINE_IDA(ipc_ida);

static unsigned int ksmbd_tools_pid;
static unsigned int ksmbd_tools_features;
static atomic64_t quota_generation = ATOMIC64_INIT(0);
static atomic64_t quota_cookie __cacheline_aligned_in_smp = ATOMIC64_INIT(0);

static bool ipc_has_features(unsigned int features)
{
	/* ipc_msg_send() checks again under the daemon lock. */
	return (READ_ONCE(ksmbd_tools_features) & features) == features;
}

static void ipc_set_daemon(unsigned int pid, unsigned int features)
{
	static u64 generation;

	guard(percpu_write)(&ksmbd_ipc_daemon_lock);
	ksmbd_tools_pid = pid;
	WRITE_ONCE(ksmbd_tools_features, features);
	/* Publish zero when no daemon can answer quota probes. */
	if (features & KSMBD_IPC_FEATURE_QUOTA)
		atomic64_set(&quota_generation, ++generation);
	else
		atomic64_set(&quota_generation, 0);
}

static bool ksmbd_ipc_validate_version(struct genl_info *m)
{
	if (m->genlhdr->version != KSMBD_GENL_VERSION) {
		pr_err("%s. ksmbd: %d, kernel module: %d. %s.\n",
		       "Daemon and kernel module version mismatch",
		       m->genlhdr->version,
		       KSMBD_GENL_VERSION,
		       "User-space ksmbd should terminate");
		return false;
	}
	return true;
}

struct ksmbd_ipc_msg {
	unsigned int		type;
	unsigned int		sz;
	unsigned char		payload[] __counted_by(sz);
};

struct ipc_msg_table_entry {
	unsigned int		handle;
	unsigned int		type;
	u64			quota_cookie;
	unsigned int		quota_max_entries;
	wait_queue_head_t	wait;
	struct hlist_node	ipc_table_hlist;

	void			*response;
	unsigned int		msg_sz;
};

static void ipc_timer_heartbeat(struct work_struct *work);
static DECLARE_DELAYED_WORK(ipc_timer_work, ipc_timer_heartbeat);

static int handle_startup_event(struct sk_buff *skb, struct genl_info *info);
static int handle_unsupported_event(struct sk_buff *skb, struct genl_info *info);
static int handle_generic_event(struct sk_buff *skb, struct genl_info *info);
static int ksmbd_ipc_heartbeat_request(void);

static const struct nla_policy ksmbd_nl_policy[KSMBD_EVENT_MAX + 1] = {
	[KSMBD_EVENT_UNSPEC] = {
		.len = 0,
	},
	[KSMBD_EVENT_HEARTBEAT_REQUEST] = {
		.len = sizeof(struct ksmbd_heartbeat),
	},
	[KSMBD_EVENT_STARTING_UP] = {
		.len = sizeof(struct ksmbd_startup_request),
	},
	[KSMBD_EVENT_SHUTTING_DOWN] = {
		.len = sizeof(struct ksmbd_shutdown_request),
	},
	[KSMBD_EVENT_LOGIN_REQUEST] = {
		.len = sizeof(struct ksmbd_login_request),
	},
	[KSMBD_EVENT_LOGIN_RESPONSE] = {
		.len = sizeof(struct ksmbd_login_response),
	},
	[KSMBD_EVENT_SHARE_CONFIG_REQUEST] = {
		.len = sizeof(struct ksmbd_share_config_request),
	},
	[KSMBD_EVENT_SHARE_CONFIG_RESPONSE] = {
		.len = sizeof(struct ksmbd_share_config_response),
	},
	[KSMBD_EVENT_TREE_CONNECT_REQUEST] = {
		.len = sizeof(struct ksmbd_tree_connect_request),
	},
	[KSMBD_EVENT_TREE_CONNECT_RESPONSE] = {
		.len = sizeof(struct ksmbd_tree_connect_response),
	},
	[KSMBD_EVENT_TREE_DISCONNECT_REQUEST] = {
		.len = sizeof(struct ksmbd_tree_disconnect_request),
	},
	[KSMBD_EVENT_LOGOUT_REQUEST] = {
		.len = sizeof(struct ksmbd_logout_request),
	},
	[KSMBD_EVENT_RPC_REQUEST] = {
	},
	[KSMBD_EVENT_RPC_RESPONSE] = {
	},
	[KSMBD_EVENT_SPNEGO_AUTHEN_REQUEST] = {
	},
	[KSMBD_EVENT_SPNEGO_AUTHEN_RESPONSE] = {
	},
	[KSMBD_EVENT_LOGIN_REQUEST_EXT] = {
		.len = sizeof(struct ksmbd_login_request),
	},
	[KSMBD_EVENT_LOGIN_RESPONSE_EXT] = {
		.len = sizeof(struct ksmbd_login_response_ext),
	},
	[KSMBD_EVENT_QUOTA_REQUEST] =
		NLA_POLICY_MIN_LEN(sizeof(struct ksmbd_quota_request)),
	[KSMBD_EVENT_QUOTA_RESPONSE] =
		NLA_POLICY_MIN_LEN(sizeof(struct ksmbd_quota_response)),
};

static struct genl_ops ksmbd_genl_ops[] = {
	{
		.cmd	= KSMBD_EVENT_UNSPEC,
		.doit	= handle_unsupported_event,
	},
	{
		.cmd	= KSMBD_EVENT_HEARTBEAT_REQUEST,
		.doit	= handle_unsupported_event,
	},
	{
		.cmd	= KSMBD_EVENT_STARTING_UP,
		.doit	= handle_startup_event,
	},
	{
		.cmd	= KSMBD_EVENT_SHUTTING_DOWN,
		.doit	= handle_unsupported_event,
	},
	{
		.cmd	= KSMBD_EVENT_LOGIN_REQUEST,
		.doit	= handle_unsupported_event,
	},
	{
		.cmd	= KSMBD_EVENT_LOGIN_RESPONSE,
		.doit	= handle_generic_event,
	},
	{
		.cmd	= KSMBD_EVENT_SHARE_CONFIG_REQUEST,
		.doit	= handle_unsupported_event,
	},
	{
		.cmd	= KSMBD_EVENT_SHARE_CONFIG_RESPONSE,
		.doit	= handle_generic_event,
	},
	{
		.cmd	= KSMBD_EVENT_TREE_CONNECT_REQUEST,
		.doit	= handle_unsupported_event,
	},
	{
		.cmd	= KSMBD_EVENT_TREE_CONNECT_RESPONSE,
		.doit	= handle_generic_event,
	},
	{
		.cmd	= KSMBD_EVENT_TREE_DISCONNECT_REQUEST,
		.doit	= handle_unsupported_event,
	},
	{
		.cmd	= KSMBD_EVENT_LOGOUT_REQUEST,
		.doit	= handle_unsupported_event,
	},
	{
		.cmd	= KSMBD_EVENT_RPC_REQUEST,
		.doit	= handle_unsupported_event,
	},
	{
		.cmd	= KSMBD_EVENT_RPC_RESPONSE,
		.doit	= handle_generic_event,
	},
	{
		.cmd	= KSMBD_EVENT_SPNEGO_AUTHEN_REQUEST,
		.doit	= handle_unsupported_event,
	},
	{
		.cmd	= KSMBD_EVENT_SPNEGO_AUTHEN_RESPONSE,
		.doit	= handle_generic_event,
	},
	{
		.cmd	= KSMBD_EVENT_LOGIN_REQUEST_EXT,
		.doit	= handle_unsupported_event,
	},
	{
		.cmd	= KSMBD_EVENT_LOGIN_RESPONSE_EXT,
		.doit	= handle_generic_event,
	},
	{
		.cmd	= KSMBD_EVENT_QUOTA_REQUEST,
		.doit	= handle_unsupported_event,
	},
	{
		.cmd	= KSMBD_EVENT_QUOTA_RESPONSE,
		.doit	= handle_generic_event,
	},
};

static struct genl_family ksmbd_genl_family = {
	.name		= KSMBD_GENL_NAME,
	.version	= KSMBD_GENL_VERSION,
	.hdrsize	= 0,
	.maxattr	= KSMBD_EVENT_MAX,
	.netnsok	= true,
	.module		= THIS_MODULE,
	.ops		= ksmbd_genl_ops,
	.n_ops		= ARRAY_SIZE(ksmbd_genl_ops),
	.resv_start_op	= KSMBD_EVENT_LOGIN_RESPONSE_EXT + 1,
};

static void ksmbd_nl_init_fixup(void)
{
	int i;

	/* Keep the legacy IPC ABI. Validate new commands strictly. */
	for (i = 0; i < ARRAY_SIZE(ksmbd_genl_ops); i++) {
		if (ksmbd_genl_ops[i].cmd >= ksmbd_genl_family.resv_start_op)
			continue;
		ksmbd_genl_ops[i].validate = GENL_DONT_VALIDATE_STRICT |
						GENL_DONT_VALIDATE_DUMP;
	}

	ksmbd_genl_family.policy = ksmbd_nl_policy;
}

static int rpc_context_flags(struct ksmbd_session *sess)
{
	if (user_guest(sess->user))
		return KSMBD_RPC_RESTRICTED_CONTEXT;
	return 0;
}

static void ipc_update_last_active(void)
{
	if (server_conf.ipc_timeout)
		server_conf.ipc_last_active = jiffies;
}

static struct ksmbd_ipc_msg *ipc_msg_alloc(size_t sz)
{
	struct ksmbd_ipc_msg *msg;

	msg = kvzalloc_flex(*msg, payload, sz, KSMBD_DEFAULT_GFP);
	if (msg)
		msg->sz = sz;
	return msg;
}

static void ipc_msg_free(struct ksmbd_ipc_msg *msg)
{
	kvfree(msg);
}

static void ipc_msg_handle_free(int handle)
{
	if (handle >= 0)
		ksmbd_release_id(&ipc_ida, handle);
}

static int handle_response(int type, void *payload, size_t sz)
{
	unsigned int handle;
	struct ipc_msg_table_entry *entry;
	int ret = 0;

	/* Prevent 4-byte read beyond declared payload size */
	if (sz < sizeof(unsigned int))
		return -EINVAL;

	handle = *(unsigned int *)payload;

	ipc_update_last_active();
	down_write(&ipc_msg_table_lock);
	hash_for_each_possible(ipc_msg_table, entry, ipc_table_hlist, handle) {
		if (handle != entry->handle)
			continue;

		/*
		 * Response message type value should be equal to
		 * request message type + 1.
		 */
		if (entry->type + 1 != type) {
			pr_err("Waiting for IPC type %d, got %d. Ignore.\n",
			       entry->type + 1, type);
			continue;
		}

		if (entry->type == KSMBD_EVENT_QUOTA_REQUEST) {
			struct ksmbd_quota_response resp;

			if (sz < sizeof(resp)) {
				ret = -EINVAL;
				break;
			}
			memcpy(&resp, payload, sizeof(resp));
			/* Old daemons may leave the reserved count word nonzero. */
			if (!entry->quota_max_entries)
				resp.count = 0;
			if (resp.cookie != entry->quota_cookie ||
			    resp.count > entry->quota_max_entries ||
			    (resp.status && resp.count) ||
			    sz != struct_size(&resp, entries, resp.count)) {
				ret = -EINVAL;
				break;
			}
		}
		if (entry->response) {
			ret = -EALREADY;
			break;
		}

		entry->response = kvzalloc(sz, KSMBD_DEFAULT_GFP);
		if (!entry->response) {
			ret = -ENOMEM;
			break;
		}

		memcpy(entry->response, payload, sz);
		entry->msg_sz = sz;
		wake_up_interruptible(&entry->wait);
		ret = 0;
		break;
	}
	up_write(&ipc_msg_table_lock);

	return ret;
}

static int ipc_server_config_on_startup(struct ksmbd_startup_request *req)
{
	int ret;

	if (!memchr(req->min_prot, '\0', sizeof(req->min_prot)) ||
	    !memchr(req->max_prot, '\0', sizeof(req->max_prot)) ||
	    !memchr(req->netbios_name, '\0', sizeof(req->netbios_name)) ||
	    !memchr(req->work_group, '\0', sizeof(req->work_group)) ||
	    !memchr(req->server_string, '\0', sizeof(req->server_string)))
		return -EINVAL;

	if (req->request_wq_mode != KSMBD_WQ_PERCPU &&
	    req->request_wq_mode != KSMBD_WQ_UNBOUND)
		return -EINVAL;

	ksmbd_set_fd_limit(req->file_max);
	server_conf.flags = req->flags;
	server_conf.signing = req->signing;
	server_conf.tcp_port = req->tcp_port;
	server_conf.ipc_timeout = req->ipc_timeout * HZ;
	if (check_mul_overflow(req->deadtime, SMB_ECHO_INTERVAL,
					&server_conf.deadtime)) {
		ret = -EINVAL;
		goto out;
	}
	server_conf.share_fake_fscaps = req->share_fake_fscaps;

	/* AAPL model string for Finder icon */
	if (req->aapl_model[0])
		strscpy(server_conf.aapl_model, req->aapl_model,
			sizeof(server_conf.aapl_model));
	else
		strscpy(server_conf.aapl_model, "Xserve",
			sizeof(server_conf.aapl_model));

	ksmbd_init_domain(req->sub_auth);

	if (req->smb2_max_read)
		init_smb2_max_read_size(req->smb2_max_read);
	if (req->smb2_max_write)
		init_smb2_max_write_size(req->smb2_max_write);
	if (req->smb2_max_trans)
		init_smb2_max_trans_size(req->smb2_max_trans);
	if (req->smb2_max_credits) {
		init_smb2_max_credits(req->smb2_max_credits);
		server_conf.max_inflight_req =
			req->smb2_max_credits;
	}
	if (req->smbd_max_io_size)
		init_smbd_max_io_size(req->smbd_max_io_size);

	if (req->max_connections)
		server_conf.max_connections = req->max_connections;

	if (req->max_ip_connections)
		server_conf.max_ip_connections = req->max_ip_connections;

	if (req->max_sessions_per_connection)
		server_conf.max_sessions_per_connection =
			req->max_sessions_per_connection;
	else
		server_conf.max_sessions_per_connection =
			KSMBD_DEFAULT_MAX_SESSIONS_PER_CONNECTION;

	ret = ksmbd_set_netbios_name(req->netbios_name);
	ret |= ksmbd_set_server_string(req->server_string);
	ret |= ksmbd_set_work_group(req->work_group);
	server_conf.bind_interfaces_only = req->bind_interfaces_only;
	ret |= ksmbd_tcp_set_interfaces(KSMBD_STARTUP_CONFIG_INTERFACES(req),
					req->ifc_list_sz);
out:
	if (ret) {
		pr_err("Server configuration error: %s %s %s\n",
		       req->netbios_name, req->server_string,
		       req->work_group);
		return ret;
	}

	if (req->min_prot[0]) {
		ret = ksmbd_lookup_protocol_idx(req->min_prot);
		if (ret >= 0)
			server_conf.min_protocol = ret;
	}
	if (req->max_prot[0]) {
		ret = ksmbd_lookup_protocol_idx(req->max_prot);
		if (ret >= 0)
			server_conf.max_protocol = ret;
	}

	WRITE_ONCE(server_conf.request_wq_mode, req->request_wq_mode);
	if (server_conf.ipc_timeout)
		schedule_delayed_work(&ipc_timer_work, server_conf.ipc_timeout);
	return 0;
}

static int handle_startup_event(struct sk_buff *skb, struct genl_info *info)
{
	struct ksmbd_startup_request *req;
	bool init_server = false;
	int ret = 0;

#ifdef CONFIG_SMB_SERVER_CHECK_CAP_NET_ADMIN
	if (!netlink_capable(skb, CAP_NET_ADMIN))
		return -EPERM;
#endif

	if (!ksmbd_ipc_validate_version(info))
		return -EINVAL;

	if (!info->attrs[KSMBD_EVENT_STARTING_UP])
		return -EINVAL;
	req = nla_data(info->attrs[KSMBD_EVENT_STARTING_UP]);

	mutex_lock(&startup_lock);
	if (!ksmbd_server_configurable()) {
		mutex_unlock(&startup_lock);
		pr_err("Server reset is in progress, can't start daemon\n");
		return -EINVAL;
	}

	if (ksmbd_tools_pid) {
		if (ksmbd_ipc_heartbeat_request() == 0) {
			ret = -EINVAL;
			goto out;
		}

		pr_err("Reconnect to a new user space daemon\n");
	} else {
		ret = ipc_server_config_on_startup(req);
		if (ret)
			goto out;
		init_server = true;
	}

	ipc_set_daemon(info->snd_portid, req->ipc_features);
	ipc_update_last_active();
	if (init_server)
		server_queue_ctrl_init_work();

out:
	mutex_unlock(&startup_lock);
	return ret;
}

static int handle_unsupported_event(struct sk_buff *skb, struct genl_info *info)
{
	pr_err("Unknown IPC event: %d, ignore.\n", info->genlhdr->cmd);
	return -EINVAL;
}

static int handle_generic_event(struct sk_buff *skb, struct genl_info *info)
{
	void *payload;
	int sz;
	int type = info->genlhdr->cmd;

#ifdef CONFIG_SMB_SERVER_CHECK_CAP_NET_ADMIN
	if (!netlink_capable(skb, CAP_NET_ADMIN))
		return -EPERM;
#endif

	if (type > KSMBD_EVENT_MAX) {
		WARN_ON(1);
		return -EINVAL;
	}

	if (!ksmbd_ipc_validate_version(info))
		return -EINVAL;

	if (!info->attrs[type])
		return -EINVAL;

	payload = nla_data(info->attrs[info->genlhdr->cmd]);
	sz = nla_len(info->attrs[info->genlhdr->cmd]);
	if (type == KSMBD_EVENT_QUOTA_RESPONSE) {
		if (!net_eq(genl_info_net(info), &init_net))
			return -EPERM;
		guard(percpu_read)(&ksmbd_ipc_daemon_lock);
		if (info->snd_portid != ksmbd_tools_pid)
			return -EPERM;
		return handle_response(type, payload, sz);
	}
	return handle_response(type, payload, sz);
}

static unsigned int quota_features(unsigned int command)
{
	switch (command) {
	case KSMBD_QUOTA_GET_STATE:
		return KSMBD_IPC_FEATURE_QUOTA | KSMBD_IPC_FEATURE_QUOTA_STATE;
	case KSMBD_QUOTA_GET_BATCH:
	case KSMBD_QUOTA_GET_NEXT_BATCH:
	case KSMBD_QUOTA_SET_BATCH:
		return KSMBD_IPC_FEATURE_QUOTA | KSMBD_IPC_FEATURE_QUOTA_BATCH;
	default:
		return KSMBD_IPC_FEATURE_QUOTA;
	}
}

static int ipc_msg_send(struct ksmbd_ipc_msg *msg)
{
	struct genlmsghdr *nlh;
	struct sk_buff *skb;
	int ret = -EINVAL;

	skb = genlmsg_new(nla_total_size(msg->sz), KSMBD_DEFAULT_GFP);
	if (!skb)
		return -ENOMEM;

	nlh = genlmsg_put(skb, 0, 0, &ksmbd_genl_family, 0, msg->type);
	if (!nlh)
		goto out;

	ret = nla_put(skb, msg->type, msg->sz, msg->payload);
	if (ret) {
		genlmsg_cancel(skb, nlh);
		goto out;
	}

	genlmsg_end(skb, nlh);
	percpu_down_read(&ksmbd_ipc_daemon_lock);
	if (!ksmbd_tools_pid) {
		ret = msg->type == KSMBD_EVENT_QUOTA_REQUEST ? -EOPNOTSUPP : -EINVAL;
		goto out_unlock;
	}
	if (msg->type == KSMBD_EVENT_QUOTA_REQUEST) {
		struct ksmbd_quota_request *req = (void *)msg->payload;
		unsigned int features = quota_features(req->command);

		if (!ipc_has_features(features)) {
			ret = -EOPNOTSUPP;
			goto out_unlock;
		}
	}
	ret = genlmsg_unicast(&init_net, skb, ksmbd_tools_pid);
	percpu_up_read(&ksmbd_ipc_daemon_lock);
	if (!ret)
		ipc_update_last_active();
	return ret;

out_unlock:
	percpu_up_read(&ksmbd_ipc_daemon_lock);
out:
	nlmsg_free(skb);
	return ret;
}

static int ipc_validate_msg(struct ipc_msg_table_entry *entry)
{
	unsigned int msg_sz = entry->msg_sz;

	switch (entry->type) {
	case KSMBD_EVENT_RPC_REQUEST:
	{
		struct ksmbd_rpc_command *resp = entry->response;

		if (entry->msg_sz < sizeof(struct ksmbd_rpc_command))
			return -EINVAL;

		if (check_add_overflow(sizeof(struct ksmbd_rpc_command),
				       resp->payload_sz, &msg_sz))
			return -EINVAL;
		break;
	}
	case KSMBD_EVENT_SPNEGO_AUTHEN_REQUEST:
	{
		struct ksmbd_spnego_authen_response *resp = entry->response;

		if (entry->msg_sz < sizeof(struct ksmbd_spnego_authen_response))
			return -EINVAL;

		msg_sz = sizeof(struct ksmbd_spnego_authen_response) +
				resp->session_key_len + resp->spnego_blob_len;
		break;
	}
	case KSMBD_EVENT_SHARE_CONFIG_REQUEST:
	{
		struct ksmbd_share_config_response *resp = entry->response;

		if (entry->msg_sz < sizeof(struct ksmbd_share_config_response))
			return -EINVAL;

		/*
		 * ksmbd-tools releases before 3.5.2 leave payload_sz zero.
		 * Derive it from the size of the message actually received so
		 * the checks below bound the payload for those releases too.
		 */
		if (!resp->payload_sz)
			resp->payload_sz = entry->msg_sz -
				sizeof(struct ksmbd_share_config_response);

		if (strnlen(resp->share_name, sizeof(resp->share_name)) ==
		    sizeof(resp->share_name))
			return -EINVAL;

		/*
		 * Pipe shares carry no veto list, but ksmbd-tools before 3.5.3
		 * copy a global "veto files" setting into the IPC$ response.
		 */
		if (!(resp->flags & KSMBD_SHARE_FLAG_PIPE) &&
		    resp->veto_list_sz > resp->payload_sz)
			return -EINVAL;

		if (resp->flags != KSMBD_SHARE_FLAG_INVALID &&
		    !(resp->flags & KSMBD_SHARE_FLAG_PIPE) &&
		    resp->payload_sz <= resp->veto_list_sz)
			return -EINVAL;

		if (check_add_overflow(sizeof(struct ksmbd_share_config_response),
				       resp->payload_sz, &msg_sz))
			return -EINVAL;
		break;
	}
	case KSMBD_EVENT_LOGIN_REQUEST_EXT:
	{
		struct ksmbd_login_response_ext *resp = entry->response;

		if (entry->msg_sz < sizeof(struct ksmbd_login_response_ext))
			return -EINVAL;

		if (resp->ngroups) {
			if (resp->ngroups < 0 ||
			    resp->ngroups > NGROUPS_MAX) {
				pr_err("ngroups(%d) from login response exceeds max groups(%d)\n",
				       resp->ngroups, NGROUPS_MAX);
				return -EINVAL;
			}
			msg_sz = sizeof(struct ksmbd_login_response_ext) +
					resp->ngroups * sizeof(gid_t);
		}
	}
	}

	return entry->msg_sz != msg_sz ? -EINVAL : 0;
}

static long ipc_wait_response(struct ipc_msg_table_entry *entry,
			      struct ksmbd_work *work,
			      unsigned long deadline)
{
	DECLARE_WAITQUEUE(cancel, current);
	unsigned long now;
	long ret;
	int status;

	/* Listen for disconnect and CANCEL without making the SMB request async. */
	if (work) {
		add_wait_queue(&work->conn->ipc_wait_q, &cancel);
		ksmbd_work_start_ipc_wait(work);
	}
	now = jiffies;
	ret = wait_event_interruptible_timeout(entry->wait,
			(status = ksmbd_work_status(work)) || READ_ONCE(entry->response),
			time_before(now, deadline) ? deadline - now : 0);
	if (work) {
		WRITE_ONCE(work->ipc_waiting, false);
		remove_wait_queue(&work->conn->ipc_wait_q, &cancel);
	}
	return status ?: ret;
}

static void *ipc_msg_send_request_timeout(struct ksmbd_ipc_msg *msg,
					  unsigned int handle,
					  struct ksmbd_work *work,
					  unsigned long deadline, int *error)
{
	struct ipc_msg_table_entry entry = {};
	int ret;

	if ((int)handle < 0) {
		*error = -EINVAL;
		return NULL;
	}
	ret = ksmbd_work_status(work);
	/* Distinguish an exhausted budget from a timeout waiting for mountd. */
	if (!ret && time_after_eq(jiffies, deadline))
		ret = -ETIME;
	if (ret) {
		*error = ret;
		return NULL;
	}

	entry.type = msg->type;
	if (entry.type == KSMBD_EVENT_QUOTA_REQUEST) {
		const struct ksmbd_quota_request *req = (const void *)msg->payload;

		entry.quota_cookie = req->cookie;
		if (req->command == KSMBD_QUOTA_GET_BATCH ||
		    req->command == KSMBD_QUOTA_GET_NEXT_BATCH)
			entry.quota_max_entries = req->count;
	}
	init_waitqueue_head(&entry.wait);

	down_write(&ipc_msg_table_lock);
	entry.handle = handle;
	hash_add(ipc_msg_table, &entry.ipc_table_hlist, entry.handle);
	up_write(&ipc_msg_table_lock);

	ret = ksmbd_work_status(work);
	if (!ret)
		ret = time_after_eq(jiffies, deadline) ? -ETIME :
			ipc_msg_send(msg);
	if (ret) {
		down_write(&ipc_msg_table_lock);
		goto out_free;
	}

	ret = ipc_wait_response(&entry, work, deadline);
	down_write(&ipc_msg_table_lock);
	if (ret >= 0)
		ret = entry.response ? ipc_validate_msg(&entry) : -ETIMEDOUT;
out_free:
	if (ret < 0) {
		kvfree(entry.response);
		entry.response = NULL;
	}
	hash_del(&entry.ipc_table_hlist);
	up_write(&ipc_msg_table_lock);
	*error = ret;
	return entry.response;
}

static void *ipc_msg_send_request(struct ksmbd_ipc_msg *msg, unsigned int handle)
{
	int error;

	return ipc_msg_send_request_timeout(msg, handle, NULL,
					    jiffies + IPC_WAIT_TIMEOUT, &error);
}

struct ksmbd_quota_request *
ksmbd_ipc_quota_alloc(struct ksmbd_work *work, const struct path *target)
{
	struct ksmbd_quota_request *req;
	struct kstatfs fsstat;
	struct kstat stat;
	char *buf, *path;
	size_t path_len;
	int ret;

	/* The daemon's quota IDs do not account for mount idmapping. */
	if (is_idmapped_mnt(target->mnt))
		return ERR_PTR(-EOPNOTSUPP);
	if (!ipc_has_features(KSMBD_IPC_FEATURE_QUOTA))
		return ERR_PTR(-EOPNOTSUPP);
	ret = vfs_getattr(target, &stat, STATX_BASIC_STATS,
			  AT_STATX_SYNC_AS_STAT);
	if (ret)
		return ERR_PTR(ret);
	ret = vfs_statfs(target, &fsstat);
	if (ret)
		return ERR_PTR(ret);
	buf = kmalloc(KSMBD_QUOTA_MAX_PATH, KSMBD_DEFAULT_GFP);
	if (!buf)
		return ERR_PTR(-ENOMEM);
	scoped_with_init_fs()
		path = d_path(target, buf, KSMBD_QUOTA_MAX_PATH);
	if (IS_ERR(path)) {
		req = ERR_CAST(path);
		goto out;
	}
	path_len = strlen(path) + 1;
	req = kzalloc(sizeof(*req) + path_len, KSMBD_DEFAULT_GFP);
	if (!req) {
		req = ERR_PTR(-ENOMEM);
		goto out;
	}
	req->session_id = work->sess->id;
	req->connect_id = work->tcon->id;
	req->ino = stat.ino;
	req->dev_major = MAJOR(stat.dev);
	req->dev_minor = MINOR(stat.dev);
	req->fsid[0] = fsstat.f_fsid.val[0];
	req->fsid[1] = fsstat.f_fsid.val[1];
	req->path_len = path_len;
	memcpy(req->path, path, path_len);
out:
	kfree(buf);
	return req;
}

static bool quota_response_valid(const struct ksmbd_quota_request *req,
				 const struct ksmbd_quota_response *resp)
{
	if (resp->status > 0 || resp->status < -MAX_ERRNO)
		return false;
	if (resp->status)
		return true;
	if (resp->used > S64_MAX || resp->threshold < -1 || resp->limit < -1)
		return false;
	if (req->command == KSMBD_QUOTA_GET_STATE &&
	    (resp->flags & ~KSMBD_QUOTA_STATE_MASK ||
	     (resp->flags & (KSMBD_QUOTA_STATE_TRACK |
			     KSMBD_QUOTA_STATE_ENFORCE)) ==
			    (KSMBD_QUOTA_STATE_TRACK |
			     KSMBD_QUOTA_STATE_ENFORCE)))
		return false;
	if (req->command == KSMBD_QUOTA_GET_NEXT)
		return resp->uid >= req->uid && resp->uid != U32_MAX;
	if (req->command == KSMBD_QUOTA_GET_NEXT_BATCH)
		return true; /* quota_batch_result() checks each UID against the cursor. */
	return resp->uid == req->uid;
}

/* handle_response() has checked the cookie, count and exact payload length. */
static int quota_batch_result(const struct ksmbd_quota_request *req,
			      const struct ksmbd_quota_response *resp,
			      struct ksmbd_quota_entry *entries)
{
	u32 next = req->uid;
	unsigned int i;

	if (req->command == KSMBD_QUOTA_SET_BATCH)
		return resp->count ? -EIO : 0;
	if (req->command == KSMBD_QUOTA_GET_BATCH && resp->count != req->count)
		return -EIO;
	for (i = 0; i < resp->count; i++) {
		const struct ksmbd_quota_entry *entry = &resp->entries[i];

		if (req->command == KSMBD_QUOTA_GET_BATCH) {
			if (entry->uid != entries[i].uid)
				return -EIO;
			if (entry->status == -ENOENT)
				continue;
		} else {
			if (entry->uid < next || entry->uid == U32_MAX)
				return -EIO;
			next = entry->uid + 1;
		}
		if (entry->status || entry->used > S64_MAX ||
		    entry->threshold < -1 || entry->limit < -1)
			return -EIO;
	}
	memcpy(entries, resp->entries, resp->count * sizeof(*entries));
	return resp->count;
}

static int ipc_quota_send(struct ksmbd_work *work, struct ksmbd_quota_request *req,
			  struct ksmbd_quota_response *resp,
			  struct ksmbd_quota_entry *entries, unsigned long deadline)
{
	struct ksmbd_quota_response *reply;
	struct ksmbd_ipc_msg *msg;
	size_t len = sizeof(*req) + req->path_len;
	size_t offset = 0;
	int handle, ret;

	ret = ksmbd_work_status(work);
	if (ret)
		return ret;
	if (time_after_eq(jiffies, deadline))
		return -ETIME;
	if (!ipc_has_features(quota_features(req->command)))
		return -EOPNOTSUPP;
	handle = ksmbd_ipc_id_alloc();
	if (handle < 0)
		return handle;
	if (req->command == KSMBD_QUOTA_GET_BATCH ||
	    req->command == KSMBD_QUOTA_SET_BATCH) {
		offset = ALIGN(len, 8);
		len = offset + req->count * sizeof(*entries);
	}
	msg = ipc_msg_alloc(len);
	if (!msg) {
		ret = -ENOMEM;
		goto out_handle;
	}
	req->handle = handle;
	req->cookie = atomic64_inc_return(&quota_cookie);
	msg->type = KSMBD_EVENT_QUOTA_REQUEST;
	memcpy(msg->payload, req, sizeof(*req) + req->path_len);
	if (offset)
		memcpy(msg->payload + offset, entries, len - offset);
	reply = ipc_msg_send_request_timeout(msg, handle, work, deadline, &ret);
	if (reply) {
		if (!quota_response_valid(req, reply))
			ret = -EIO;
		else if (reply->status)
			ret = reply->status;
		else if (entries)
			ret = quota_batch_result(req, reply, entries);
		else
			*resp = *reply;
		kvfree(reply);
	}
	ipc_msg_free(msg);
out_handle:
	ipc_msg_handle_free(handle);
	return ret;
}

int ksmbd_ipc_quota_request(struct ksmbd_work *work,
			    struct ksmbd_quota_request *req,
			    struct ksmbd_quota_response *resp,
			    unsigned long deadline)
{
	return ipc_quota_send(work, req, resp, NULL, deadline);
}

/* Return the number of results for reads, zero for updates, or an error. */
int ksmbd_ipc_quota_batch(struct ksmbd_work *work,
			  struct ksmbd_quota_request *req,
			  struct ksmbd_quota_entry *entries,
			  unsigned int count, unsigned long deadline)
{
	unsigned int i;
	int ret;

	if (!count || count > KSMBD_QUOTA_MAX_ENTRIES)
		return -EINVAL;
	if (count > 1 && ipc_has_features(KSMBD_IPC_FEATURE_QUOTA_BATCH)) {
		switch (req->command) {
		case KSMBD_QUOTA_GET:
			req->command = KSMBD_QUOTA_GET_BATCH;
			break;
		case KSMBD_QUOTA_GET_NEXT:
			req->command = KSMBD_QUOTA_GET_NEXT_BATCH;
			break;
		case KSMBD_QUOTA_SET:
			req->command = KSMBD_QUOTA_SET_BATCH;
			break;
		default:
			return -EINVAL;
		}
		req->count = count;
		return ipc_quota_send(work, req, NULL, entries, deadline);
	}

	/* Older daemons use one request per UID with the same SMB deadline. */
	for (i = 0; i < count; i++) {
		struct ksmbd_quota_response resp;
		struct ksmbd_quota_entry *entry = &entries[i];

		if (req->command != KSMBD_QUOTA_GET_NEXT)
			req->uid = entry->uid;
		else if (req->uid == U32_MAX)
			break;
		if (req->command == KSMBD_QUOTA_SET) {
			req->threshold = entry->threshold;
			req->limit = entry->limit;
		}
		ret = ksmbd_ipc_quota_request(work, req, &resp, deadline);
		if (ret == -ENOENT && req->command == KSMBD_QUOTA_GET_NEXT)
			break;
		if (ret == -ENOENT && req->command == KSMBD_QUOTA_GET) {
			entry->status = -ENOENT;
			continue;
		}
		if (ret)
			return ret;
		if (req->command == KSMBD_QUOTA_SET)
			continue;
		entry->uid = resp.uid;
		entry->used = resp.used;
		entry->threshold = resp.threshold;
		entry->limit = resp.limit;
		if (req->command == KSMBD_QUOTA_GET_NEXT)
			req->uid = resp.uid + 1;
	}
	return req->command == KSMBD_QUOTA_SET ? 0 : i;
}

static int ipc_wait_quota_probe(struct ksmbd_share_config *share,
				struct ksmbd_work *work,
				unsigned int seq, unsigned long deadline)
{
	DECLARE_WAITQUEUE(wait, current);
	unsigned long now;
	long ret;
	int status;

	/* Wake one successor for a retry, but all waiters for a cached result. */
	add_wait_queue_exclusive(&share->quota_probe_wait, &wait);
	ksmbd_work_start_ipc_wait(work);
	now = jiffies;
	ret = wait_event_interruptible_timeout(work->conn->ipc_wait_q,
					       (status = ksmbd_work_status(work)) ||
					       read_seqcount_retry(&share->quota_probe_seq, seq),
					       time_before(now, deadline) ? deadline - now : 0);
	WRITE_ONCE(work->ipc_waiting, false);
	remove_wait_queue(&share->quota_probe_wait, &wait);
	if (status)
		return status;
	if (ret < 0)
		return ret;
	return ret ? 0 : -ETIMEDOUT;
}

/* Keep per-request and local resource failures out of the retry cache. */
static bool quota_probe_error_cacheable(int err)
{
	switch (err) {
	case -ECANCELED:
	case -ESHUTDOWN:
	case -EINTR:
	case -ERESTARTSYS:
	case -ETIME:	/* Deadline expired before sending. */
	case -ENOMEM:
	case -ENOSPC:	/* No free IPC handle. */
		return false;
	default:
		return true;
	}
}

int ksmbd_ipc_quota_probe(struct ksmbd_work *work)
{
	struct ksmbd_share_config *share = work->tcon->share_conf;
	struct ksmbd_quota_request *req;
	struct ksmbd_quota_response resp;
	unsigned long deadline = jiffies + KSMBD_QUOTA_PROBE_TIMEOUT;
	unsigned long cache_timeout = 0;
	unsigned int seq;
	u64 generation;
	bool same_connection, waited = false;
	int ret;

	if (is_idmapped_mnt(share->vfs_path.mnt))
		return -EOPNOTSUPP;

	for (;;) {
		ret = ksmbd_work_status(work);
		if (ret)
			goto out_wait;
		generation = atomic64_read(&quota_generation);
		if (!generation) {
			ret = -EOPNOTSUPP;
			goto out_wait;
		}

		/* Most filesystem attribute queries only read the cached result. */
		seq = read_seqcount_begin(&share->quota_probe_seq);
		if (share->quota_probe_generation == generation &&
		    time_before(jiffies, share->quota_probe_expires)) {
			ret = share->quota_probe_status;
			same_connection = share->quota_probe_session_id == work->sess->id &&
					  share->quota_probe_tree_id == work->tcon->id;
			if (read_seqcount_retry(&share->quota_probe_seq, seq))
				continue;
			/* A missing mountd session must not affect another session. */
			if (ret != -EACCES && ret != -EPERM)
				return ret;
			if (same_connection)
				return ret;
		}

		mutex_lock(&share->quota_probe_lock);
		if (read_seqcount_retry(&share->quota_probe_seq, seq)) {
			mutex_unlock(&share->quota_probe_lock);
			continue;
		}
		if (!share->quota_probe_inflight) {
			if (time_after_eq(jiffies, deadline)) {
				mutex_unlock(&share->quota_probe_lock);
				ret = -ETIMEDOUT;
				goto out_wait;
			}
			share->quota_probe_inflight = true;
			mutex_unlock(&share->quota_probe_lock);
			break;
		}
		mutex_unlock(&share->quota_probe_lock);
		waited = true;
		ret = ipc_wait_quota_probe(share, work, seq, deadline);
		if (ret)
			goto out_wait;
	}

	req = ksmbd_ipc_quota_alloc(work, &share->vfs_path);
	if (IS_ERR(req)) {
		ret = PTR_ERR(req);
		/* All probes resolve the same share root in userspace_init_fs. */
		if (ret == -ENAMETOOLONG)
			cache_timeout = QUOTA_PROBE_RETRY_TIMEOUT;
	} else {
		req->command = KSMBD_QUOTA_PROBE;
		ret = ksmbd_ipc_quota_request(work, req, &resp, deadline);
		kfree(req);
		/* A waiter may have sent its probe with little time left. */
		if (!ret || ret == -EOPNOTSUPP || ret == -ENOSYS ||
		    ret == -ESRCH || (ret == -ETIMEDOUT && !waited))
			cache_timeout = QUOTA_PROBE_CACHE_TIMEOUT;
		else if (quota_probe_error_cacheable(ret))
			cache_timeout = QUOTA_PROBE_RETRY_TIMEOUT;
	}
	mutex_lock(&share->quota_probe_lock);
	if (generation != atomic64_read(&quota_generation))
		cache_timeout = 0;
	write_seqcount_begin(&share->quota_probe_seq);
	if (cache_timeout) {
		share->quota_probe_status = ret;
		share->quota_probe_generation = generation;
		share->quota_probe_session_id = work->sess->id;
		share->quota_probe_tree_id = work->tcon->id;
		share->quota_probe_expires = jiffies + cache_timeout;
	}
	write_seqcount_end(&share->quota_probe_seq);
	share->quota_probe_inflight = false;
	mutex_unlock(&share->quota_probe_lock);
	if (cache_timeout)
		wake_up_all(&share->quota_probe_wait);
	else
		wake_up_interruptible(&share->quota_probe_wait);
	return ret;

out_wait:
	/* A cancelled or expired waiter may have consumed the only wakeup. */
	if (waited)
		wake_up_interruptible(&share->quota_probe_wait);
	return ret;
}

static int ksmbd_ipc_heartbeat_request(void)
{
	struct ksmbd_ipc_msg *msg;
	int ret;

	msg = ipc_msg_alloc(sizeof(struct ksmbd_heartbeat));
	if (!msg)
		return -EINVAL;

	msg->type = KSMBD_EVENT_HEARTBEAT_REQUEST;
	ret = ipc_msg_send(msg);
	ipc_msg_free(msg);
	return ret;
}

struct ksmbd_login_response *ksmbd_ipc_login_request(const char *account)
{
	struct ksmbd_ipc_msg *msg;
	struct ksmbd_login_request *req;
	struct ksmbd_login_response *resp;

	if (strlen(account) >= KSMBD_REQ_MAX_ACCOUNT_NAME_SZ)
		return NULL;

	msg = ipc_msg_alloc(sizeof(struct ksmbd_login_request));
	if (!msg)
		return NULL;

	msg->type = KSMBD_EVENT_LOGIN_REQUEST;
	req = (struct ksmbd_login_request *)msg->payload;
	req->handle = ksmbd_acquire_id(&ipc_ida);
	strscpy(req->account, account, KSMBD_REQ_MAX_ACCOUNT_NAME_SZ);

	resp = ipc_msg_send_request(msg, req->handle);
	ipc_msg_handle_free(req->handle);
	ipc_msg_free(msg);
	return resp;
}

struct ksmbd_login_response_ext *ksmbd_ipc_login_request_ext(const char *account)
{
	struct ksmbd_ipc_msg *msg;
	struct ksmbd_login_request *req;
	struct ksmbd_login_response_ext *resp;

	if (strlen(account) >= KSMBD_REQ_MAX_ACCOUNT_NAME_SZ)
		return NULL;

	msg = ipc_msg_alloc(sizeof(struct ksmbd_login_request));
	if (!msg)
		return NULL;

	msg->type = KSMBD_EVENT_LOGIN_REQUEST_EXT;
	req = (struct ksmbd_login_request *)msg->payload;
	req->handle = ksmbd_acquire_id(&ipc_ida);
	strscpy(req->account, account, KSMBD_REQ_MAX_ACCOUNT_NAME_SZ);
	resp = ipc_msg_send_request(msg, req->handle);
	ipc_msg_handle_free(req->handle);
	ipc_msg_free(msg);
	return resp;
}

struct ksmbd_spnego_authen_response *
ksmbd_ipc_spnego_authen_request(const char *spnego_blob, int blob_len)
{
	struct ksmbd_ipc_msg *msg;
	struct ksmbd_spnego_authen_request *req;
	struct ksmbd_spnego_authen_response *resp;

	if (blob_len > KSMBD_IPC_MAX_PAYLOAD)
		return NULL;

	msg = ipc_msg_alloc(sizeof(struct ksmbd_spnego_authen_request) +
			blob_len);
	if (!msg)
		return NULL;

	msg->type = KSMBD_EVENT_SPNEGO_AUTHEN_REQUEST;
	req = (struct ksmbd_spnego_authen_request *)msg->payload;
	req->handle = ksmbd_acquire_id(&ipc_ida);
	req->spnego_blob_len = blob_len;
	memcpy(req->spnego_blob, spnego_blob, blob_len);

	resp = ipc_msg_send_request(msg, req->handle);
	ipc_msg_handle_free(req->handle);
	ipc_msg_free(msg);
	return resp;
}

struct ksmbd_tree_connect_response *
ksmbd_ipc_tree_connect_request(struct ksmbd_session *sess,
			       struct ksmbd_share_config *share,
			       struct ksmbd_tree_connect *tree_conn,
			       struct sockaddr *peer_addr)
{
	struct ksmbd_ipc_msg *msg;
	struct ksmbd_tree_connect_request *req;
	struct ksmbd_tree_connect_response *resp;

	if (strlen(user_name(sess->user)) >= KSMBD_REQ_MAX_ACCOUNT_NAME_SZ)
		return NULL;

	if (strlen(share->name) >= KSMBD_REQ_MAX_SHARE_NAME)
		return NULL;

	msg = ipc_msg_alloc(sizeof(struct ksmbd_tree_connect_request));
	if (!msg)
		return NULL;

	msg->type = KSMBD_EVENT_TREE_CONNECT_REQUEST;
	req = (struct ksmbd_tree_connect_request *)msg->payload;

	req->handle = ksmbd_acquire_id(&ipc_ida);
	req->account_flags = sess->user->flags;
	req->session_id = sess->id;
	req->connect_id = tree_conn->id;
	strscpy(req->account, user_name(sess->user), KSMBD_REQ_MAX_ACCOUNT_NAME_SZ);
	strscpy(req->share, share->name, KSMBD_REQ_MAX_SHARE_NAME);
	snprintf(req->peer_addr, sizeof(req->peer_addr), "%pIS", peer_addr);

	if (peer_addr->sa_family == AF_INET6)
		req->flags |= KSMBD_TREE_CONN_FLAG_REQUEST_IPV6;
	if (test_session_flag(sess, CIFDS_SESSION_FLAG_SMB2))
		req->flags |= KSMBD_TREE_CONN_FLAG_REQUEST_SMB2;

	resp = ipc_msg_send_request(msg, req->handle);
	ipc_msg_handle_free(req->handle);
	ipc_msg_free(msg);
	return resp;
}

int ksmbd_ipc_tree_disconnect_request(unsigned long long session_id,
				      unsigned long long connect_id)
{
	struct ksmbd_ipc_msg *msg;
	struct ksmbd_tree_disconnect_request *req;
	int ret;

	msg = ipc_msg_alloc(sizeof(struct ksmbd_tree_disconnect_request));
	if (!msg)
		return -ENOMEM;

	msg->type = KSMBD_EVENT_TREE_DISCONNECT_REQUEST;
	req = (struct ksmbd_tree_disconnect_request *)msg->payload;
	req->session_id = session_id;
	req->connect_id = connect_id;

	ret = ipc_msg_send(msg);
	ipc_msg_free(msg);
	return ret;
}

int ksmbd_ipc_logout_request(const char *account, int flags)
{
	struct ksmbd_ipc_msg *msg;
	struct ksmbd_logout_request *req;
	int ret;

	if (strlen(account) >= KSMBD_REQ_MAX_ACCOUNT_NAME_SZ)
		return -EINVAL;

	msg = ipc_msg_alloc(sizeof(struct ksmbd_logout_request));
	if (!msg)
		return -ENOMEM;

	msg->type = KSMBD_EVENT_LOGOUT_REQUEST;
	req = (struct ksmbd_logout_request *)msg->payload;
	req->account_flags = flags;
	strscpy(req->account, account, KSMBD_REQ_MAX_ACCOUNT_NAME_SZ);

	ret = ipc_msg_send(msg);
	ipc_msg_free(msg);
	return ret;
}

struct ksmbd_share_config_response *
ksmbd_ipc_share_config_request(const char *name)
{
	struct ksmbd_ipc_msg *msg;
	struct ksmbd_share_config_request *req;
	struct ksmbd_share_config_response *resp;

	if (strlen(name) >= KSMBD_REQ_MAX_SHARE_NAME)
		return NULL;

	msg = ipc_msg_alloc(sizeof(struct ksmbd_share_config_request));
	if (!msg)
		return NULL;

	msg->type = KSMBD_EVENT_SHARE_CONFIG_REQUEST;
	req = (struct ksmbd_share_config_request *)msg->payload;
	req->handle = ksmbd_acquire_id(&ipc_ida);
	strscpy(req->share_name, name, KSMBD_REQ_MAX_SHARE_NAME);

	resp = ipc_msg_send_request(msg, req->handle);
	ipc_msg_handle_free(req->handle);
	ipc_msg_free(msg);
	return resp;
}

struct ksmbd_rpc_command *ksmbd_rpc_open(struct ksmbd_session_rpc *entry)
{
	struct ksmbd_ipc_msg *msg;
	struct ksmbd_rpc_command *req;
	struct ksmbd_rpc_command *resp;

	msg = ipc_msg_alloc(sizeof(struct ksmbd_rpc_command));
	if (!msg)
		return NULL;

	msg->type = KSMBD_EVENT_RPC_REQUEST;
	req = (struct ksmbd_rpc_command *)msg->payload;
	req->handle = entry->id;
	req->flags = entry->method;
	req->flags |= KSMBD_RPC_OPEN_METHOD;
	req->payload_sz = 0;

	resp = ipc_msg_send_request(msg, req->handle);
	ipc_msg_free(msg);
	return resp;
}

struct ksmbd_rpc_command *ksmbd_rpc_close(struct ksmbd_session_rpc *entry)
{
	struct ksmbd_ipc_msg *msg;
	struct ksmbd_rpc_command *req;
	struct ksmbd_rpc_command *resp;

	msg = ipc_msg_alloc(sizeof(struct ksmbd_rpc_command));
	if (!msg)
		return NULL;

	msg->type = KSMBD_EVENT_RPC_REQUEST;
	req = (struct ksmbd_rpc_command *)msg->payload;
	req->handle = entry->id;
	req->flags = entry->method;
	req->flags |= KSMBD_RPC_CLOSE_METHOD;
	req->payload_sz = 0;

	resp = ipc_msg_send_request(msg, req->handle);
	ipc_msg_free(msg);
	return resp;
}

struct ksmbd_rpc_command *ksmbd_rpc_write(struct ksmbd_session *sess,
					  struct ksmbd_session_rpc *entry,
					  void *payload, size_t payload_sz)
{
	struct ksmbd_ipc_msg *msg;
	struct ksmbd_rpc_command *req;
	struct ksmbd_rpc_command *resp;

	if (payload_sz > KSMBD_IPC_MAX_PAYLOAD)
		return NULL;

	msg = ipc_msg_alloc(sizeof(struct ksmbd_rpc_command) + payload_sz);
	if (!msg)
		return NULL;

	lockdep_assert_held(&entry->lock);

	msg->type = KSMBD_EVENT_RPC_REQUEST;
	req = (struct ksmbd_rpc_command *)msg->payload;
	req->handle = entry->id;
	req->flags = entry->method;
	req->flags |= rpc_context_flags(sess);
	req->flags |= KSMBD_RPC_WRITE_METHOD;
	req->payload_sz = payload_sz;
	memcpy(req->payload, payload, payload_sz);

	resp = ipc_msg_send_request(msg, req->handle);
	ipc_msg_free(msg);
	return resp;
}

struct ksmbd_rpc_command *ksmbd_rpc_read(struct ksmbd_session *sess,
					  struct ksmbd_session_rpc *entry)
{
	struct ksmbd_ipc_msg *msg;
	struct ksmbd_rpc_command *req;
	struct ksmbd_rpc_command *resp;

	msg = ipc_msg_alloc(sizeof(struct ksmbd_rpc_command));
	if (!msg)
		return NULL;

	lockdep_assert_held(&entry->lock);

	msg->type = KSMBD_EVENT_RPC_REQUEST;
	req = (struct ksmbd_rpc_command *)msg->payload;
	req->handle = entry->id;
	req->flags = entry->method;
	req->flags |= rpc_context_flags(sess);
	req->flags |= KSMBD_RPC_READ_METHOD;
	req->payload_sz = 0;

	resp = ipc_msg_send_request(msg, req->handle);
	ipc_msg_free(msg);
	return resp;
}

struct ksmbd_rpc_command *ksmbd_rpc_ioctl(struct ksmbd_session *sess,
					  struct ksmbd_session_rpc *entry,
					  void *payload, size_t payload_sz)
{
	struct ksmbd_ipc_msg *msg;
	struct ksmbd_rpc_command *req;
	struct ksmbd_rpc_command *resp;

	if (payload_sz > KSMBD_IPC_MAX_PAYLOAD)
		return NULL;

	msg = ipc_msg_alloc(sizeof(struct ksmbd_rpc_command) + payload_sz);
	if (!msg)
		return NULL;

	lockdep_assert_held(&entry->lock);

	msg->type = KSMBD_EVENT_RPC_REQUEST;
	req = (struct ksmbd_rpc_command *)msg->payload;
	req->handle = entry->id;
	req->flags = entry->method;
	req->flags |= rpc_context_flags(sess);
	req->flags |= KSMBD_RPC_IOCTL_METHOD;
	req->payload_sz = payload_sz;
	memcpy(req->payload, payload, payload_sz);

	resp = ipc_msg_send_request(msg, req->handle);
	ipc_msg_free(msg);
	return resp;
}

static int __ipc_heartbeat(void)
{
	unsigned long delta;

	if (!ksmbd_server_running())
		return 0;

	if (time_after(jiffies, server_conf.ipc_last_active)) {
		delta = (jiffies - server_conf.ipc_last_active);
	} else {
		ipc_update_last_active();
		schedule_delayed_work(&ipc_timer_work,
				      server_conf.ipc_timeout);
		return 0;
	}

	if (delta < server_conf.ipc_timeout) {
		schedule_delayed_work(&ipc_timer_work,
				      server_conf.ipc_timeout - delta);
		return 0;
	}

	if (ksmbd_ipc_heartbeat_request() == 0) {
		schedule_delayed_work(&ipc_timer_work,
				      server_conf.ipc_timeout);
		return 0;
	}

	mutex_lock(&startup_lock);
	if (!ksmbd_server_running()) {
		mutex_unlock(&startup_lock);
		return 0;
	}
	WRITE_ONCE(server_conf.state, SERVER_STATE_RESETTING);
	server_conf.ipc_last_active = 0;
	ipc_set_daemon(0, 0);
	pr_err("No IPC daemon response for %lus\n", delta / HZ);
	mutex_unlock(&startup_lock);
	return -EINVAL;
}

static void ipc_timer_heartbeat(struct work_struct *w)
{
	if (__ipc_heartbeat())
		server_queue_ctrl_reset_work();
}

int ksmbd_ipc_id_alloc(void)
{
	return ksmbd_acquire_id(&ipc_ida);
}

void ksmbd_rpc_id_free(int handle)
{
	ksmbd_release_id(&ipc_ida, handle);
}

void ksmbd_ipc_release(void)
{
	cancel_delayed_work_sync(&ipc_timer_work);
	genl_unregister_family(&ksmbd_genl_family);
}

void ksmbd_ipc_soft_reset(void)
{
	mutex_lock(&startup_lock);
	if (ksmbd_server_configurable())
		WRITE_ONCE(server_conf.state, SERVER_STATE_RESETTING);
	ipc_set_daemon(0, 0);
	mutex_unlock(&startup_lock);
	cancel_delayed_work_sync(&ipc_timer_work);
}

bool ksmbd_ipc_daemon_connected(void)
{
	bool connected;

	mutex_lock(&startup_lock);
	connected = ksmbd_tools_pid != 0;
	mutex_unlock(&startup_lock);
	return connected;
}

int ksmbd_ipc_init(void)
{
	int ret = 0;

	ksmbd_nl_init_fixup();

	ret = genl_register_family(&ksmbd_genl_family);
	if (ret) {
		pr_err("Failed to register KSMBD netlink interface %d\n", ret);
		cancel_delayed_work_sync(&ipc_timer_work);
	}

	return ret;
}
