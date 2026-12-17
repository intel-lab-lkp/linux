// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2010 IBM Corporation
 * Copyright (c) 2019-2021, Linaro Limited
 * Copyright (C) 2026 Opinsys Oy
 *
 * See Documentation/security/keys/trusted-encrypted.rst
 */

#include <keys/user-type.h>
#include <keys/trusted-type.h>
#include <keys/trusted_tee.h>
#include <keys/trusted_caam.h>
#include <keys/trusted_dcp.h>
#include <keys/trusted_tpm.h>
#include <keys/trusted_pkwm.h>
#include <linux/capability.h>
#include <linux/err.h>
#include <linux/hex.h>
#include <linux/init.h>
#include <linux/key-type.h>
#include <linux/module.h>
#include <linux/parser.h>
#include <linux/random.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>
#include <linux/static_call.h>
#include <linux/string.h>
#include <linux/uaccess.h>

static char *trusted_rng = "default";
module_param_named(rng, trusted_rng, charp, 0);
MODULE_PARM_DESC(rng, "Select trusted key RNG");

#ifdef CONFIG_TRUSTED_KEYS_DEBUG
bool trusted_debug;
module_param_named(debug, trusted_debug, bool, 0);
MODULE_PARM_DESC(debug, "Enable trusted keys debug traces (default: 0)");
#endif

static char *trusted_key_source;
module_param_named(source, trusted_key_source, charp, 0);
MODULE_PARM_DESC(source, "Select trusted keys source (tpm, tee, caam, dcp or pkwm)");

static const struct trusted_key_source trusted_key_sources[] = {
#if defined(CONFIG_TRUSTED_KEYS_TPM)
	{ "tpm", &trusted_key_tpm_ops },
#endif
#if defined(CONFIG_TRUSTED_KEYS_TEE)
	{ "tee", &trusted_key_tee_ops },
#endif
#if defined(CONFIG_TRUSTED_KEYS_CAAM)
	{ "caam", &trusted_key_caam_ops },
#endif
#if defined(CONFIG_TRUSTED_KEYS_DCP)
	{ "dcp", &dcp_trusted_key_ops },
#endif
#if defined(CONFIG_TRUSTED_KEYS_PKWM)
	{ "pkwm", &pkwm_trusted_key_ops },
#endif
};

DEFINE_STATIC_CALL_NULL(trusted_key_seal, *trusted_key_sources[0].ops->seal);
DEFINE_STATIC_CALL_NULL(trusted_key_unseal,
			*trusted_key_sources[0].ops->unseal);
DEFINE_STATIC_CALL_NULL(trusted_key_get_random,
			*trusted_key_sources[0].ops->get_random);
static void (*trusted_key_exit)(void);
static unsigned char migratable __ro_after_init;
static unsigned int max_blob_size __ro_after_init;

enum {
	OPT_ERR,
	OPT_NEW,
	OPT_LOAD,
	OPT_UPDATE,
};

static const match_table_t key_tokens = {
	{ OPT_NEW, "new" },
	{ OPT_LOAD, "load" },
	{ OPT_UPDATE, "update" },
	{ OPT_ERR, NULL },
};

/*
 * datablob_parse - parse the keyctl data and allocate the payload
 *
 * Size the payload for a loaded blob. Return the command on success,
 * otherwise a negative errno.
 */
static int datablob_parse(char **datablob, struct key *key,
			  const struct trusted_key_payload *old,
			  struct trusted_key_payload **payload)
{
	substring_t args[MAX_OPT_ARGS];
	unsigned int key_len = 0, blob_len = 0;
	unsigned int blob_size;
	int key_cmd, ret;
	char *c;

	/* main command */
	c = strsep(datablob, " \t");
	if (!c)
		return -EINVAL;
	key_cmd = match_token(c, key_tokens, args);
	if (old && key_cmd != OPT_UPDATE)
		return -EINVAL;

