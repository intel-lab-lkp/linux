// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Altera Corporation
 */

#include <linux/delay.h>
#include <linux/err.h>
#include <linux/random.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/firmware/intel/socfpga-fcs.h>
#include <linux/firmware/intel/stratix10-svc-client.h>

#define OWNER_ID_OFFSET				12

#define SDOS_DECRYPTION_REPROVISION_KEY_WARN	0x102
#define SDOS_DECRYPTION_NOT_LATEST_KEY_WARN	0x103

#define MSG_RETRY				3
#define FCS_RETRY_SLEEP_MS			1

struct fcs_cmd_params {
	const void	*src;
	void		*dst;
	u32		src_len;
	u32		dst_len;
	u32		op_mode;
	u64		own;
};

/**
 * fcs_atf_version_callback() - service-layer callback for the ATF version query
 * @client: pointer to the stratix10-svc client
 * @data: pointer to the service-layer callback data
 */
static void fcs_atf_version_callback(struct stratix10_svc_client *client,
				     struct stratix10_svc_cb_data *data)
{
	struct socfpga_fcs_priv *p = client->priv;

	p->status = data->status;
	if (data->status == BIT(SVC_STATUS_OK)) {
		p->status = 0;
		p->atf_version[0] = lower_32_bits(*(unsigned long *)data->kaddr1);
		p->atf_version[1] = lower_32_bits(*(unsigned long *)data->kaddr2);
		p->atf_version[2] = lower_32_bits(*(unsigned long *)data->kaddr3);
		p->atf_version_valid = true;
	} else if (data->status == BIT(SVC_STATUS_ERROR)) {
		p->status = lower_32_bits(*(unsigned long *)data->kaddr1);
		dev_err(client->dev, "mbox_error=0x%x\n", p->status);
	}

	complete(&p->completion);
}

/**
 * fcs_async_callback() - completion callback for an async service request
 * @ptr: pointer to the completion to signal
 */
static void fcs_async_callback(void *ptr)
{
	if (ptr)
		complete(ptr);
}

/**
 * fcs_svc_send_sync() - run a command on the synchronous service path
 * @msg: service-layer message to send
 * @timeout: time to wait for the response
 * Return: 0 on success, negative errno on failure.
 */
static int fcs_svc_send_sync(struct socfpga_fcs_priv *priv,
			     struct stratix10_svc_client_msg *msg,
			     unsigned long timeout)
{
	int ret;

	reinit_completion(&priv->completion);

	/*
	 * receive_cb is only used by the sync send path; leave it set so a
	 * late response cannot find a NULL callback.
	 */
	priv->client.receive_cb = fcs_atf_version_callback;

	ret = stratix10_svc_send(priv->chan, msg);
	if (ret) {
		dev_err(priv->client.dev, "failed to send message to service channel\n");
		priv->client.receive_cb = NULL;
		return ret;
	}

	if (!wait_for_completion_timeout(&priv->completion,
					 msecs_to_jiffies(timeout))) {
		dev_err(priv->client.dev, "svc timeout to get completed status\n");
		return -ETIMEDOUT;
	}

	return 0;
}

/**
 * fcs_svc_send_async() - run a command on the asynchronous mailbox path
 * @msg: service-layer message to send
 * @timeout: time to wait for the response
 *
 * Return: 0 once the transaction completed, negative errno on transport
 *         failure or timeout.
 */
