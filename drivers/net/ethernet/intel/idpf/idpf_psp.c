// SPDX-License-Identifier: GPL-2.0-only

#include <net/psp.h>

#include "idpf_psp.h"
#include "idpf_psp_virtchnl.h"

/**
 * idpf_psp_negotiate_caps - Negotiate the crypto and PSP capabilities
 * @adapter: private data struct
 *
 * Query the crypto and PSP capabilities granted by the CP, check that they
 * cover what the driver implements and apply the negotiated values. Must only
 * be called if VIRTCHNL2_CAP_CRYPTO was negotiated.
 *
 * Return: 0 if PSP offload can be used, negative error code otherwise.
 */
static int idpf_psp_negotiate_caps(struct idpf_adapter *adapter)
{
	struct virtchnl2_crypto_get_caps crypto_caps = { };
	struct virtchnl2_psp_get_caps psp_caps = { };
	struct device *dev = &adapter->pdev->dev;
	u32 caps, sadb_entries;
	int err;

	err = idpf_send_get_crypto_caps(adapter, &crypto_caps);
	if (err)
		return err;

	if (!(le32_to_cpu(crypto_caps.crypto_caps) & VIRTCHNL2_CAP_CRYPTO_PSP)) {
		dev_notice(dev, "PSP crypto offload not granted by CP\n");
		return -EOPNOTSUPP;
	}

	if (crypto_caps.saidx_width != IDPF_PSP_SAIDX_WIDTH_21 &&
	    crypto_caps.saidx_width != IDPF_PSP_SAIDX_WIDTH_26) {
		dev_err(dev, "Unsupported PSP SA index width %u\n",
			crypto_caps.saidx_width);
		return -EOPNOTSUPP;
	}

	sadb_entries = le32_to_cpu(crypto_caps.num_sadb_entries);
	if (!sadb_entries) {
		dev_notice(dev, "No PSP SADB entries granted by CP\n");
		return -EOPNOTSUPP;
	}

	/* The SA indexes of all the SADB entries must fit in the width */
	if (sadb_entries > BIT(crypto_caps.saidx_width)) {
		dev_err(dev, "%u PSP SADB entries don't fit in %u bit SA indexes\n",
			sadb_entries, crypto_caps.saidx_width);
		return -EOPNOTSUPP;
	}

	err = idpf_send_get_psp_caps(adapter, &psp_caps);
	if (err)
		return err;

	/* The driver only allocates and inserts PSP version 0 keys */
	caps = le32_to_cpu(psp_caps.psp_caps);
	if (!(caps & VIRTCHNL2_CAP_PSP_PROTO_V0)) {
		dev_notice(dev, "PSP version 0 keys not granted by CP\n");
		return -EOPNOTSUPP;
	}

	adapter->psp.psp_caps = caps;
	adapter->psp.sadb_entries = sadb_entries;
	adapter->psp.saidx_width = crypto_caps.saidx_width;

	return 0;
}

/**
 * idpf_psp_init - Initialize PSP offload
 * @adapter: private data struct
 *
 * Called on each core init, including after a hard reset: PSP offload is
 * negotiated again, the CP may grant different capabilities. PSP offload uses
 * the virtchnl2 crypto offload API: if VIRTCHNL2_CAP_CRYPTO was not granted or
 * the negotiation fails, PSP stays disabled for the adapter instead of failing
 * the core init, see idpf_is_psp_ena().
 */
void idpf_psp_init(struct idpf_adapter *adapter)
{
	struct idpf_adapter_psp *psp = &adapter->psp;
	struct device *dev = &adapter->pdev->dev;
	int err;

	WRITE_ONCE(psp->enabled, false);

	if (!idpf_is_cap_ena(adapter, IDPF_OTHER_CAPS, VIRTCHNL2_CAP_CRYPTO)) {
		dev_notice(dev, "PSP disabled, crypto capability not granted\n");
		return;
	}

	err = idpf_psp_negotiate_caps(adapter);
	if (err) {
		dev_warn(dev, "PSP disabled, capability negotiation failed: %d\n",
			 err);
		return;
	}

	/* Initialized the first time PSP is negotiated */
	if (!psp->initialized) {
		spin_lock_init(&psp->del_lock);
		INIT_LIST_HEAD(&psp->del_list);
		psp->initialized = true;
	}

	/* Under del_lock: a late deletion reply may be handled meanwhile */
	spin_lock_bh(&psp->del_lock);
	psp->del_in_flight = false;
	psp->del_late = 0;
	atomic_set(&psp->keys_removed, 0);
	atomic_set(&psp->keys_lost, 0);
	spin_unlock_bh(&psp->del_lock);

	/* The next PSP device starts at generation 0, the master keys of the
	 * CP are learned again
	 */
	psp->generation = 0;
	psp->cp_gen_valid = false;

	/* Nor does it report the last statistics of the previous one */
	memset(&psp->stats, 0, sizeof(psp->stats));

	/* The counters cover the time since the core init */
	atomic_set(&psp->keys_allocated, 0);
	atomic_set(&psp->del_retries, 0);

	WRITE_ONCE(psp->enabled, true);
}