	switch (key_cmd) {
	case OPT_NEW:
		/* first argument is key size */
		c = strsep(datablob, " \t");
		if (!c || kstrtouint(c, 10, &key_len) ||
		    key_len < MIN_KEY_SIZE || key_len > MAX_KEY_SIZE)
			return -EINVAL;
		break;
	case OPT_LOAD:
		/* first argument is sealed blob */
		c = strsep(datablob, " \t");
		if (!c)
			return -EINVAL;
		blob_len = strlen(c) / 2;
		if (blob_len > max_blob_size)
			return -EINVAL;
		break;
	case OPT_UPDATE:
		if (!old)
			return -EINVAL;
		break;
	default:
		return -EINVAL;
	}

	blob_size = old ? old->blob_size : max(blob_len, MAX_BLOB_SIZE);
	if (!old) {
		ret = key_payload_reserve(key, struct_size_t(struct trusted_key_payload,
							     blob, blob_size));
		if (ret)
			return ret;
	}
	struct trusted_key_payload *p __free(kfree_sensitive) =
		kzalloc_flex(*p, blob, blob_size);
	if (!p)
		return -ENOMEM;

	p->blob_size = blob_size;
	p->migratable = old ? old->migratable : migratable;
	p->key_len = old ? old->key_len : key_len;
	p->blob_len = blob_len;
	if (old)
		memcpy(p->key, old->key, old->key_len);
	else if (key_cmd == OPT_LOAD && hex2bin(p->blob, c, blob_len))
		return -EINVAL;

	*payload = no_free_ptr(p);
	return key_cmd;
}

static int trusted_set_payload(struct key *key, struct key_preparsed_payload *prep,
			       const struct trusted_key_payload *old)
{
	struct trusted_key_payload *payload __free(kfree_sensitive) = NULL;
	size_t datalen = prep->datalen;
	int key_cmd, ret;

	if (datalen == 0 || datalen > 32767 || !prep->data)
		return -EINVAL;

	char *data __free(kfree_sensitive) = kmemdup_nul(prep->data, datalen, GFP_KERNEL);
	char *datablob = data;

	if (!data)
		return -ENOMEM;
	key_cmd = datablob_parse(&datablob, key, old, &payload);
	if (key_cmd < 0)
		return key_cmd;

	dump_payload(payload);

	if (key_cmd == OPT_NEW) {
		ret = static_call(trusted_key_get_random)(payload->key, payload->key_len);
		if (ret < 0)
			return ret;
		if (ret != payload->key_len) {
			pr_info("key_create failed (%d)\n", ret);
			return -EIO;
		}
	}

	if (key_cmd == OPT_LOAD) {
		ret = static_call(trusted_key_unseal)(payload, datablob);
		dump_payload(payload);
		if (ret < 0)
			pr_info("key_unseal failed (%d)\n", ret);
	} else {
		ret = static_call(trusted_key_seal)(payload, datablob);
		if (ret < 0)
			pr_info("key_seal failed (%d)\n", ret);
	}
	if (ret)
		return ret;
	rcu_assign_keypointer(key, no_free_ptr(payload));
	return 0;
}

static int trusted_instantiate(struct key *key, struct key_preparsed_payload *prep)
{
	return trusted_set_payload(key, prep, NULL);
}

static void trusted_rcu_free(struct rcu_head *rcu)
{
	struct trusted_key_payload *p;

	p = container_of(rcu, struct trusted_key_payload, rcu);
	kfree_sensitive(p);
}

/*
 * trusted_update - reseal an existing key with new PCR values
 */
static int trusted_update(struct key *key, struct key_preparsed_payload *prep)
{
	struct trusted_key_payload *p;
	int ret;

	if (key_is_negative(key))
		return -ENOKEY;
	p = key->payload.data[0];
	if (p->has_policy)
		return -EOPNOTSUPP;
	if (!p->migratable)
		return -EPERM;

	dump_payload(p);
	ret = trusted_set_payload(key, prep, p);
	if (!ret)
		call_rcu(&p->rcu, trusted_rcu_free);
	return ret;
}