static int fcs_svc_send_async(struct socfpga_fcs_priv *priv,
			      struct stratix10_svc_client_msg *msg,
			      unsigned long timeout)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(timeout);
	struct stratix10_svc_cb_data data;
	void *handle = NULL;
	int status, index;
	int ret;

	/*
	 * Use priv->completion, not a stack one: on timeout this function
	 * returns while the svc layer still holds a pointer to it.
	 */
	reinit_completion(&priv->completion);

	for (index = 0; index < MSG_RETRY; index++) {
		status = stratix10_svc_async_send(priv->chan, msg, &handle,
						  fcs_async_callback,
						  &priv->completion);
		if (status == 0)
			break;
		msleep(FCS_RETRY_SLEEP_MS);
	}

	if (status || !handle) {
		dev_err(priv->client.dev, "Failed to send async message\n");
		/*
		 * A NULL handle with a success status would otherwise be
		 * reported as a completed transaction that never ran.
		 */
		return status ? status : -EIO;
	}

	ret = -ETIMEDOUT;
	while (!time_after(jiffies, deadline)) {
		status = stratix10_svc_async_poll(priv->chan, handle, &data);

		if (status == 0) {
			ret = 0;
			break;
		}

		/*
		 * Keep polling until the deadline. Leaving an in-flight
		 * transaction orphans the SDM crypto session.
		 */
		ret = status;
		msleep(FCS_RETRY_SLEEP_MS);
	}

	if (ret) {
		dev_err(priv->client.dev, "Failed to poll async message\n");
		goto out;
	}

	priv->status = data.status;

	/*
	 * For warnings 0x102/0x103 are success-with-warning (outdated key)
	 * the plaintext is valid and fcs_sdos_crypt() still returns it.
	 * Non-zero SDM status is a firmware result, not a transport failure.
	 */
	if (data.kaddr1)
		priv->resp = lower_32_bits(*(unsigned long *)data.kaddr1);

	if (data.status)
		dev_err(priv->client.dev, "SDM mailbox status 0x%x\n", data.status);

out:
	stratix10_svc_async_done(priv->chan, handle);

	return ret;
}

/**
 * fcs_svc_send_request() - build and send an FCS command to the service layer
 * @command: FCS command code to dispatch
 * @timeout: time to wait for completion, in milliseconds
 * @params: payload and arguments for @command, or NULL for commands that
 *          carry none
 *
 * Return: 0 on success, negative errno on failure.
 */
static int fcs_svc_send_request(struct socfpga_fcs_priv *priv,
				enum fcs_command_code command,
				unsigned long timeout,
				const struct fcs_cmd_params *params)
{
	struct stratix10_svc_client_msg *msg;
	int ret = 0;

	/*
	 * The service layer keeps this message alive in its transaction handle
	 * and still dereferences it from stratix10_svc_async_done(), so it
	 * cannot live on our stack.
	 */
	msg = kzalloc_obj(*msg);
	if (!msg)
		return -ENOMEM;

	priv->status = 0;
	priv->resp = 0;

	switch (command) {
	case FCS_DEV_CRYPTO_OPEN_SESSION:
		dev_dbg(priv->client.dev, "Sending command: COMMAND_FCS_CRYPTO_OPEN_SESSION\n");
		msg->command = COMMAND_FCS_CRYPTO_OPEN_SESSION;
		break;

	case FCS_DEV_CRYPTO_CLOSE_SESSION:
		dev_dbg(priv->client.dev, "Sending command: COMMAND_FCS_CRYPTO_CLOSE_SESSION with session_id: 0x%x\n",
			priv->session_id);
		msg->arg[0] = priv->session_id;
		msg->command = COMMAND_FCS_CRYPTO_CLOSE_SESSION;
		break;

	case FCS_DEV_ATF_VERSION:
		dev_dbg(priv->client.dev, "Sending command: COMMAND_SMC_ATF_BUILD_VER\n");
		msg->command = COMMAND_SMC_ATF_BUILD_VER;
		break;

	case FCS_DEV_SDOS_DATA_EXT:
		if (!params) {
			ret = -EINVAL;
			break;
		}
		dev_dbg(priv->client.dev, "Sending command: COMMAND_FCS_SDOS_DATA_EXT with session_id: 0x%x, context_id: 0x%x, op_mode: 0x%x, own: 0x%llx\n",
			priv->session_id, priv->context_id,
			params->op_mode, params->own);
		msg->arg[0] = priv->session_id;
		msg->arg[1] = priv->context_id;
		msg->arg[2] = params->op_mode;
		msg->arg[3] = params->own;
		msg->payload = (void *)params->src;
		msg->payload_length = params->src_len;
		msg->payload_output = params->dst;
		msg->payload_length_output = params->dst_len;
		msg->command = COMMAND_FCS_SDOS_DATA_EXT;
		break;

	default:
		dev_err(priv->client.dev, "Unknown command: 0x%x\n", command);
		ret = -EINVAL;
		break;
	}

	if (!ret) {
		if (command == FCS_DEV_ATF_VERSION)
			/* ATF fast call for simple command */
			ret = fcs_svc_send_sync(priv, msg, timeout);
		else
			ret = fcs_svc_send_async(priv, msg, timeout);
	}

	kfree(msg);

	return ret;
}

