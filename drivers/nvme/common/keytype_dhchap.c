// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2023 Hannes Reinecke, SUSE Labs
 */

#include <linux/module.h>
#include <linux/crc32.h>
#include <linux/base64.h>
#include <linux/unaligned.h>
#include <linux/seq_file.h>
#include <linux/key-type.h>
#include <keys/user-type.h>
#include <linux/nvme.h>
#include <linux/nvme-tcp.h>
#include <linux/nvme-keyring.h>

/**
 * nvme_dhchap_psk_preparse - prepare DH-HMAC-CHAP key data
 * @prep: preparsed payload of the key data
 *
 * Decode the DH-HMAC-CHAP key data passed in @prep and
 * store the resulting binary data. The binary data includes
 * space for the CRC, the version, and the hmac identifier,
 * but the data length is just the key data without the CRC.
 * This allows the user to read the key data via the
 * 'user_read()' function. The additional 'version' ahd 'hmac'
 * data is used in the ->read() callback to generate the
 * base64 encoded key.
 */
static int nvme_dhchap_psk_preparse(struct key_preparsed_payload *prep)
{
	struct user_key_payload *upayload;
	size_t datalen = prep->datalen;
	int ret = -EINVAL, offset = 0;
	char *data, *p;
	u32 crc;
	u8 version, hmac;

	/* Limit the maximum size of a key to 1k to avoid overflow */
	if (!prep->data || prep->datalen < 10 || prep->datalen > 1024) {
		pr_debug("%s: Invalid key data length %zu\n",
			 __func__, prep->datalen);
		goto out_err;
	}
	data = kzalloc(prep->datalen + 1, GFP_KERNEL);
	if (!data) {
		ret = -ENOMEM;
		goto out_err;
	}
	memcpy(data, prep->data, prep->datalen);
	if (sscanf(data, "DHHC-%01hhu:%02hhu:%n",
		   &version, &hmac, &offset) != 2 || offset != 10) {
		pr_debug("%s: invalid key header\n", __func__);
		goto out_free_data;
	}

	if (version != 1 || hmac > 3) {
		pr_debug("%s: invalid key version\n", __func__);
		goto out_free_data;
	}

	/* skip header and final ':' character */
	if (offset > prep->datalen) {
		pr_debug("%s: invalid key data\n", __func__);
		goto out_free_data;
	}
	datalen = prep->datalen - offset;
	p = memchr(data + offset, ':', datalen);
	if (p) {
		*p = '\0';
		datalen = strlen(data);
		datalen -= offset;
	}

	/*
	 * payload is < key | version | hmac >
	 * base64 decode will always return less data
	 * than the encoded data, so allocating the size
	 * of the encoded data will be large enough.
	 */
	upayload = kzalloc(sizeof(*upayload) + datalen, GFP_KERNEL);
	if (!upayload) {
		ret = -ENOMEM;
		goto out_free_data;
	}

	/* decode the data */
	prep->payload.data[0] = upayload;
	ret = base64_decode(data + offset, datalen, upayload->data,
			    true, BASE64_STD);
	if (ret < 0) {
		pr_debug("%s: Failed to decode key\n", __func__);
		ret = -EINVAL;
		goto out_free_payload;
	}
	if (ret != 36 && ret != 52 && ret != 68) {
		pr_debug("%s: invalid decoded key size '%d'\n",
			 __func__, ret);
		ret = -EINVAL;
		goto out_free_payload;
	}
	ret -= 4;
	crc = ~crc32(~0, upayload->data, ret);
	if (get_unaligned_le32(upayload->data + ret) != crc) {
		/* CRC mismatch */
		pr_debug("%s: CRC mismatch for key\n", __func__);
		ret = -EKEYREJECTED;
		goto out_free_payload;
	}
	/* append version and hmac to the payload */
	upayload->data[ret + 4] = version;
	upayload->data[ret + 5] = hmac;
	upayload->datalen = ret;
	prep->quotalen = ret + 6;
	kfree_sensitive(data);
	return 0;
out_free_payload:
	kfree_sensitive(upayload);
out_free_data:
	kfree_sensitive(data);
out_err:
	prep->payload.data[0] = NULL;
	prep->quotalen = 0;
	return ret;
}

