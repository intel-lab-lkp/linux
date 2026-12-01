/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FIPS_H
#define _FIPS_H

#include <linux/types.h>

#ifdef CONFIG_CRYPTO_FIPS
extern int fips_enabled;
extern struct atomic_notifier_head fips_fail_notif_chain;

void fips_fail_notify(void);

static inline bool fips_hmac_keylen_disallowed(unsigned int keylen)
{
	return fips_enabled && keylen < 112 / 8;
}

#else
#define fips_enabled 0

static inline void fips_fail_notify(void) {}

#define fips_hmac_keylen_disallowed(x) false

#endif

#endif
