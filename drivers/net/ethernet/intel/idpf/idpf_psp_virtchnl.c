// SPDX-License-Identifier: GPL-2.0-only

#include "idpf_psp_virtchnl.h"
#include "idpf_virtchnl.h"

/**
 * idpf_print_crypto_caps - Print values inside virtchnl2_crypto_get_caps
 * @adapter: Driver specific private structure
 * @caps: Pointer to virtchnl2_crypto_get_caps structure
 */
static void idpf_print_crypto_caps(struct idpf_adapter *adapter,
				   const struct virtchnl2_crypto_get_caps *caps)
{
	u32 num_sadb_entries = le32_to_cpu(caps->num_sadb_entries);
	u32 crypto_caps = le32_to_cpu(caps->crypto_caps);

	dev_dbg(&adapter->pdev->dev,
		"virtchnl2_crypto_get_caps: crypto_caps=0x%08x (PSP=%u), num_sadb_entries=%u, saidx_width=%u\n",
		crypto_caps, !!(crypto_caps & VIRTCHNL2_CAP_CRYPTO_PSP),
		num_sadb_entries, caps->saidx_width);
}

/**
 * idpf_send_get_crypto_caps - Send VIRTCHNL2_OP_CRYPTO_GET_CAPS request to CP
 * @adapter: Driver specific private structure
 * @caps: Output buffer for virtchnl2_crypto_get_caps
 *
 * Request the PSP crypto offload. Must only be sent if VIRTCHNL2_CAP_CRYPTO
 * was granted.
 *
 * Return: 0 on success, negative on failure.
 */
int idpf_send_get_crypto_caps(struct idpf_adapter *adapter,
			      struct virtchnl2_crypto_get_caps *caps)
{
	struct libie_ctlq_xn_send_params xn_params = {
		.chnl_opcode	= VIRTCHNL2_OP_CRYPTO_GET_CAPS,
		.timeout_ms	= IDPF_VC_XN_DEFAULT_TIMEOUT_MSEC,
	};
	struct virtchnl2_crypto_get_caps *send_caps;
	int err;

	/* Too large to be sent from the stack */
	send_caps = kzalloc_obj(*send_caps);
	if (!send_caps)
		return -ENOMEM;

	send_caps->crypto_caps = cpu_to_le32(VIRTCHNL2_CAP_CRYPTO_PSP);

	err = idpf_send_mb_msg_kfree(adapter, &xn_params, send_caps,
				     sizeof(*send_caps));
	if (err) {
		dev_err(&adapter->pdev->dev, "Failed to get crypto caps: %d\n",
			err);
		return err;
	}

	if (xn_params.recv_mem.iov_len < sizeof(*caps)) {
		dev_err(&adapter->pdev->dev, "Invalid crypto caps reply size: %zu\n",
			xn_params.recv_mem.iov_len);
		err = -EIO;
		goto release_rx;
	}

	memcpy(caps, xn_params.recv_mem.iov_base, sizeof(*caps));
	idpf_print_crypto_caps(adapter, caps);

release_rx:
	libie_ctlq_release_rx_buf(&xn_params.recv_mem);
	return err;
}

/**
 * idpf_print_psp_caps - Print values inside virtchnl2_psp_get_caps
 * @adapter: Driver specific private structure
 * @caps: Pointer to virtchnl2_psp_get_caps structure
 */
static void idpf_print_psp_caps(struct idpf_adapter *adapter,
				const struct virtchnl2_psp_get_caps *caps)
{
	u32 psp_caps = le32_to_cpu(caps->psp_caps);

	dev_dbg(&adapter->pdev->dev,
		"virtchnl2_psp_get_caps: psp_caps=0x%08x (PROTO_V0=%u, PROTO_V1=%u, REQUEST_ROTATION=%u, DOMAIN=%u)\n",
		psp_caps,
		!!(psp_caps & VIRTCHNL2_CAP_PSP_PROTO_V0),
		!!(psp_caps & VIRTCHNL2_CAP_PSP_PROTO_V1),
		!!(psp_caps & VIRTCHNL2_CAP_PSP_REQUEST_ROTATION),
		!!(psp_caps & VIRTCHNL2_CAP_PSP_DOMAIN));
}

/**
 * idpf_send_get_psp_caps - Send VIRTCHNL2_OP_PSP_GET_CAPS request to CP
 * @adapter: Driver specific private structure
 * @caps: Output buffer for virtchnl2_psp_get_caps
 *
 * Request all PSP capabilities, PSP capabilities that are not requested are
 * not available.
 *
 * Return: 0 on success, negative on failure.
 */