/**
 * nvme_dhchap_encoded_key_size - Size of the base64-encoded key
 * @size: size of the decoded key
 *
 * Returns the expected size of the key after base64 encoding
 * including 4 bytes of CRC.
 */
static inline int nvme_dhchap_encoded_key_size(int size)
{
	int keylen = -EINVAL;

	switch (size) {
	case 32:
		keylen = 48;
		break;
	case 48:
		keylen = 72;
		break;
	case 64:
		keylen = 92;
		break;
	default:
		break;
	}
	return keylen;
}

/**
 * nvme_dhchap_psk_read - read callback for dhchap key types
 * @key: key to read from
 * @buffer: buffer for the key contents
 * @buflen: length of @buffer
 *
 * Formats the DH-HMAC-CHAP key in base64-encoded form as
 * defined in the NVM Express TCP Transport Specification Rev 1.1,
 * Section 3.6.1.5 'PSK Interchange Format'. The payload of @key
 * is assumed to be of 'struct user_key_payload', with the data
 * consisting of the key data of length 'upayload->datalen', followed
 * by four bytes of CRC, one byte version, and one byte hmac fields.
 */
static long nvme_dhchap_psk_read(const struct key *key,
				 char *buffer, size_t buflen)
{
	const struct user_key_payload *upayload;
	size_t datalen, keylen;
	u8 version, hmac;
	long ret;

	upayload = user_key_payload_locked(key);
	/*
	 * Expected output string length:
	 * strlen("DHHC-") +
	 * version (= 1) +
	 * ':' (= 1) +
	 * hmac (= 2) +
	 * ':' (= 1) +
	 * encoded base64 key length +
	 * ':' (= 1)
	 */
	ret = nvme_dhchap_encoded_key_size(upayload->datalen);
	if (ret < 0)
		return ret;
	keylen = ret + 11;
	if (!buffer || !buflen)
		return keylen;
	else if (buflen < keylen)
		return keylen;

	memset(buffer, 0, buflen);
	version = upayload->data[upayload->datalen + 4];
	hmac = upayload->data[upayload->datalen + 5];
	ret = sprintf(buffer, "DHHC-%01hhu:%02hhu:", version, hmac);
	if (ret < 0)
		return -ENOKEY;
	/* Include the trailing CRC */
	datalen = upayload->datalen + 4;
	ret += base64_encode(upayload->data, datalen, buffer + ret,
			     true, BASE64_STD);
	buffer[ret] = ':';
	ret++;
	return ret;
}

static void nvme_dhchap_psk_free_payload_rcu(struct rcu_head *head)
{
	struct user_key_payload *payload;

	payload = container_of(head, struct user_key_payload, rcu);
	kfree_sensitive(payload);
}

/*
 * nvme_dhchap_psk_update - update DH-HMAC-CHAP key data
 * @key: key to update
 * @prep: preparsed payload of the new data
 *
 * Updates an DH-HMAC-CHAP key @key with the new key data
 * from @prep. Similar to user_update(), but using the
 * quotalen to reserve the payload.
 */
static int nvme_dhchap_psk_update(struct key *key, struct key_preparsed_payload *prep)
{
	struct user_key_payload *upayload = NULL;
	int ret;

	/* check the quota and attach the new data */
	ret = key_payload_reserve(key, prep->quotalen);
	if (ret < 0)
		return ret;

	/*
	 * The key data is the actual key material plus
	 * 4 bytes of CRC plus 1 byte version and 1 byte hmac.
	 * And we need to subtract these extra bytes in order
	 * for user_read() to just return the key material.
	 */
	key->datalen = prep->quotalen - 6;

	/* attach the new data, displacing the old */
	key->expiry = prep->expiry;
	if (key_is_positive(key))
		upayload = dereference_key_locked(key);
	rcu_assign_keypointer(key, prep->payload.data[0]);
	prep->payload.data[0] = NULL;

	if (upayload)
		call_rcu(&upayload->rcu, nvme_dhchap_psk_free_payload_rcu);
	return ret;
}