/**
 * fcs_open_session_locked() - open a crypto session on the SDM
 *
 * Enforce the single-session rule and, on success, record the SDM session
 * handle in @priv->session_id, mark @priv->session_opened and remember
 * @owner. The caller must hold @priv->lock. @priv->status carries the
 * mailbox status.
 *
 * Return: 0 on success, -EBUSY if a session is already open, or negative
 *         errno on transport/mailbox failure.
 */
static int fcs_open_session_locked(struct socfpga_fcs_priv *priv,
				   const void *owner)
{
	int ret;

	lockdep_assert_held(&priv->lock);

	if (priv->session_opened) {
		/* SDM allows one crypto session at a time; caller-triggerable */
		dev_dbg(priv->client.dev, "FCS: crypto session already opened\n");
		return -EBUSY;
	}

	ret = fcs_svc_send_request(priv, FCS_DEV_CRYPTO_OPEN_SESSION,
				   SVC_FCS_REQUEST_TIMEOUT_MS, NULL);
	if (ret)
		return ret;

	if (priv->status)
		return -EIO;

	priv->session_id = priv->resp;
	priv->session_opened = true;
	priv->session_owner = owner;

	return 0;
}

/**
 * fcs_close_session_locked() - close the crypto session on the SDM
 *
 * Caller must hold @priv->lock. The local session id, @priv->session_opened
 * and @priv->session_owner are cleared even if close fails, so a stuck
 * session cannot block future opens.
 *
 * Return: 0 on success or when no session is open, negative errno otherwise.
 */
static int fcs_close_session_locked(struct socfpga_fcs_priv *priv)
{
	int ret;

	lockdep_assert_held(&priv->lock);

	if (!priv->session_opened)
		/* nothing to close */
		return 0;

	ret = fcs_svc_send_request(priv, FCS_DEV_CRYPTO_CLOSE_SESSION,
				   SVC_FCS_REQUEST_TIMEOUT_MS, NULL);

	priv->session_id = 0;
	priv->session_opened = false;
	priv->session_owner = NULL;

	if (!ret && priv->status)
		ret = -EIO;

	return ret;
}

/**
 * fcs_ctx_begin() - open a crypto session
 * @owner: opaque token identifying the session owner
 *
 * The lock is held only for the open-session round trip; the session then
 * stays open, and each command on it takes @priv->lock for its own request
 * and picks its own context ID (see fcs_sdos_crypt()).
 *
 * Return: 0 on success, -EBUSY if a session is already open, -ENODEV if the
 *         device has been removed, -ERESTARTSYS if interrupted while waiting
 *         for the lock, or a negative errno on transport/mailbox failure.
 */
int fcs_ctx_begin(struct socfpga_fcs_priv *priv, const void *owner)
{
	int ret;

	if (mutex_lock_interruptible(&priv->lock))
		return -ERESTARTSYS;

	if (priv->removed) {
		ret = -ENODEV;
		goto unlock;
	}

	ret = fcs_open_session_locked(priv, owner);

unlock:
	mutex_unlock(&priv->lock);

	return ret;
}