int idpf_send_get_psp_caps(struct idpf_adapter *adapter,
			   struct virtchnl2_psp_get_caps *caps)
{
	struct libie_ctlq_xn_send_params xn_params = {
		.chnl_opcode	= VIRTCHNL2_OP_PSP_GET_CAPS,
		.timeout_ms	= IDPF_VC_XN_DEFAULT_TIMEOUT_MSEC,
	};
	struct virtchnl2_psp_get_caps send_caps = {
		.psp_caps = cpu_to_le32(VIRTCHNL2_CAP_PSP_PROTO_V0 |
					VIRTCHNL2_CAP_PSP_PROTO_V1 |
					VIRTCHNL2_CAP_PSP_REQUEST_ROTATION |
					VIRTCHNL2_CAP_PSP_DOMAIN),
	};
	int err;

	err = idpf_send_mb_msg_stack(adapter, &xn_params, &send_caps);
	if (err) {
		dev_err(&adapter->pdev->dev, "Failed to get PSP caps: %d\n",
			err);
		return err;
	}

	if (xn_params.recv_mem.iov_len < sizeof(*caps)) {
		dev_err(&adapter->pdev->dev, "Invalid PSP caps reply size: %zu\n",
			xn_params.recv_mem.iov_len);
		err = -EIO;
		goto release_rx;
	}

	memcpy(caps, xn_params.recv_mem.iov_base, sizeof(*caps));
	idpf_print_psp_caps(adapter, caps);

release_rx:
	libie_ctlq_release_rx_buf(&xn_params.recv_mem);
	return err;
}

/**
 * idpf_send_get_fips_compliance_status - Get the FIPS compliance status
 * @adapter: Driver specific private structure
 *
 * Query the FIPS compliance status of the crypto offload with
 * VIRTCHNL2_OP_GET_FIPS_COMPLIANCE_STATUS and log it in the legacy
 * "compliant@cmvp_cert_<a>_and_<b>" form, or as "noncompliant".
 *
 * Return: 0 on success, negative on failure.
 */
int idpf_send_get_fips_compliance_status(struct idpf_adapter *adapter)
{
	struct libie_ctlq_xn_send_params xn_params = {
		.chnl_opcode	= VIRTCHNL2_OP_GET_FIPS_COMPLIANCE_STATUS,
		.timeout_ms	= IDPF_VC_XN_DEFAULT_TIMEOUT_MSEC,
	};
	const struct virtchnl2_get_fips_compliance_status_resp *resp;
	struct device *dev = &adapter->pdev->dev;
	char status[128];
	size_t reply_sz;
	u32 num_certs;
	int len, err;
	/* The request has no payload, but libie can't send empty messages */
	u8 dummy = 0;
	u32 i;

	err = idpf_send_mb_msg(adapter, &xn_params, &dummy, sizeof(dummy));
	if (err)
		return err;

	reply_sz = xn_params.recv_mem.iov_len;
	resp = xn_params.recv_mem.iov_base;
	if (reply_sz < sizeof(*resp)) {
		err = -EIO;
		goto release_rx;
	}

	num_certs = le32_to_cpu(resp->num_certs);
	if (struct_size(resp, certs, num_certs) > reply_sz) {
		err = -EIO;
		goto release_rx;
	}

	if (!num_certs) {
		dev_info(dev, "PSP FIPS compliance: noncompliant\n");
		goto release_rx;
	}

	len = scnprintf(status, sizeof(status), "compliant@cmvp_cert_");
	for (i = 0; i < num_certs; i++)
		len += scnprintf(status + len, sizeof(status) - len, "%s%u",
				 i ? "_and_" : "", le32_to_cpu(resp->certs[i]));
	dev_info(dev, "PSP FIPS compliance: %s\n", status);

release_rx:
	libie_ctlq_release_rx_buf(&xn_params.recv_mem);
	return err;
}

/**
 * idpf_send_allocate_psp_key - Allocate a PSP RX key
 * @adapter: Driver specific private structure
 * @key: filled with the allocated SPI and key and their master key generation
 *
 * Allocate one RX key with a synchronous VIRTCHNL2_OP_PSP_ALLOCATE_KEYS
 * request. The caller must be allowed to sleep.
 *
 * Return: 0 on success, negative error code on failure.
 */