static struct key_type nvme_dhchap_psk_key_type = {
	.name           = "dhchap",
	.flags          = KEY_TYPE_NET_DOMAIN,
	.preparse       = nvme_dhchap_psk_preparse,
	.free_preparse  = user_free_preparse,
	.instantiate    = generic_key_instantiate,
	.update         = nvme_dhchap_psk_update,
	.revoke         = user_revoke,
	.destroy        = user_destroy,
	.describe       = user_describe,
	.read           = nvme_dhchap_psk_read,
};

/**
 * nvme_dhchap_validate_key - validate a DH-HMAC-CHAP key
 * @key: key to validate
 *
 * Checks if @key is safe to use and a valid DH-HMAC-CHAP key.
 * @key must be locked when calling this function.
 *
 * Returns: %true if @key is valid %false otherwise.
 */
int nvme_dhchap_validate_key(struct key *key)
{
	int ret;

	if (!key)
		return -ENOKEY;
	if (key_is_negative(key))
		ret = -EKEYREVOKED;
	else
		ret = key_validate(key);
	if (!ret && key->type != &nvme_dhchap_psk_key_type)
		ret = -EKEYREJECTED;
	return ret;
}
EXPORT_SYMBOL_GPL(nvme_dhchap_validate_key);

/**
 * nvme_dhchap_lookup_key - lookup a pre-provisioned DH-HMAC-CHAP key
 * @key_id: key serial of the key
 *
 * Looks up the key with serial @key_id and checks whether it is
 * a valid DH-HMAC-CHAP key.
 *
 * Returns the key with a reference held or an error pointer on failure.
 */
struct key *nvme_dhchap_lookup_key(key_serial_t key_id)
{
	key_ref_t keyref;
	struct key *key;
	int ret;

	keyref = lookup_user_key(key_id, 0, KEY_NEED_SEARCH);
	if (IS_ERR(keyref)) {
		pr_debug("dhchap key %08x not found\n", key_id);
		return ERR_CAST(keyref);
	}
	key = key_ref_to_ptr(keyref);
	down_read(&key->sem);
	ret = nvme_dhchap_validate_key(key);
	up_read(&key->sem);
	if (ret) {
		pr_debug("dhchap key %08x invalid\n", key_id);
		key_put(key);
		return ERR_PTR(ret);
	}
	return key;
}
EXPORT_SYMBOL_GPL(nvme_dhchap_lookup_key);

/**
 * nvme_dhchap_psk_hash - return the hmac number
 * @key: key to use
 *
 * Returns the encoded HMAC value from @key.
 * @key must be validated and locked when calling
 * this function.
 */
u8 nvme_dhchap_psk_hash(struct key *key)
{
	const struct user_key_payload *upayload;
	u8 hmac;

	if (!key)
		return 0;
	upayload = user_key_payload_locked(key);
	hmac = upayload->data[upayload->datalen + 5];
	return hmac;
}
EXPORT_SYMBOL_GPL(nvme_dhchap_psk_hash);

static int __init nvme_keytype_dhchap_init(void)
{
	return register_key_type(&nvme_dhchap_psk_key_type);
}

static void __exit nvme_keytype_dhchap_exit(void)
{
	unregister_key_type(&nvme_dhchap_psk_key_type);
}

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Hannes Reinecke <hare@suse.de>");
MODULE_DESCRIPTION("NVMe DH-HMAC-CAP keytype implementation");
module_init(nvme_keytype_dhchap_init);
module_exit(nvme_keytype_dhchap_exit);