/**
 * fcs_ctx_end() - finish the current context and close the session
 * @owner: token passed to fcs_ctx_begin()
 *
 * Also called from file release, so it waits uninterruptibly for the lock:
 * there is nobody left to retry, and skipping the close would leave the
 * session open for good.
 *
 * Return: 0 on success or when no session is open, -EPERM if the session
 *         belongs to another owner, negative errno on close failure.
 */
int fcs_ctx_end(struct socfpga_fcs_priv *priv, const void *owner)
{
	int ret;

	mutex_lock(&priv->lock);

	if (!priv->session_opened) {
		ret = 0;
		goto unlock;
	}

	if (priv->session_owner != owner) {
		ret = -EPERM;
		goto unlock;
	}

	priv->context_id = 0;
	ret = fcs_close_session_locked(priv);

unlock:
	mutex_unlock(&priv->lock);

	return ret;
}

/**
 * fcs_get_atf_version() - return the cached Arm Trusted Firmware version
 * @version: array of three u32 entries to receive the major, minor and patch
 *           version numbers
 *
 * Return: 0 on success, -ENODEV if the driver is not initialised, -ENODATA if
 *         the probe-time query produced no version.
 */
int fcs_get_atf_version(struct socfpga_fcs_priv *priv, u32 *version)
{
	if (!priv->atf_version_valid)
		return -ENODATA;

	memcpy(version, priv->atf_version, sizeof(priv->atf_version));

	return 0;
}

/**
 * fcs_sdos_output_size() - validate an SDOS input length and size its output
 * @op_mode: non-zero to encrypt, zero to decrypt
 * @src_len: length of the input, including the SDOS header
 * @out_len: receives the output capacity the SDM may need
 *
 * Return: 0 on success, -EINVAL if @src_len is out of range for @op_mode.
 */
int fcs_sdos_output_size(u32 op_mode, u32 src_len, u32 *out_len)
{
	if (op_mode) {
		/* encrypt: input is header + plaintext */
		if (src_len < SDOS_DECRYPTED_MIN_SZ ||
		    src_len > SDOS_DECRYPTED_MAX_SZ)
			return -EINVAL;

		*out_len = SDOS_ENCRYPTED_MAX_SZ;
	} else {
		/* decrypt: input is header + plaintext + HMAC */
		if (src_len < SDOS_ENCRYPTED_MIN_SZ ||
		    src_len > SDOS_ENCRYPTED_MAX_SZ)
			return -EINVAL;

		*out_len = SDOS_DECRYPTED_MAX_SZ;
	}

	return 0;
}

/**
 * fcs_sdos_crypt() - perform an SDOS encrypt or decrypt operation
 * @owner: token passed to fcs_ctx_begin() when the session was opened
 * @req: request describing the operation, using plain kernel buffers
 *
 * Return: 0 on success, -ENOTCONN if no session is open, -EPERM if the
 *         session belongs to another owner, other negative errno on failure.
 */
int fcs_sdos_crypt(struct socfpga_fcs_priv *priv, const void *owner,
		   struct fcs_sdos_req *req)
{
	struct fcs_cmd_params params = { };
	void *s_buf, *d_buf;
	u32 output_size;
	int ret;

	if (!req->src || !req->dst)
		return -EINVAL;

	ret = fcs_sdos_output_size(req->op_mode, req->src_len, &output_size);
	if (ret) {
		dev_dbg(priv->client.dev, "Invalid SDOS src_size %u\n", req->src_len);
		return ret;
	}

	/* The caller must have sized the output buffer for the worst case. */
	if (req->dst_len < output_size)
		return -EINVAL;

	/*
	 * Only one SDM transaction may be in flight. Wait interruptibly so
	 * a blocked caller remains killable.
	 */
	if (mutex_lock_interruptible(&priv->lock))
		return -ERESTARTSYS;

	/*
	 * The device may have been removed while this caller held only a file
	 * reference.
	 */
	if (priv->removed) {
		ret = -ENODEV;
		goto unlock;
	}

