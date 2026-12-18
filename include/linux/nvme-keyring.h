/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2023 Hannes Reinecke, SUSE Labs
 */

#ifndef _NVME_KEYRING_H
#define _NVME_KEYRING_H

#include <linux/key.h>

#if IS_ENABLED(CONFIG_NVME_KEYTYPE_PSK)
struct key *nvme_tls_psk_lookup(struct key *keyring,
		const char *hostnqn, const char *subnqn,
		u8 hmac, u8 psk_ver, bool generated);
int nvme_tls_psk_validate_key(struct key *key);
#else
static inline struct key *nvme_tls_psk_lookup(struct key *keyring,
		const char *hostnqn, const char *subnqn,
		u8 hmac, u8 psk_ver, bool generated)
{
	return ERR_PTR(-ENOKEY);
}
static inline int nvme_tls_psk_validate_key(struct key *key)
{
	return -EKEYREJECTED;
}
#endif
#if IS_ENABLED(CONFIG_NVME_KEYTYPE_DHCHAP)
u8 nvme_dhchap_psk_hash(struct key *key);
int nvme_dhchap_validate_key(struct key *key);
struct key *nvme_dhchap_psk_create(const char *data, size_t data_len);
struct key *nvme_dhchap_lookup_key(key_serial_t key_id);
#else
static inline u8 nvme_dhchap_psk_hash(struct key *key)
{
	return 0;
}
static inline int nvme_dhchap_validate_key(struct key *key)
{
	return -EKEYREJECTED;
}
static inline struct key *nvme_dhchap_psk_create(const char *data,
		size_t data_len)
{
	return ERR_PTR(-EOPNOTSUPP);
}
static inline struct key *nvme_dhchap_lookup_key(key_serial_t key_id)
{
	return ERR_PTR(-ENOKEY);
}
#endif
#if IS_ENABLED(CONFIG_NVME_KEYRING)

struct key *nvme_tls_psk_refresh(struct key *keyring,
		const char *hostnqn, const char *subnqn, u8 hmac_id,
		u8 *data, size_t data_len, const char *digest);
key_serial_t nvme_tls_psk_default(struct key *keyring,
		const char *hostnqn, const char *subnqn);

key_serial_t nvme_keyring_id(void);
int nvme_keyring_validate(struct key *keyring);

#else
static inline struct key *nvme_tls_psk_refresh(struct key *keyring,
		const char *hostnqn, char *subnqn, u8 hmac_id,
		u8 *data, size_t data_len, const char *digest)
{
	return ERR_PTR(-ENOTSUPP);
}
static inline key_serial_t nvme_tls_psk_default(struct key *keyring,
		const char *hostnqn, const char *subnqn)
{
	return 0;
}
static inline key_serial_t nvme_keyring_id(void)
{
	return 0;
}
static inline int nvme_keyring_validate(struct key *keyring)
{
	return -EKEYREJECTED;
}
#endif /* !CONFIG_NVME_KEYRING */
#endif /* _NVME_KEYRING_H */