/**
 * idpf_psp_tx_key_alloc - Allocate the state of a PSP TX key
 *
 * Return: the TX key with a reference, NULL if it couldn't be allocated.
 */
struct idpf_psp_tx_key *idpf_psp_tx_key_alloc(void)
{
	struct idpf_psp_tx_key *key;

	key = kzalloc_obj(*key);
	if (!key)
		return NULL;

	kref_init(&key->ref);
	spin_lock_init(&key->lock);
	key->idx = IDPF_PSP_IDX_IN_PROG;
	key->hw_idx = IDPF_PSP_IDX_NONE;
	INIT_LIST_HEAD(&key->del_node);

	return key;
}

/**
 * idpf_psp_tx_key_free - Free the state of a PSP TX key
 * @ref: reference count of the TX key
 */
static void idpf_psp_tx_key_free(struct kref *ref)
{
	struct idpf_psp_tx_key *key = container_of(ref, struct idpf_psp_tx_key,
						   ref);

	/* The TX path may still read the SA index of the key */
	kfree_rcu(key, rcu);
}

/**
 * idpf_psp_tx_key_get - Get a reference on a PSP TX key
 * @key: the TX key
 */
void idpf_psp_tx_key_get(struct idpf_psp_tx_key *key)
{
	kref_get(&key->ref);
}

/**
 * idpf_psp_tx_key_put - Release a reference on a PSP TX key
 * @key: the TX key
 */
void idpf_psp_tx_key_put(struct idpf_psp_tx_key *key)
{
	kref_put(&key->ref, idpf_psp_tx_key_free);
}

/**
 * idpf_psp_queue_delete - Queue the deletion of the SA index of a TX key
 * @adapter: private data struct
 * @key: the TX key, whose hw_idx is the SA index to delete
 *
 * The deletion requests are sent by the PSP work, which releases the
 * reference taken on @key once the SA index was deleted, see
 * idpf_send_delete_psp_keys(). No deletion is queued during a reset or
 * remove: the SADB is flushed by the reset, and by the function reset on
 * remove.
 */
void idpf_psp_queue_delete(struct idpf_adapter *adapter,
			   struct idpf_psp_tx_key *key)
{
	struct idpf_adapter_psp *psp = &adapter->psp;

	if (idpf_is_reset_in_prog(adapter) ||
	    test_bit(IDPF_REMOVE_IN_PROG, adapter->flags))
		return;

	idpf_psp_tx_key_get(key);
	spin_lock_bh(&psp->del_lock);
	list_add_tail(&key->del_node, &psp->del_list);
	spin_unlock_bh(&psp->del_lock);
}

/**
 * idpf_psp_set_config - Set the PSP device configuration
 * @psd: PSP device
 * @conf: new configuration
 * @extack: netlink extended ack for error reporting
 *
 * The configuration is applied by the PSP core. The CP has no command to
 * enable or disable the PSP RX processing: the HW decrypts the PSP packets
 * whatever the configuration, so the RX datapath must drop them while no PSP
 * version is enabled, instead of delivering them as plain UDP.
 *
 * Return: 0.
 */
static int idpf_psp_set_config(struct psp_dev *psd, struct psp_dev_config *conf,
			       struct netlink_ext_ack *extack)
{
	return 0;
}

/**
 * idpf_psp_gen_sync - Make the PSP device generation follow the CP
 * @adapter: private data struct
 * @psd: PSP device, locked
 * @cp_gen: master key generation reported by the CP
 *
 * The CP owns the two master keys which derive the RX keys. It rotates them
 * when the PSP device asks, see idpf_psp_key_rotate(), and on its own: a
 * function may not even be allowed to ask. It reports the generation of the
 * master key with each RX key, and the new one in its reply to a rotation
 * request.
 *
 * The PSP device generation advances when the master key generation of the CP
 * does, so that the generation which the PSP core gives to an association
 * identifies the master key of its RX key, whoever rotated the master keys.
 * It advances by one whatever the number of rotations of the CP: the PSP core
 * only compares generations, and a multiple of the 7 bit range of the PSP
 * device generation must not look like no rotation.
 *
 * Return: true if the PSP device generation advanced.
 */
static bool idpf_psp_gen_sync(struct idpf_adapter *adapter,
			      struct psp_dev *psd, u32 cp_gen)
{
	struct idpf_adapter_psp *psp = &adapter->psp;

	lockdep_assert_held(&psd->lock);

