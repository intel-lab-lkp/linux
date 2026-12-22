/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef __QCOM_ICE_TEE_H__
#define __QCOM_ICE_TEE_H__

#include <linux/types.h>

enum qcom_ice_cipher {
	QCOM_ICE_CIPHER_AES_128_XTS = 0,
	QCOM_ICE_CIPHER_AES_128_CBC = 1,
	QCOM_ICE_CIPHER_AES_256_XTS = 3,
	QCOM_ICE_CIPHER_AES_256_CBC = 4,
};

int qcom_ice_tee_invalidate_key(u32 index);
int qcom_ice_tee_set_key(u32 index, const u8 *key, u32 key_size,
			 enum qcom_ice_cipher cipher, u32 data_unit_size);
int qcom_ice_tee_generate_key(u8 *lt_key, size_t lt_key_size);
int qcom_ice_tee_import_key(const u8 *raw_key, size_t raw_key_size,
			    u8 *lt_key, size_t lt_key_size);
int qcom_ice_tee_prepare_key(const u8 *lt_key, size_t lt_key_size,
			     u8 *eph_key, size_t eph_key_size);
int qcom_ice_tee_derive_sw_secret(const u8 *eph_key, size_t eph_key_size,
				  u8 *sw_secret, size_t sw_secret_size);
bool qcom_ice_tee_has_wrapped_key_support(void);
bool qcom_ice_tee_svc_available(void);
bool qcom_ice_tee_is_available(void);

#endif /* __QCOM_ICE_TEE_H__ */