int idpf_send_allocate_psp_key(struct idpf_adapter *adapter,
			       struct idpf_psp_rx_key *key)
{
	struct libie_ctlq_xn_send_params xn_params = {
		.chnl_opcode	= VIRTCHNL2_OP_PSP_ALLOCATE_KEYS,
		.timeout_ms	= IDPF_VC_XN_DEFAULT_TIMEOUT_MSEC,
	};
	const struct virtchnl2_psp_allocate_keys_response *vc_reply;
	struct virtchnl2_psp_allocate_keys_request key_req = { };
	const struct virtchnl2_allocate_psp_key_v0 *v0_key;
	size_t reply_sz;
	u32 spi;
	int err;

	BUILD_BUG_ON(sizeof(key->key) != sizeof(v0_key->v0_key));

	key_req.vport_id = cpu_to_le32(READ_ONCE(adapter->psp.vport_id));
	key_req.num_keys = cpu_to_le32(1);
	key_req.key_type = VIRTCHNL2_PSP_KEY_TYPE_V0;
	/* key_req.domain stays zeroed: VIRTCHNL2_PSP_DOMAIN_NONE */

	err = idpf_send_mb_msg_stack(adapter, &xn_params, &key_req);
	if (err)
		return err;

	reply_sz = xn_params.recv_mem.iov_len;
	vc_reply = xn_params.recv_mem.iov_base;
	if (reply_sz < sizeof(*vc_reply) + sizeof(*v0_key) ||
	    vc_reply->key_type != VIRTCHNL2_PSP_KEY_TYPE_V0 ||
	    le32_to_cpu(vc_reply->keys_size_bytes) != sizeof(*v0_key)) {
		net_warn_ratelimited("%s: invalid reply of %zu bytes\n",
				     __func__, reply_sz);
		err = -EIO;
		goto release_rx;
	}

	v0_key = (const struct virtchnl2_allocate_psp_key_v0 *)vc_reply->keys;
	spi = le32_to_cpu(v0_key->spi);
	if (!(spi & PSP_SPI_KEY_ID)) {
		net_warn_ratelimited("%s: invalid SPI %#x\n", __func__, spi);
		err = -EIO;
		goto release_rx;
	}

	key->spi = cpu_to_be32(spi);
	key->generation = le32_to_cpu(vc_reply->master_key_generation);
	memcpy(key->key, v0_key->v0_key, sizeof(key->key));
	atomic_inc(&adapter->psp.keys_allocated);

release_rx:
	/* Don't leave the RX key in the recycled mailbox buffer */
	memzero_explicit(xn_params.recv_mem.iov_base, reply_sz);
	libie_ctlq_release_rx_buf(&xn_params.recv_mem);
	return err;
}

/**
 * idpf_psp_rotation_request - Request a PSP master key rotation
 * @adapter: Driver specific private structure
 *
 * Return: 0 on success, -EOPNOTSUPP if VIRTCHNL2_CAP_PSP_REQUEST_ROTATION was
 * not granted, other negative error code on failure.
 */
int idpf_psp_rotation_request(struct idpf_adapter *adapter)
{
	struct libie_ctlq_xn_send_params xn_params = {
		.chnl_opcode	= VIRTCHNL2_OP_PSP_ROTATE_KEYGEN_REQUEST,
		.timeout_ms	= IDPF_VC_XN_DEFAULT_TIMEOUT_MSEC,
	};
	const struct virtchnl2_psp_rotate_keygen_response *resp;
	struct virtchnl2_psp_rotate_keygen_request req = { };
	int err;

	if (!(adapter->psp.psp_caps & VIRTCHNL2_CAP_PSP_REQUEST_ROTATION))
		return -EOPNOTSUPP;

	req.vport_id = cpu_to_le32(READ_ONCE(adapter->psp.vport_id));
	/* req.domain stays zeroed: VIRTCHNL2_PSP_DOMAIN_NONE */

	err = idpf_send_mb_msg_stack(adapter, &xn_params, &req);
	if (err) {
		net_warn_ratelimited("%s: err %d\n", __func__, err);
		return err;
	}

	resp = xn_params.recv_mem.iov_base;
	if (xn_params.recv_mem.iov_len >= sizeof(*resp))
		dev_dbg(&adapter->pdev->dev,
			"PSP master key generation %u after rotation\n",
			le32_to_cpu(resp->master_key_generation));
	libie_ctlq_release_rx_buf(&xn_params.recv_mem);

	return 0;
}