	if (!psp->cp_gen_valid) {
		psp->cp_gen = cp_gen;
		psp->cp_gen_valid = true;
		return false;
	}

	/* Not newer, e.g. an RX key of the master key already known */
	if ((s32)(cp_gen - psp->cp_gen) <= 0)
		return false;

	psp->cp_gen = cp_gen;
	psp->generation = (psp->generation + 1) & PSP_GEN_VALID_MASK;
	psd->generation = psp->generation;

	return true;
}

/**
 * idpf_psp_rx_spi_alloc - Allocate a PSP RX SPI and key
 * @psd: PSP device
 * @version: PSP version
 * @key: filled with the allocated SPI and key
 * @extack: netlink extended ack for error reporting
 *
 * Allocate one RX key with a synchronous VIRTCHNL2_OP_PSP_ALLOCATE_KEYS
 * request.
 *
 * The PSP core gave the generation of the PSP device to the association
 * before calling this op. If the CP rotated the master keys on its own since
 * the last RX key, that generation isn't the one of the master key of the new
 * RX key, whose packets would be dropped: fail with -EAGAIN. The generation of
 * the PSP device was updated, so the next allocation succeeds.
 * An RX key of a master key older than the one already known is refused.
 *
 * Return: 0 on success, negative error code on failure.
 */
static int idpf_psp_rx_spi_alloc(struct psp_dev *psd, u32 version,
				 struct psp_key_parsed *key,
				 struct netlink_ext_ack *extack)
{
	struct idpf_adapter *adapter = idpf_netdev_to_adapter(psd->main_netdev);
	struct idpf_psp_rx_key rx_key;
	u8 gen = psd->generation;
	int err;

	/* Only version 0 keys are allocated, see idpf_psp_register() */
	if (psp_key_size(version) != sizeof(rx_key.key)) {
		NL_SET_ERR_MSG_MOD(extack, "Unsupported PSP version");
		return -EOPNOTSUPP;
	}

	err = idpf_send_allocate_psp_key(adapter, &rx_key);
	if (err) {
		NL_SET_ERR_MSG_MOD(extack, "Failed to allocate RX SPI and key");
		return err;
	}

	idpf_psp_gen_sync(adapter, psd, rx_key.generation);
	if (rx_key.generation != adapter->psp.cp_gen) {
		memzero_explicit(&rx_key, sizeof(rx_key));
		NL_SET_ERR_MSG_MOD(extack, "PSP RX key of a stale master key");
		return -EIO;
	}

	if (psd->generation != gen) {
		memzero_explicit(&rx_key, sizeof(rx_key));
		NL_SET_ERR_MSG_MOD(extack, "PSP master keys rotated by CP, try again");
		return -EAGAIN;
	}

	key->spi = rx_key.spi;
	memcpy(key->key, rx_key.key, sizeof(rx_key.key));
	memzero_explicit(&rx_key, sizeof(rx_key));

	return 0;
}

/**
 * idpf_psp_key_rotate - Rotate the PSP master keys
 * @psd: PSP device
 * @extack: netlink extended ack for error reporting
 *
 * The PSP core suggests the next generation before calling this op. The
 * generation follows the master key generation of the CP instead, see
 * idpf_psp_gen_sync(). The rotation fails if the CP doesn't report a newer
 * master key generation than the one already known.
 *
 * If the request fails, the generation doesn't change. If it timed out, the CP
 * may still have rotated: the outcome is logged, see
 * idpf_psp_recv_late_reply(), and a rotation is handled as one that the CP did
 * on its own, see idpf_psp_rx_spi_alloc().
 *
 * Return: 0 on success, negative error code on failure.
 */
static int idpf_psp_key_rotate(struct psp_dev *psd,
			       struct netlink_ext_ack *extack)
{
	struct idpf_adapter *adapter = idpf_netdev_to_adapter(psd->main_netdev);
	struct idpf_adapter_psp *psp = &adapter->psp;
	bool known = psp->cp_gen_valid;
	u8 gen = psp->generation;
	u32 cp_gen;
	int err;

	psd->generation = gen;

	err = idpf_psp_rotation_request(adapter, &cp_gen);
	if (err) {
		if (err == -EOPNOTSUPP)
			NL_SET_ERR_MSG_MOD(extack, "PSP key rotation request not granted by CP");
		else
			NL_SET_ERR_MSG_MOD(extack, "PSP key rotation request failed");

		return err;
	}

	if (idpf_psp_gen_sync(adapter, psd, cp_gen))
		return 0;

	if (known) {
		NL_SET_ERR_MSG_MOD(extack, "PSP master key generation not advanced by CP");
		return -EIO;
	}

	/* The first master key generation that the CP reported, no RX key
	 * was allocated before: the rotation still starts a new generation
	 */
	psp->generation = (gen + 1) & PSP_GEN_VALID_MASK;
	psd->generation = psp->generation;

