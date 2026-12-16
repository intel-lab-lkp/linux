// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2023 Hannes Reinecke, SUSE Labs
 */

#include <linux/module.h>
#include <linux/key-type.h>
#include <keys/user-type.h>
#include <linux/nvme.h>
#include <linux/nvme-keyring.h>

static bool nvme_tls_psk_match(const struct key *key,
		const struct key_match_data *match_data)
{
	const char *match_id;
	size_t match_len;

	if (!key->description) {
		pr_debug("%s: no key description\n", __func__);
		return false;
	}
	if (!match_data->raw_data) {
		pr_debug("%s: no match data\n", __func__);
		return false;
	}
	match_id = match_data->raw_data;
	match_len = strlen(match_id);
	pr_debug("%s: match '%s' '%s' len %zd\n",
		 __func__, match_id, key->description, match_len);
	return !memcmp(key->description, match_id, match_len);
}

static int nvme_tls_psk_match_preparse(struct key_match_data *match_data)
{
	match_data->lookup_type = KEYRING_SEARCH_LOOKUP_ITERATE;
	match_data->cmp = nvme_tls_psk_match;
	return 0;
}

static struct key_type nvme_tls_psk_key_type = {
	.name           = "psk",
	.flags          = KEY_TYPE_NET_DOMAIN,
	.preparse       = user_preparse,
	.free_preparse  = user_free_preparse,
	.match_preparse = nvme_tls_psk_match_preparse,
	.instantiate    = generic_key_instantiate,
	.revoke         = user_revoke,
	.destroy        = user_destroy,
	.describe       = user_describe,
	.read           = user_read,
};

struct key *nvme_tls_psk_lookup(struct key *keyring,
		const char *hostnqn, const char *subnqn,
		u8 hmac, u8 psk_ver, bool generated)
{
	char *identity;
	size_t identity_len = (NVMF_NQN_SIZE) * 2 + 11;
	key_ref_t keyref;
	key_serial_t keyring_id;

	if (!keyring)
		return ERR_PTR(-EINVAL);

	identity = kzalloc(identity_len, GFP_KERNEL);
	if (!identity)
		return ERR_PTR(-ENOMEM);

	snprintf(identity, identity_len, "NVMe%u%c%02u %s %s",
		 psk_ver, generated ? 'G' : 'R', hmac, hostnqn, subnqn);

	keyring_id = key_serial(keyring);
	pr_debug("keyring %x lookup tls psk '%s'\n",
		 keyring_id, identity);
	keyref = keyring_search(make_key_ref(keyring, true),
				&nvme_tls_psk_key_type,
				identity, false);
	if (IS_ERR(keyref)) {
		pr_debug("lookup tls psk '%s' failed, error %ld\n",
			 identity, PTR_ERR(keyref));
		kfree(identity);
		return ERR_PTR(-ENOKEY);
	}
	kfree(identity);

	return key_ref_to_ptr(keyref);
}
EXPORT_SYMBOL_GPL(nvme_tls_psk_lookup);

int nvme_tls_psk_validate_key(struct key *key)
{
	int ret = -ENOKEY;

	if (IS_ERR_OR_NULL(key))
		return ret;
	down_read(&key->sem);
	if (key_is_positive(key))
		ret = key_validate(key);
	/*
	 * Map EKEYEXPIRED to ENOKEY so as not
	 * to break TLS rekeying.
	 */
	if (ret == -EKEYEXPIRED)
		ret = -ENOKEY;
	if (!ret && key->type != &nvme_tls_psk_key_type)
		ret = -EKEYREJECTED;
	up_read(&key->sem);
	return ret;
}
EXPORT_SYMBOL_GPL(nvme_tls_psk_validate_key);

static int __init nvme_keytype_psk_init(void)
{
	return register_key_type(&nvme_tls_psk_key_type);
}

static void __exit nvme_keytype_psk_exit(void)
{
	unregister_key_type(&nvme_tls_psk_key_type);
}

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Hannes Reinecke <hare@suse.de>");
MODULE_DESCRIPTION("NVMe TLS PSK keytype implementation");
module_init(nvme_keytype_psk_init);
module_exit(nvme_keytype_psk_exit);