/**
 * idpf_psp_rotation_event - Handle a VIRTCHNL2_EVENT_PSP_ROTATE_KEY event
 * @adapter: Driver specific private structure
 * @ctlq_msg: event message, its receive buffer is released by the caller
 *
 * The CP rotated the master keys, it reports the generation of the new active
 * master key. The driver tracks the master keys of the RX SPIs it allocates,
 * see idpf_psp_rx_gen_update(): the next SPIs of the new master key are
 * reported with the PSP device generation of their associations.
 *
 * The PSP core is not told about a rotation that it didn't request: the
 * associations whose master key the rotation discarded can't receive anymore,
 * but they aren't marked stale and no key rotation notification is sent. mlx5
 * has the same limitation, see "no support for protecting against external
 * rotations" in mlx5e_psp_key_rotate(). The PSP device lock can't be taken
 * here, as it is held across synchronous mailbox requests that are completed
 * by the mailbox task running this handler.
 *
 * A possible solution, not implemented: a PSP core helper for drivers, e.g.
 * psp_dev_key_rotated(psd, generation), doing what psp_nl_key_rotate_doit()
 * does after the ->key_rotate() op succeeded: set the generation, mark the
 * associations of the discarded master key stale with psp_assocs_key_rotated()
 * and send the key rotation notification. idpf would call it with the PSP
 * device lock held from a work item queued here, for the events whose
 * generation is not the one returned by idpf_psp_rotation_request(): the CP
 * also sends the event for the rotations the driver requested.
 */
void idpf_psp_rotation_event(struct idpf_adapter *adapter,
			     const struct libie_ctlq_msg *ctlq_msg)
{
	const struct virtchnl2_psp_rotation_event *rt_event;
	const struct kvec *buff = &ctlq_msg->recv_mem;

	if (!idpf_is_psp_ena(adapter)) {
		net_warn_ratelimited("PSP not enabled, ignoring PSP rotation event.\n");
		return;
	}

	if (!buff->iov_base || buff->iov_len < sizeof(*rt_event)) {
		net_warn_ratelimited("Invalid payload size for PSP rotation event, payload size: %zu, expected min: %zu\n",
				     buff->iov_len, sizeof(*rt_event));
		return;
	}

	rt_event = buff->iov_base;

	net_info_ratelimited("PSP Rotation Event processed, active master key generation %u.\n",
			     le32_to_cpu(rt_event->psp_rotate_event.active_master_key_generation));
}

/**
 * idpf_send_get_psp_global_stats - Send VIRTCHNL2_OP_GET_PSP_GLOBAL_STATS
 * @adapter: Driver specific private structure
 * @stats: Output buffer for virtchnl2_psp_global_stats_response
 *
 * Request the common and add-on PSP statistics. Only the stat groups set in
 * @stats->supported_stats are valid: a group is only reported as supported if
 * it was requested and is present in the reply, which may leave out trailing
 * groups that are not supported.
 *
 * Return: 0 on success, negative on failure.
 */
int idpf_send_get_psp_global_stats(struct idpf_adapter *adapter,
				   struct virtchnl2_psp_global_stats_response *stats)
{
	struct libie_ctlq_xn_send_params xn_params = {
		.chnl_opcode	= VIRTCHNL2_OP_GET_PSP_GLOBAL_STATS,
		.timeout_ms	= IDPF_VC_XN_DEFAULT_TIMEOUT_MSEC,
	};
	const u32 requested = VIRTCHNL2_PSP_STAT_COMMON | VIRTCHNL2_PSP_STAT_ADDON;
	struct virtchnl2_psp_global_stats_request req = {
		.requested_stats = cpu_to_le32(requested),
	};
	size_t reply_sz;
	u32 supported;
	int err;

	err = idpf_send_mb_msg_stack(adapter, &xn_params, &req);
	if (err)
		return err;

	reply_sz = xn_params.recv_mem.iov_len;
	if (reply_sz < offsetof(typeof(*stats), common_stats)) {
		err = -EIO;
		goto release_rx;
	}

	memset(stats, 0, sizeof(*stats));
	memcpy(stats, xn_params.recv_mem.iov_base, min(reply_sz, sizeof(*stats)));

	supported = le32_to_cpu(stats->supported_stats) & requested;
	if (reply_sz < offsetofend(typeof(*stats), common_stats))
		supported &= ~VIRTCHNL2_PSP_STAT_COMMON;
	if (reply_sz < offsetofend(typeof(*stats), addon_stats))
		supported &= ~VIRTCHNL2_PSP_STAT_ADDON;
	stats->supported_stats = cpu_to_le32(supported);

release_rx:
	libie_ctlq_release_rx_buf(&xn_params.recv_mem);
	return err;
}