/*
 * trusted_read - copy the sealed blob data to userspace in hex.
 * On success, return to userspace the trusted key datablob size.
 */
static long trusted_read(const struct key *key, char *buffer,
			 size_t buflen)
{
	const struct trusted_key_payload *p;
	char *bufp;
	int i;

	p = dereference_key_locked(key);
	if (!p)
		return -EINVAL;

	if (buffer && buflen >= 2 * p->blob_len) {
		bufp = buffer;
		for (i = 0; i < p->blob_len; i++)
			bufp = hex_byte_pack(bufp, p->blob[i]);
	}
	return 2 * p->blob_len;
}

/*
 * trusted_destroy - clear and free the key's payload
 */
static void trusted_destroy(struct key *key)
{
	kfree_sensitive(key->payload.data[0]);
}

struct key_type key_type_trusted = {
	.name = "trusted",
	.instantiate = trusted_instantiate,
	.update = trusted_update,
	.destroy = trusted_destroy,
	.describe = user_describe,
	.read = trusted_read,
};
EXPORT_SYMBOL_GPL(key_type_trusted);

static int kernel_get_random(unsigned char *key, size_t key_len)
{
	return get_random_bytes_wait(key, key_len) ?: key_len;
}

static int __init init_trusted(void)
{
	int (*get_random)(unsigned char *key, size_t key_len);
	int i, ret = 0;

	for (i = 0; i < ARRAY_SIZE(trusted_key_sources); i++) {
		if (trusted_key_source &&
		    strncmp(trusted_key_source, trusted_key_sources[i].name,
			    strlen(trusted_key_sources[i].name)))
			continue;

		/*
		 * We always support trusted.rng="kernel" and "default" as
		 * well as trusted.rng=$trusted.source if the trust source
		 * defines its own get_random callback.
		 */
		get_random = trusted_key_sources[i].ops->get_random;
		if (trusted_rng && strcmp(trusted_rng, "default")) {
			if (!strcmp(trusted_rng, "kernel")) {
				get_random = kernel_get_random;
			} else if (strcmp(trusted_rng, trusted_key_sources[i].name) ||
				   !get_random) {
				pr_warn("Unsupported RNG. Supported: kernel");
				if (get_random)
					pr_cont(", %s", trusted_key_sources[i].name);
				pr_cont(", default\n");
				return -EINVAL;
			}
		}

		if (!get_random)
			get_random = kernel_get_random;

		static_call_update(trusted_key_seal, trusted_key_sources[i].ops->seal);
		static_call_update(trusted_key_unseal, trusted_key_sources[i].ops->unseal);
		static_call_update(trusted_key_get_random, get_random);
		migratable = trusted_key_sources[i].ops->migratable;
		max_blob_size = trusted_key_sources[i].ops->max_blob_size ?:
				MAX_BLOB_SIZE;

		ret = trusted_key_sources[i].ops->init();
		if (!ret) {
			trusted_key_exit = trusted_key_sources[i].ops->exit;
		} else {
			static_call_update(trusted_key_seal, NULL);
			static_call_update(trusted_key_unseal, NULL);
			static_call_update(trusted_key_get_random, NULL);
			migratable = 0;
		}

		if (!ret || ret != -ENODEV)
			break;
	}

	/*
	 * encrypted_keys.ko depends on successful load of this module even if
	 * trusted key implementation is not found.
	 */
	if (ret == -ENODEV)
		return 0;

	return ret;
}

static void __exit cleanup_trusted(void)
{
	if (trusted_key_exit)
		(*trusted_key_exit)();
	rcu_barrier();
}

late_initcall(init_trusted);
module_exit(cleanup_trusted);

MODULE_DESCRIPTION("Trusted Key type");
MODULE_LICENSE("GPL");