	/*
	 * Checked under the lock so the session cannot be closed or change
	 * hands between this test and the command that uses it.
	 */
	if (!priv->session_opened) {
		dev_dbg(priv->client.dev,
			"SDOS: no crypto session open, call FCS_IOC_OPEN_SESSION first\n");
		ret = -ENOTCONN;
		goto unlock;
	}

	/*
	 * The session belongs to whoever opened it; a non-owner must not be
	 * able to run commands on it.
	 */
	if (priv->session_owner != owner) {
		ret = -EPERM;
		goto unlock;
	}

	/*
	 * The mailbox buffers belong to the service-layer pool, which the
	 * parent reclaims once the channel is gone. Allocate and release them
	 * under the lock that fcs_mark_removed() also takes, so they can
	 * never outlive priv->chan.
	 */
	s_buf = stratix10_svc_allocate_memory(priv->chan, req->src_len);
	if (IS_ERR(s_buf)) {
		ret = PTR_ERR(s_buf);
		goto unlock;
	}

	d_buf = stratix10_svc_allocate_memory(priv->chan, output_size);
	if (IS_ERR(d_buf)) {
		ret = PTR_ERR(d_buf);
		goto free_sbuf;
	}

	memcpy(s_buf, req->src, req->src_len);

	/*
	 * SDM requires a non-zero context ID per request. A fresh random
	 * value per call, not per session, also keeps a late response to a
	 * timed-out request from being mistaken for the reply to the next
	 * one on the same session.
	 */
	priv->context_id = get_random_u32_above(0);

	params.op_mode = req->op_mode;
	params.src = s_buf;
	params.src_len = req->src_len;
	params.dst = d_buf;
	params.dst_len = output_size;
	/* Owner ID is stored little-endian in the SDOS header (offset 12) */
	params.own = get_unaligned_le64((const u8 *)req->src + OWNER_ID_OFFSET);

	/*
	 * The session is never closed here on failure, for any reason
	 * (transport failure, a fatal SDM status or a bad response size):
	 * Option B puts the caller in charge of the session lifecycle, so a
	 * failed request is reported and the session is left exactly as it
	 * was. The caller decides whether to retry on the same session or
	 * close it with FCS_IOC_CLOSE_SESSION.
	 */
	ret = fcs_svc_send_request(priv, FCS_DEV_SDOS_DATA_EXT,
				   SVC_FCS_REQUEST_TIMEOUT_MS, &params);
	if (ret) {
		dev_err(priv->client.dev,
			"Failed to send the cmd=%d,ret=%d\n", FCS_DEV_SDOS_DATA_EXT, ret);
		goto free_dbuf;
	}

	req->status = priv->status;
	req->status_valid = true;

	if (priv->status &&
	    priv->status != SDOS_DECRYPTION_REPROVISION_KEY_WARN &&
	    priv->status != SDOS_DECRYPTION_NOT_LATEST_KEY_WARN) {
		ret = -EIO;
		dev_err(priv->client.dev,
			"Failed to perform SDOS operation ret: %d Mailbox Status = 0x%x\n",
			ret, priv->status);
		goto free_dbuf;
	}

	if (priv->resp > output_size) {
		dev_err(priv->client.dev, "SDOS output %u exceeds kernel buffer %u\n",
			priv->resp, output_size);
		ret = -EIO;
		goto free_dbuf;
	}

	memcpy(req->dst, d_buf, priv->resp);
	req->dst_len = priv->resp;

free_dbuf:
	stratix10_svc_free_memory(priv->chan, d_buf);
free_sbuf:
	stratix10_svc_free_memory(priv->chan, s_buf);
unlock:
	mutex_unlock(&priv->lock);

	return ret;
}

/**
 * fcs_read_version_from_atf() - query the Arm Trusted Firmware build version
 * Send the ATF version command to the SDM and cache the result in @priv.
 *
 * Return: 0 on success, negative errno on failure.
 */
