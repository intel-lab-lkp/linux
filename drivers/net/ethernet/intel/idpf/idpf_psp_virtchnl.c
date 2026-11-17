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
