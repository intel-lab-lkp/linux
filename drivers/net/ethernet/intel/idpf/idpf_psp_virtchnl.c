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
	key->spi = cpu_to_be32(le32_to_cpu(v0_key->spi));
	key->generation = le32_to_cpu(vc_reply->master_key_generation);
	memcpy(key->key, v0_key->v0_key, sizeof(key->key));
	atomic_inc(&adapter->psp.keys_allocated);

release_rx:
	/* Don't leave the RX key in the recycled mailbox buffer */
	if (reply_sz)
		memzero_explicit(xn_params.recv_mem.iov_base, reply_sz);
	libie_ctlq_release_rx_buf(&xn_params.recv_mem);
	return err;
}

/**
 * idpf_psp_rotation_request - Request a PSP master key rotation
 * @adapter: Driver specific private structure
 * @cp_gen: filled with the master key generation of the CP after the rotation
 *
 * Return: 0 on success, -EOPNOTSUPP if VIRTCHNL2_CAP_PSP_REQUEST_ROTATION was
 * not granted, other negative error code on failure.
 */
int idpf_psp_rotation_request(struct idpf_adapter *adapter, u32 *cp_gen)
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
	if (xn_params.recv_mem.iov_len >= sizeof(*resp)) {
		*cp_gen = le32_to_cpu(resp->master_key_generation_id);
	} else {
		net_warn_ratelimited("%s: invalid reply of %zu bytes\n",
				     __func__, xn_params.recv_mem.iov_len);
		err = -EIO;
	}
	libie_ctlq_release_rx_buf(&xn_params.recv_mem);

	return err;
}

/**
 * idpf_psp_rotation_event - Handle a VIRTCHNL2_EVENT_PSP_ROTATE_KEY event
 * @adapter: Driver specific private structure
 * @ctlq_msg: event message, its receive buffer is released by the caller
 *
 * The CP rotated the master keys, it reports the generation of the new active
 * master key, which is logged. The CP also sends the event for the rotations
 * that the driver requested.
 *
 * The PSP device generation follows a rotation that the PSP core didn't
 * request when the next RX key is allocated, see idpf_psp_rx_spi_alloc(): the
 * associations whose master key the rotation discarded stop matching the
 * packets of their key phase once the first RX key of the new master key is
 * handed out. The PSP device lock, which protects the generation, can't be
 * taken here: it is held across synchronous mailbox requests that are
 * completed by the mailbox task running this handler.
 *
 * The PSP core itself is not told: these associations aren't marked stale and
 * no key rotation notification is sent. mlx5 has the same limitation, see "no
 * support for protecting against external rotations" in
 * mlx5e_psp_key_rotate(). A PSP core helper for drivers, doing what
 * psp_nl_key_rotate_doit() does after the ->key_rotate() op succeeded, would
 * lift it.
 */
void idpf_psp_rotation_event(struct idpf_adapter *adapter,
			     const struct libie_ctlq_msg *ctlq_msg)
{
	const struct virtchnl2_psp_rotation_event *rt_event;
	const struct kvec *buff = &ctlq_msg->recv_mem;
	u32 gen;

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
	gen = le32_to_cpu(rt_event->psp_rotate_event.active_master_key_generation_id);

	net_info_ratelimited("PSP Rotation Event processed, active master key generation %u.\n",
			     gen);
}

/**
 * idpf_send_get_psp_stats - Send VIRTCHNL2_OP_GET_PSP_STATS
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
int idpf_send_get_psp_stats(struct idpf_adapter *adapter,
			    struct virtchnl2_psp_global_stats_response *stats)
{
	struct libie_ctlq_xn_send_params xn_params = {
		.chnl_opcode	= VIRTCHNL2_OP_GET_PSP_STATS,
		.timeout_ms	= IDPF_VC_XN_DEFAULT_TIMEOUT_MSEC,
	};
	const u32 requested = VIRTCHNL2_PSP_STAT_COMMON | VIRTCHNL2_PSP_STAT_ADDON;
	struct virtchnl2_psp_stats_request req = {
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
 * idpf_psp_recv_late_reply - Handle a late reply to a PSP request
 * @adapter: Driver specific private structure
 * @ctlq_msg: reply, its receive buffer is released by the caller
 *
 * libie passes the replies to requests that timed out to idpf_recv_event_msg().
 * The RX key of an allocation reply is wiped.
 * A key rotation reply is logged: the request failed, see
 * idpf_psp_key_rotate(), so a rotation applied late is handled as one that
 * the CP did on its own.
 */
void idpf_psp_recv_late_reply(struct idpf_adapter *adapter,
			      const struct libie_ctlq_msg *ctlq_msg)
{
	const struct kvec *buff = &ctlq_msg->recv_mem;
	const struct virtchnl2_psp_rotate_keygen_response *rot_resp;

	switch (ctlq_msg->chnl_opcode) {
	case VIRTCHNL2_OP_PSP_ALLOCATE_KEYS:
		if (buff->iov_base)
			memzero_explicit(buff->iov_base, buff->iov_len);
		break;
	case VIRTCHNL2_OP_PSP_ROTATE_KEYGEN_REQUEST:
		rot_resp = buff->iov_base;
		if (ctlq_msg->chnl_retval)
			net_warn_ratelimited("PSP key rotation failed after timeout\n");
		else if (rot_resp && buff->iov_len >= sizeof(*rot_resp))
			net_warn_ratelimited("PSP key rotation applied after timeout, master key generation %u\n",
					     le32_to_cpu(rot_resp->master_key_generation_id));
		break;
	default:
		break;
	}
}