static int fcs_read_version_from_atf(struct socfpga_fcs_priv *priv)
{
	int ret;

	ret = fcs_svc_send_request(priv, FCS_DEV_ATF_VERSION,
				   SVC_FCS_REQUEST_TIMEOUT_MS, NULL);
	if (ret) {
		dev_err(priv->client.dev,
			"Failed to send the cmd=%d,ret=%d\n",
			FCS_DEV_ATF_VERSION, ret);
		goto svc_done;
	}

	if (priv->status) {
		ret = -EIO;
		dev_err(priv->client.dev,
			"Mailbox error, Failed to read ATF version ret: %d\n", ret);
	}

svc_done:
	stratix10_svc_done(priv->chan);

	return ret;
}

/**
 * fcs_kref_release() - free the FCS state when the last reference is dropped
 * @kref: reference counter embedded in the FCS state
 */
static void fcs_kref_release(struct kref *kref)
{
	struct socfpga_fcs_priv *priv =
		container_of(kref, struct socfpga_fcs_priv, refcount);

	if (priv->chan) {
		if (priv->session_opened) {
			int ret;

			mutex_lock(&priv->lock);
			ret = fcs_close_session_locked(priv);
			mutex_unlock(&priv->lock);

			if (ret)
				dev_err(priv->client.dev,
					"Failed to close FCS service session,ret=%d\n", ret);
		}

		stratix10_svc_remove_async_client(priv->chan);
		stratix10_svc_free_channel(priv->chan);
	}

	mutex_destroy(&priv->lock);
	kfree(priv);
}

/**
 * fcs_get() - take a reference on the FCS state
 * @priv: state returned by fcs_init()

 */
void fcs_get(struct socfpga_fcs_priv *priv)
{
	kref_get(&priv->refcount);
}

/**
 * fcs_put() - drop a reference on the FCS state
 * @priv: state returned by fcs_init()
 */
void fcs_put(struct socfpga_fcs_priv *priv)
{
	kref_put(&priv->refcount, fcs_kref_release);
}

/**
 * fcs_mark_removed() - refuse further operations after the device is gone
 * @priv: state returned by fcs_init()
 */
void fcs_mark_removed(struct socfpga_fcs_priv *priv)
{
	mutex_lock(&priv->lock);
	priv->removed = true;

	if (priv->session_opened)
		fcs_close_session_locked(priv);

	if (priv->chan)	{
		stratix10_svc_remove_async_client(priv->chan);
		stratix10_svc_free_channel(priv->chan);
		priv->chan = NULL;
	}

	mutex_unlock(&priv->lock);
}

/**
 * fcs_init() - allocate and initialise the FCS private state
 * @dev: pointer to fcs device

 *
 * Return: the new state, or an ERR_PTR on failure (which may be
 *         -EPROBE_DEFER from the service layer).
 */
struct socfpga_fcs_priv *fcs_init(struct device *dev)
{
	struct socfpga_fcs_priv *priv;
	int ret;

	priv = kzalloc_obj(*priv);
	if (!priv)
		return ERR_PTR(-ENOMEM);

	kref_init(&priv->refcount);
	mutex_init(&priv->lock);

	/* kzalloc() already cleared client.receive_cb. */
	priv->client.dev = dev;
	priv->client.priv = priv;

	priv->chan = stratix10_svc_request_channel_byname(&priv->client,
							  SVC_CLIENT_FCS);
	if (IS_ERR(priv->chan)) {
		dev_err(dev, "couldn't get service channel %s\n", SVC_CLIENT_FCS);
		ret = PTR_ERR(priv->chan);
		goto err_free;
	}

	ret = stratix10_svc_add_async_client(priv->chan, true);
	if (ret) {
		dev_err(dev, "Failed to add async client\n");
		stratix10_svc_free_channel(priv->chan);
		goto err_free;
	}

	init_completion(&priv->completion);

	/*
	 * Version query failure is non-fatal; sysfs reports -ENODATA.
	 */
	fcs_read_version_from_atf(priv);

	return priv;

err_free:
	mutex_destroy(&priv->lock);
	kfree(priv);

	return ERR_PTR(ret);
}