/**
 * idpf_psp_delete_done - Release the TX keys of a deletion request
 * @adapter: Driver specific private structure
 * @batch: TX keys of the request
 * @removed: number of SA indexes the CP deleted
 * @lost: number of SA indexes that couldn't be deleted
 */
static void idpf_psp_delete_done(struct idpf_adapter *adapter,
				 struct list_head *batch, u32 removed,
				 u32 lost)
{
	struct idpf_psp_tx_key *key, *tmp;

	atomic_add(removed, &adapter->psp.keys_removed);
	atomic_sub(removed, &adapter->psp.sadb_used);
	if (lost) {
		atomic_add(lost, &adapter->psp.keys_lost);
		net_warn_ratelimited("%s: %u SA indexes couldn't be deleted\n",
				     __func__, lost);
	}

	list_for_each_entry_safe(key, tmp, batch, del_node) {
		list_del_init(&key->del_node);
		idpf_psp_tx_key_put(key);
	}
}

/**
 * idpf_send_delete_psp_keys - Delete queued SA indexes from the SADB
 * @adapter: Driver specific private structure
 *
 * Send one synchronous VIRTCHNL2_OP_PSP_DELETE_KEYS request for the SA indexes
 * queued by idpf_psp_queue_delete():
 * - the CP fails the request if any SA index is invalid: the SA indexes of a
 *   failed request are retried once each, in a request of their own;
 * - the CP stops the deletion at the first hardware or config queue error:
 *   the SA indexes it didn't delete stay in use and are counted as lost;
 * - a request that timed out is not sent again, as the CP may have processed
 *   it and its SA indexes may be in use by new keys: they are counted as lost,
 *   a late reply moves the deleted ones to removed, see
 *   idpf_psp_recv_late_reply();
 * - a request that couldn't be sent is sent again after a delay, see
 *   idpf_retry_psp_work().
 *
 * Return: true if SA indexes are still queued for deletion, false otherwise.
 */
bool idpf_send_delete_psp_keys(struct idpf_adapter *adapter)
{
	struct libie_ctlq_xn_send_params xn_params = {
		.chnl_opcode	= VIRTCHNL2_OP_PSP_DELETE_KEYS,
		.timeout_ms	= IDPF_VC_XN_DEFAULT_TIMEOUT_MSEC,
	};
	const struct virtchnl2_psp_delete_keys_response *del_resp;
	struct virtchnl2_psp_delete_keys_request *del_req;
	struct idpf_adapter_psp *psp = &adapter->psp;
	struct idpf_psp_tx_key *key, *tmp;
	u32 i, removed, num_keys = 0;
	bool single = false, more;
	LIST_HEAD(batch);
	size_t buf_size;
	int err;

	BUILD_BUG_ON(struct_size_t(struct virtchnl2_psp_delete_keys_request,
				   sa_indexes, IDPF_PSP_DELETE_KEYS_MAX) >
		     LIBIE_CTLQ_MAX_BUF_LEN);

	spin_lock_bh(&psp->del_lock);
	list_for_each_entry_safe(key, tmp, &psp->del_list, del_node) {
		/* SA indexes of a failed request are deleted on their own */
		if (num_keys == IDPF_PSP_DELETE_KEYS_MAX ||
		    (num_keys && key->del_single))
			break;

		list_move_tail(&key->del_node, &batch);
		num_keys++;
		if (key->del_single) {
			single = true;
			break;
		}
	}
	more = !list_empty(&psp->del_list);
	spin_unlock_bh(&psp->del_lock);

	if (!num_keys)
		return false;

	buf_size = struct_size(del_req, sa_indexes, num_keys);
	del_req = kzalloc(buf_size, GFP_KERNEL);
	if (!del_req) {
		err = -ENOMEM;
		goto requeue;
	}

	del_req->vport_id = cpu_to_le32(READ_ONCE(psp->vport_id));
	del_req->num_sa_indexes = cpu_to_le32(num_keys);
	/* del_req->domain stays zeroed: VIRTCHNL2_PSP_DOMAIN_NONE */
	i = 0;
	list_for_each_entry(key, &batch, del_node)
		del_req->sa_indexes[i++] = cpu_to_le32(key->hw_idx);

	err = idpf_send_mb_msg_kfree(adapter, &xn_params, del_req, buf_size);
	switch (err) {
	case 0:
		/* The reply has the number of deleted SA indexes, a reply
		 * without it counts all SA indexes as deleted
		 */
		del_resp = xn_params.recv_mem.iov_base;
		removed = num_keys;
		if (xn_params.recv_mem.iov_len >= sizeof(*del_resp))
			removed = min(num_keys,
				      le32_to_cpu(del_resp->num_sa_indexes_deleted));
		else
			net_warn_ratelimited("%s: short reply %zu\n", __func__,
					     xn_params.recv_mem.iov_len);
		libie_ctlq_release_rx_buf(&xn_params.recv_mem);

		idpf_psp_delete_done(adapter, &batch, removed,
				     num_keys - removed);
		return more;
	case -EBADMSG:
		/* The CP failed the request, e.g. because of an invalid SA
		 * index: retry each SA index on its own, once
		 */
		if (single)
			break;

		list_for_each_entry(key, &batch, del_node)
			key->del_single = true;
		atomic_add(num_keys, &psp->del_retries);
		spin_lock_bh(&psp->del_lock);
		list_splice(&batch, &psp->del_list);
		spin_unlock_bh(&psp->del_lock);

		return true;
	case -ETIMEDOUT:
		break;
	default:
		goto requeue;
	}

	/* The request timed out, or failed again on its own */
	idpf_psp_delete_done(adapter, &batch, 0, num_keys);

	return more;

requeue:
	/* The request wasn't sent, e.g. no mailbox transaction was free. A
	 * reset flushes the queue.
	 */
	spin_lock_bh(&psp->del_lock);
	list_splice(&batch, &psp->del_list);
	spin_unlock_bh(&psp->del_lock);
	net_warn_ratelimited("%s: request not sent: %d\n", __func__, err);
	idpf_retry_psp_work(adapter);

	return false;
}

