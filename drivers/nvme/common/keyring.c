// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2023 Hannes Reinecke, SUSE Labs
 */

#include <linux/module.h>
#include <linux/seq_file.h>
#include <linux/key-type.h>
#include <keys/user-type.h>
#include <linux/nvme.h>
#include <linux/nvme-tcp.h>
#include <linux/nvme-keyring.h>

static struct key *nvme_keyring;

key_serial_t nvme_keyring_id(void)
{
	return nvme_keyring->serial;
}
EXPORT_SYMBOL_GPL(nvme_keyring_id);

/**
 * nvme_tls_psk_refresh - Refresh TLS PSK
 * @keyring: Keyring holding the TLS PSK
 * @hostnqn: Host NQN to use
 * @subnqn: Subsystem NQN to use
 * @hmac_id: Hash function identifier
 * @data: TLS PSK key material
 * @data_len: Length of @data
 * @digest: TLS PSK digest
 *
 * Refresh a generated version 1 TLS PSK with the identity generated
 * from @hmac_id, @hostnqn, @subnqn, and @digest in the keyring given
 * by @keyring.
 *
 * Returns the updated key success or an error pointer otherwise.
 */
struct key *nvme_tls_psk_refresh(struct key *keyring,
		const char *hostnqn, const char *subnqn, u8 hmac_id,
		u8 *data, size_t data_len, const char *digest)
{
	struct key *key = ERR_PTR(-ENOKEY);
#if IS_ENABLED(CONFIG_NVME_KEYTYPE_PSK)
	key_perm_t keyperm =
		KEY_POS_SEARCH | KEY_POS_VIEW | KEY_POS_READ |
		KEY_POS_WRITE | KEY_POS_LINK | KEY_POS_SETATTR |
		KEY_USR_SEARCH | KEY_USR_VIEW | KEY_USR_READ;
	char *identity;
	key_ref_t keyref;
	key_serial_t keyring_id;

	if (!hostnqn || !subnqn || !data || !data_len)
		return ERR_PTR(-EINVAL);

	identity = kasprintf(GFP_KERNEL, "NVMe1G%02d %s %s %s",
		 hmac_id, hostnqn, subnqn, digest);
	if (!identity)
		return ERR_PTR(-ENOMEM);

	if (!keyring)
		keyring = nvme_keyring;
	keyring_id = key_serial(keyring);
	pr_debug("keyring %x refresh tls psk '%s'\n",
		 keyring_id, identity);
	keyref = key_create_or_update(make_key_ref(keyring, true),
				"psk", identity, data, data_len,
				keyperm, KEY_ALLOC_NOT_IN_QUOTA |
				      KEY_ALLOC_BUILT_IN |
				      KEY_ALLOC_BYPASS_RESTRICTION);
	if (IS_ERR(keyref)) {
		pr_debug("refresh tls psk '%s' failed, error %ld\n",
			 identity, PTR_ERR(keyref));
		kfree(identity);
		return ERR_PTR(-ENOKEY);
	}
	kfree(identity);
	/*
	 * Set the default timeout to 1 hour
	 * as suggested in TP8018.
	 */
	key = key_ref_to_ptr(keyref);
	key_set_timeout(key, 3600);
#endif
	return key;
}
EXPORT_SYMBOL_GPL(nvme_tls_psk_refresh);

#if IS_ENABLED(CONFIG_NVME_KEYTYPE_PSK)
/*
 * NVMe PSK priority list
 *
 * 'Retained' PSKs (ie 'generated == false') should be preferred to 'generated'
 * PSKs, PSKs with hash (psk_ver 1) should be preferred to PSKs without hash
 * (psk_ver 0), and SHA-384 should be preferred to SHA-256.
 */
static struct nvme_tls_psk_priority_list {
	bool generated;
	u8 psk_ver;
	enum nvme_tcp_tls_cipher cipher;
} nvme_tls_psk_prio[] = {
	{ .generated = false,
	  .psk_ver = 1,
	  .cipher = NVME_TCP_TLS_CIPHER_SHA384, },
	{ .generated = false,
	  .psk_ver = 1,
	  .cipher = NVME_TCP_TLS_CIPHER_SHA256, },
	{ .generated = false,
	  .psk_ver = 0,
	  .cipher = NVME_TCP_TLS_CIPHER_SHA384, },
	{ .generated = false,
	  .psk_ver = 0,
	  .cipher = NVME_TCP_TLS_CIPHER_SHA256, },
	{ .generated = true,
	  .psk_ver = 1,
	  .cipher = NVME_TCP_TLS_CIPHER_SHA384, },
	{ .generated = true,
	  .psk_ver = 1,
	  .cipher = NVME_TCP_TLS_CIPHER_SHA256, },
	{ .generated = true,
	  .psk_ver = 0,
	  .cipher = NVME_TCP_TLS_CIPHER_SHA384, },
	{ .generated = true,
	  .psk_ver = 0,
	  .cipher = NVME_TCP_TLS_CIPHER_SHA256, },
};
#endif

