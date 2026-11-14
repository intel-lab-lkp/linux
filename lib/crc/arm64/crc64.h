/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * CRC64 using ARM64 PMULL instructions
 */

#include <linux/cpufeature.h>
#include <asm/simd.h>
#include <linux/minmax.h>
#include <linux/sizes.h>

u64 crc64_nvme_neon(u64 crc, const u8 *p, size_t len);
u64 crc64_nvme_neon_pmull_eor3(u64 crc, const u8 *p, size_t len);

static __ro_after_init DEFINE_STATIC_KEY_FALSE(have_eor3);
static __ro_after_init DEFINE_STATIC_KEY_FALSE(have_pmull);

#define crc64_be_arch crc64_be_generic

static inline u64 crc64_nvme_arch(u64 crc, const u8 *p, size_t len)
{
	if (len >= 128 && static_branch_likely(&have_pmull) &&
	    likely(may_use_simd())) {
		size_t chunk = len & ~15;

		scoped_ksimd() {
			if (static_branch_likely(&have_eor3))
				crc = crc64_nvme_neon_pmull_eor3(crc, p, chunk);
			else
				crc = crc64_nvme_neon(crc, p, chunk);
		}

		p += chunk;
		len &= 15;
	}
	return crc64_nvme_generic(crc, p, len);
}

#define crc64_mod_init_arch crc64_mod_init_arch
static void crc64_mod_init_arch(void)
{
	if (cpu_have_named_feature(PMULL)) {
		static_branch_enable(&have_pmull);
		if (cpu_have_named_feature(SHA3))
			static_branch_enable(&have_eor3);
	}
}