/**
 * idpf_psp_insert_keys_cb - VIRTCHNL2_OP_PSP_INSERT_KEYS response callback
 * @ctx: struct idpf_psp_insert_req of the request
 * @buff: reply, NULL if the request timed out
 * @status: 0 on success, -EFAULT if the CP failed the request, -ETIMEDOUT if
 *	    the request timed out
 *
 * libie calls the response callback once per request that was sent, except on
 * shutdown, see idpf_psp_quiesce(). It is called from the mailbox task with the
 * transaction locked, it must not sleep. The CP inserts the keys in request
 * order and stops at the first failure: the keys without an SA index in the
 * reply failed.
 */
static void idpf_psp_insert_keys_cb(void *ctx, struct kvec *buff, int status)
{
	const struct virtchnl2_psp_insert_keys_response *resp = NULL;
	struct idpf_psp_insert_req *req = ctx;
	struct idpf_adapter *adapter = req->adapter;
	struct idpf_adapter_psp *psp = &adapter->psp;
	u32 i, num_sa_indexes = 0;

	if (!status) {
		size_t reply_sz = buff && buff->iov_base ? buff->iov_len : 0;

		if (reply_sz >= sizeof(*resp)) {
			resp = buff->iov_base;
			num_sa_indexes = min3(le32_to_cpu(resp->num_sa_indexes),
					      (u32)((reply_sz - sizeof(*resp)) /
						    sizeof(resp->sa_indexes[0])),
					      req->num_keys);
		} else {
			net_warn_ratelimited("%s: short reply %zu\n", __func__,
					     reply_sz);
		}
	} else {
		net_warn_ratelimited("%s: request %s\n", __func__,
				     status == -ETIMEDOUT ? "timed out" :
							    "failed");
	}

	spin_lock_bh(&psp->insert_lock);
	if (psp->insert_req == req)
		psp->insert_req = NULL;
	spin_unlock_bh(&psp->insert_lock);
	timer_delete(&psp->insert_timer);

	for (i = 0; i < req->num_keys; i++) {
		struct idpf_psp_tx_key *key = req->keys[i];
		u32 saidx = IDPF_PSP_IDX_NONE;

		if (i < num_sa_indexes)
			saidx = le32_to_cpu(resp->sa_indexes[i]);

		if (idpf_psp_saidx_ok(adapter, saidx)) {
			idpf_psp_tx_key_inserted(adapter, key, saidx);
		} else {
			if (i < num_sa_indexes)
				net_warn_ratelimited("%s: invalid SA index %u\n",
						     __func__, saidx);
			idpf_psp_tx_key_failed(adapter, key);
		}

		/* The key was copied into the request */
		memzero_explicit(key->key, sizeof(key->key));
		idpf_psp_tx_key_put(key);
	}

	kfree(req);

	/* Send the next request */
	idpf_queue_psp_work(adapter);
}