	return 0;
}

/**
 * idpf_psp_get_stats - Get the PSP device statistics
 * @psd: PSP device
 * @stats: statistics to fill in
 *
 * Read the PSP statistics with VIRTCHNL2_OP_GET_PSP_STATS. The
 * last statistics read are reported if they can't be read, e.g. during reset.
 * The CP only reports device-wide counters: they cover the PSP packets of the
 * whole device, not only the ones of this function.
 */
static void idpf_psp_get_stats(struct psp_dev *psd, struct psp_dev_stats *stats)
{
	struct idpf_adapter *adapter = idpf_netdev_to_adapter(psd->main_netdev);
	struct idpf_psp_dev_stats *cur = &adapter->psp.stats;
	struct virtchnl2_psp_global_stats_response resp;
	u32 supported;

	if (!idpf_send_get_psp_stats(adapter, &resp)) {
		supported = le32_to_cpu(resp.supported_stats);

		if (supported & VIRTCHNL2_PSP_STAT_COMMON) {
			const struct virtchnl2_psp_common_stats *cs =
				&resp.common_stats;

			cur->rx_packets = le64_to_cpu(cs->rx_decrypted_packets);
			cur->rx_bytes = le64_to_cpu(cs->rx_decrypted_bytes);
			cur->rx_auth_fail = le32_to_cpu(cs->rx_auth_failures);
			/* PSP spec: rx_error counts length/framing errors,
			 * rx_bad miscellaneous errors.
			 */
			cur->rx_error = le32_to_cpu(cs->rx_bad_packets);
			cur->rx_bad = le32_to_cpu(cs->rx_misc_errors);
			cur->tx_packets = le64_to_cpu(cs->tx_encrypted_packets);
			cur->tx_bytes = le64_to_cpu(cs->tx_encrypted_bytes);
			cur->tx_error = (u64)le32_to_cpu(cs->tx_misc_errors) +
					le32_to_cpu(cs->tx_bad_packets);
		}

		/* The stat groups are supported independently */
		if (supported & VIRTCHNL2_PSP_STAT_ADDON)
			cur->tx_inv_sa =
				le32_to_cpu(resp.addon_stats.tx_inv_sa_packets);
	}

	stats->rx_packets = cur->rx_packets;
	stats->rx_bytes = cur->rx_bytes;
	stats->rx_auth_fail = cur->rx_auth_fail;
	stats->rx_error = cur->rx_error;
	stats->rx_bad = cur->rx_bad;
	stats->tx_packets = cur->tx_packets;
	stats->tx_bytes = cur->tx_bytes;
	stats->tx_error = cur->tx_error + cur->tx_inv_sa;
}

/* PSP device operations, see idpf_psp_register() */
static struct psp_dev_ops idpf_psp_ops = {
	.set_config	= idpf_psp_set_config,
	.rx_spi_alloc	= idpf_psp_rx_spi_alloc,
	.key_rotate	= idpf_psp_key_rotate,
	.get_stats	= idpf_psp_get_stats,
};

/**
 * idpf_psp_register - Register the PSP device
 * @adapter: private data struct
 *
 * Register the PSP device of the first netdev if PSP offload was negotiated
 * and the netdev is registered.
 */
void idpf_psp_register(struct idpf_adapter *adapter)
{
	struct device *dev = &adapter->pdev->dev;
	struct psp_dev *psd;

	if (!idpf_is_psp_ena(adapter) || adapter->psp.psp_dev)
		return;

	if (!adapter->max_vports || !adapter->netdevs[0] ||
	    !test_bit(IDPF_VPORT_REG_NETDEV, adapter->vport_config[0]->flags))
		return;

	/* The driver only allocates and inserts PSP version 0 keys */
	adapter->psp.caps.versions = BIT(PSP_VERSION_HDR0_AES_GCM_128);

	psd = psp_dev_create(adapter->netdevs[0], &idpf_psp_ops,
			     &adapter->psp.caps, NULL);
	if (IS_ERR(psd)) {
		dev_err(dev, "PSP failed to register: %pe\n", psd);
		return;
	}

	adapter->psp.psp_dev = psd;
	dev_info(dev, "PSP Netlink device registered successfully: id=%u\n",
		 psd->id);
}

/**
 * idpf_psp_unregister - Unregister the PSP device
 * @adapter: private data struct
 *
 * The PSP core deletes the TX keys of all the associations, see
 * idpf_psp_tx_key_del().
 */
void idpf_psp_unregister(struct idpf_adapter *adapter)
{
	struct psp_dev *psd = adapter->psp.psp_dev;

	if (!psd)
		return;

	psp_dev_unregister(psd);
	adapter->psp.psp_dev = NULL;
}