/*
 * nvme_tls_psk_default - Select the preferred PSK to use for TLS ClientHello
 * @keyring: Keyring to use for key lookup
 * @hostnqn: Host NQN of the NVME TLS connection
 * @subnqn: Subsystem NQN of the NVME TLS connection
 *
 * Looks up the preferred PSK in keyring @keyring for the @hostnqn and @subnqn
 * combination to be used for the TLC ClientHello.
 * The preferred PSK is the first matching PSK from the nvme_tls_psk_prio
 * array.
 *
 * Returns: the key serial number of the preferred PSK or 0 if no matchine
 * PSK was found.
 */
key_serial_t nvme_tls_psk_default(struct key *keyring,
		const char *hostnqn, const char *subnqn)
{
#if IS_ENABLED(CONFIG_NVME_KEYTYPE_PSK)
	struct key *tls_key;
	key_serial_t tls_key_id;
	int prio;
	if (!keyring)
		keyring = nvme_keyring;

	for (prio = 0; prio < ARRAY_SIZE(nvme_tls_psk_prio); prio++) {
		bool generated = nvme_tls_psk_prio[prio].generated;
		u8 ver = nvme_tls_psk_prio[prio].psk_ver;
		enum nvme_tcp_tls_cipher cipher = nvme_tls_psk_prio[prio].cipher;

		tls_key = nvme_tls_psk_lookup(keyring, hostnqn, subnqn,
					      cipher, ver, generated);
		if (!IS_ERR(tls_key)) {
			tls_key_id = tls_key->serial;
			key_put(tls_key);
			return tls_key_id;
		}
	}
#endif
	return 0;
}
EXPORT_SYMBOL_GPL(nvme_tls_psk_default);

/**
 * nvme_dhchap_psk_create - Create DH-HMAC-CHAP key
 * @data: Key data
 * @data_len: Length of @data
 *
 * Creates a new DH-HMAC-CHAP key in the default .nvme keyring
 * with a random UUID as the key identity.
 * Returns the new key or an error pointer on failure.
 */
struct key *nvme_dhchap_psk_create(const char *data, size_t data_len)
{
	struct key *key = ERR_PTR(-ENOKEY);
#if IS_ENABLED(CONFIG_NVME_KEYTYPE_DHCHAP)
	key_perm_t keyperm =
		KEY_POS_SEARCH | KEY_POS_VIEW | KEY_POS_READ |
		KEY_POS_WRITE | KEY_POS_LINK | KEY_POS_SETATTR |
		KEY_USR_SEARCH | KEY_USR_VIEW | KEY_USR_READ;
	char *identity;
	key_ref_t keyref;
	uuid_t key_uuid;

	if (data == NULL || !data_len)
		return ERR_PTR(-EINVAL);

	generate_random_uuid(key_uuid.b);
	identity = kasprintf(GFP_KERNEL, "%pU", &key_uuid);
	if (!identity)
		return ERR_PTR(-ENOMEM);

	pr_debug("generate dhchap psk '%s'\n", identity);
	keyref = key_create(make_key_ref(nvme_keyring, true),
			    "dhchap", identity, data, data_len,
			    keyperm, KEY_ALLOC_NOT_IN_QUOTA |
			    KEY_ALLOC_BUILT_IN |
			    KEY_ALLOC_BYPASS_RESTRICTION);
	if (IS_ERR(keyref)) {
		pr_warn("refresh dhchap psk '%s' failed, error %ld\n",
			identity, PTR_ERR(keyref));
		kfree(identity);
		return ERR_CAST(keyref);
	}
	key = key_ref_to_ptr(keyref);
	pr_debug("generated dhchap psk %08x\n", key_serial(key));
	kfree(identity);
#endif
	return key;
}
EXPORT_SYMBOL_GPL(nvme_dhchap_psk_create);

int nvme_validate_keyring(struct key *key)
{
	int ret;

	if (!key)
		return -ENOKEY;
	down_read(&key->sem);
	ret = key_validate(key);
	if (!ret && key->type != &key_type_keyring)
		ret = -EKEYREJECTED;
	up_read(&key->sem);
	return ret;
}
EXPORT_SYMBOL_GPL(nvme_validate_keyring);

static int __init nvme_keyring_init(void)
{
	nvme_keyring = keyring_alloc(".nvme",
				     GLOBAL_ROOT_UID, GLOBAL_ROOT_GID,
				     current_cred(),
				     (KEY_POS_ALL & ~KEY_POS_SETATTR) |
				     (KEY_USR_ALL & ~KEY_USR_SETATTR),
				     KEY_ALLOC_NOT_IN_QUOTA, NULL, NULL);
	if (IS_ERR(nvme_keyring))
		return PTR_ERR(nvme_keyring);

	return 0;
}

static void __exit nvme_keyring_exit(void)
{
	key_revoke(nvme_keyring);
	key_put(nvme_keyring);
}

MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("Hannes Reinecke <hare@suse.de>");
MODULE_DESCRIPTION("NVMe Keyring implementation");
module_init(nvme_keyring_init);
module_exit(nvme_keyring_exit);