/**
 * idpf_psp_insert_late - Delete the SA indexes of a late insertion reply
 * @adapter: Driver specific private structure
 * @buff: VIRTCHNL2_OP_PSP_INSERT_KEYS reply
 *
 * The keys of the request were failed when it timed out: delete the SA indexes
 * they were inserted at.
 */
static void idpf_psp_insert_late(struct idpf_adapter *adapter,
				 const struct kvec *buff)
{
	const struct virtchnl2_psp_insert_keys_response *resp = buff->iov_base;
	struct idpf_psp_tx_key *key;
	u32 i, num_sa_indexes;

	if (!resp || buff->iov_len < sizeof(*resp))
		return;

	num_sa_indexes = min_t(size_t, le32_to_cpu(resp->num_sa_indexes),
			       (buff->iov_len - sizeof(*resp)) /
			       sizeof(resp->sa_indexes[0]));

	for (i = 0; i < num_sa_indexes; i++) {
		u32 saidx = le32_to_cpu(resp->sa_indexes[i]);

		if (!idpf_psp_saidx_ok(adapter, saidx))
			continue;

		atomic_inc(&adapter->psp.insert_late);
		/* The SA index is used until it is deleted */
		atomic_inc(&adapter->psp.sadb_used);
		key = idpf_psp_tx_key_alloc();
		if (!key) {
			atomic_inc(&adapter->psp.keys_lost);
			continue;
		}

		key->hw_idx = saidx;
		idpf_psp_queue_delete(adapter, key);
		idpf_psp_tx_key_put(key);
	}
}

/**
 * idpf_psp_insert_requeue - Queue the TX keys of an unsent request again
 * @adapter: Driver specific private structure
 * @req: insert request that couldn't be sent
 *
 * The keys are sent again after a delay, see idpf_retry_psp_work().
 */
static void idpf_psp_insert_requeue(struct idpf_adapter *adapter,
				    struct idpf_psp_insert_req *req)
{
	struct idpf_adapter_psp *psp = &adapter->psp;
	u32 i;

	spin_lock_bh(&psp->insert_lock);
	if (psp->insert_req == req)
		psp->insert_req = NULL;
	/* In request order, at the head of the queue */
	for (i = req->num_keys; i; i--)
		list_add(&req->keys[i - 1]->ins_node, &psp->ins_list);
	WRITE_ONCE(psp->ins_queued, psp->ins_queued + req->num_keys);
	spin_unlock_bh(&psp->insert_lock);

	kfree(req);
	idpf_retry_psp_work(adapter);
}

/**
 * idpf_send_insert_psp_keys - Insert queued TX keys into the SADB
 * @adapter: Driver specific private structure
 *
 * Send one asynchronous VIRTCHNL2_OP_PSP_INSERT_KEYS request for the TX keys
 * queued by idpf_psp_queue_insert(), at most as many as fit in one message.
 * At most one request is in flight: the response callback queues the PSP work
 * again, see idpf_psp_insert_keys_cb(). Called from the PSP work.
 */
void idpf_send_insert_psp_keys(struct idpf_adapter *adapter)
{
	struct libie_ctlq_xn_send_params xn_params = {
		.chnl_opcode	= VIRTCHNL2_OP_PSP_INSERT_KEYS,
		.timeout_ms	= IDPF_VC_XN_PSP_RESPONSE_TIMEOUT_MSEC,
		.resp_cb	= idpf_psp_insert_keys_cb,
	};
	struct virtchnl2_psp_insert_keys_request *key_req;
	struct idpf_adapter_psp *psp = &adapter->psp;
	struct idpf_psp_insert_req *req;
	u32 i, num_keys;
	size_t buf_size;
	int err;

	BUILD_BUG_ON(struct_size_t(struct virtchnl2_psp_insert_keys_request,
				   keys, IDPF_PSP_INSERT_KEYS_MAX) >
		     LIBIE_CTLQ_MAX_BUF_LEN);

	spin_lock_bh(&psp->insert_lock);
	num_keys = psp->insert_req ? 0 :
		   min_t(u32, psp->ins_queued, IDPF_PSP_INSERT_KEYS_MAX);
	spin_unlock_bh(&psp->insert_lock);
	if (!num_keys)
		return;

	req = kzalloc(struct_size(req, keys, num_keys), GFP_KERNEL);
	if (!req) {
		idpf_retry_psp_work(adapter);
		return;
	}

	req->adapter = adapter;

	/* Keys may have been deleted meanwhile */
	spin_lock_bh(&psp->insert_lock);
	req->num_keys = min(num_keys, psp->ins_queued);
	for (i = 0; i < req->num_keys; i++) {
		req->keys[i] = list_first_entry(&psp->ins_list,
						struct idpf_psp_tx_key,
						ins_node);
		list_del_init(&req->keys[i]->ins_node);
	}
	WRITE_ONCE(psp->ins_queued, psp->ins_queued - req->num_keys);
	if (req->num_keys)
		psp->insert_req = req;
	spin_unlock_bh(&psp->insert_lock);

	if (!req->num_keys) {
		kfree(req);
		return;
	}

	buf_size = struct_size(key_req, keys, req->num_keys);
	key_req = kzalloc(buf_size, GFP_KERNEL);
	if (!key_req) {
		idpf_psp_insert_requeue(adapter, req);
		return;
	}

	key_req->vport_id = cpu_to_le32(READ_ONCE(psp->vport_id));
	key_req->num_keys = cpu_to_le32(req->num_keys);
	/* key_req->domain stays zeroed: VIRTCHNL2_PSP_DOMAIN_NONE */
	for (i = 0; i < req->num_keys; i++) {
		key_req->keys[i].spi = cpu_to_le32(be32_to_cpu(req->keys[i]->spi));
		key_req->keys[i].key_type = VIRTCHNL2_PSP_KEY_TYPE_V0;
		memcpy(key_req->keys[i].v0_key, req->keys[i]->key,
		       VIRTCHNL2_PSP_KEY_SIZE_V0);
	}

	/* The request can complete as soon as it is sent */
	xn_params.send_ctx = req;
	idpf_psp_insert_timer_arm(adapter, xn_params.timeout_ms);
	err = idpf_send_mb_msg_kfree(adapter, &xn_params, key_req, buf_size);
	if (err) {
		/* libie only calls the response callback of sent requests */
		timer_delete(&psp->insert_timer);
		net_warn_ratelimited("%s: request not sent: %d\n", __func__,
				     err);
		idpf_psp_insert_requeue(adapter, req);
	}
}

/**
 * idpf_psp_recv_late_reply - Handle a late reply to a PSP request
 * @adapter: Driver specific private structure
 * @ctlq_msg: reply, its receive buffer is released by the caller
 *
 * libie passes the replies to requests that timed out to idpf_recv_event_msg().
 * The RX key of an allocation reply is wiped. The SA indexes deleted by a
 * deletion reply were counted as lost, see idpf_send_delete_psp_keys(): they
 * are counted as removed.
 * The SA indexes of an insertion reply are deleted, see idpf_psp_insert_late().
 */
void idpf_psp_recv_late_reply(struct idpf_adapter *adapter,
			      const struct libie_ctlq_msg *ctlq_msg)
{
	const struct kvec *buff = &ctlq_msg->recv_mem;
	const struct virtchnl2_psp_delete_keys_response *del_resp;
	u32 deleted;

	switch (ctlq_msg->chnl_opcode) {
	case VIRTCHNL2_OP_PSP_ALLOCATE_KEYS:
		if (buff->iov_base)
			memzero_explicit(buff->iov_base, buff->iov_len);
		break;
	case VIRTCHNL2_OP_PSP_DELETE_KEYS:
		del_resp = buff->iov_base;
		if (!idpf_is_psp_ena(adapter) || ctlq_msg->chnl_retval ||
		    !del_resp || buff->iov_len < sizeof(*del_resp))
			break;

		/* Only the SA indexes counted as lost since the last core
		 * init, the counters were reset by a reset meanwhile
		 */
		deleted = min_t(u32, le32_to_cpu(del_resp->num_sa_indexes_deleted),
				max(atomic_read(&adapter->psp.keys_lost), 0));
		atomic_sub(deleted, &adapter->psp.keys_lost);
		atomic_add(deleted, &adapter->psp.keys_removed);
		atomic_sub(deleted, &adapter->psp.sadb_used);
		break;
	case VIRTCHNL2_OP_PSP_INSERT_KEYS:
		if (idpf_is_psp_ena(adapter) && !ctlq_msg->chnl_retval)
			idpf_psp_insert_late(adapter, buff);
		break;
	default:
		break;
	}
}
