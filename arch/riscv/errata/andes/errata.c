// SPDX-License-Identifier: GPL-2.0-only
/*
 * Erratas to be applied for Andes CPU cores
 *
 *  Copyright (C) 2023 Renesas Electronics Corporation.
 *
 * Author: Lad Prabhakar <prabhakar.mahadev-lad.rj@bp.renesas.com>
 */

#include <linux/memory.h>
#include <linux/module.h>
#include <linux/soc/andes/cache.h>

#include <asm/alternative.h>
#include <asm/cacheflush.h>
#include <asm/errata_list.h>
#include <asm/text-patching.h>
#include <asm/processor.h>
#include <asm/sbi.h>
#include <asm/vendorid_list.h>
#include <asm/vendor_extensions.h>

#define ANDES_AX45MP_MARCHID		0x8000000000008a45UL
#define ANDES_AX45MP_MIMPID		0x500UL
#define ANDES_SBI_EXT_ANDES		0x0900031E

#define ANDES_SBI_EXT_IOCP_SW_WORKAROUND	1

static long ax45mp_iocp_sw_workaround(void)
{
	struct sbiret ret;

	/*
	 * ANDES_SBI_EXT_IOCP_SW_WORKAROUND SBI EXT checks if the IOCP is missing and
	 * cache is controllable only then CMO will be applied to the platform.
	 */
	ret = sbi_ecall(ANDES_SBI_EXT_ANDES, ANDES_SBI_EXT_IOCP_SW_WORKAROUND,
			0, 0, 0, 0, 0, 0);

	return ret.error ? 0 : ret.value;
}

struct errata_info_t {
	char name[32];
	bool (*check_func)(unsigned long arch_id, unsigned long impid);
};

static bool errata_cache_check_func(unsigned long arch_id, unsigned long impid)
{
	static bool done, needed;

	if (!IS_ENABLED(CONFIG_ERRATA_ANDES_CMO))
		return false;

	if (done)
		return needed;

	done = true;

	if (arch_id == ANDES_AX45MP_MARCHID && impid == ANDES_AX45MP_MIMPID) {
		if (!ax45mp_iocp_sw_workaround())
			return false;
	} else if (riscv_isa_extension_available(NULL, ZICBOM)) {
		return false;
	}

	/*
	 * riscv_noncoherent_supported() needs a non-zero riscv_cbom_block_size,
	 * which andes_set_cctl_cmo_needed() sets.
	 */
	andes_set_cctl_cmo_needed();
	riscv_noncoherent_supported();
	needed = true;

	return true;
}

static struct errata_info_t errata_list[ERRATA_ANDES_NUMBER] = {
	{
		.name = "cache",
		.check_func = errata_cache_check_func
	},
};

static u32 __init_or_module andes_errata_probe(unsigned long archid,
					       unsigned long impid)
{
	u32 cpu_req_errata = 0;
	int idx;

	for (idx = 0; idx < ERRATA_ANDES_NUMBER; idx++)
		if (errata_list[idx].check_func(archid, impid))
			cpu_req_errata |= (1U << idx);

	return cpu_req_errata;
}

void __init_or_module andes_errata_patch_func(struct alt_entry *begin, struct alt_entry *end,
					      unsigned long archid, unsigned long impid,
					      unsigned int stage)
{
	struct alt_entry *alt;
	u32 cpu_req_errata;
	u32 tmp;

	BUILD_BUG_ON(ERRATA_ANDES_NUMBER >= RISCV_VENDOR_EXT_ALTERNATIVES_BASE);

	if (stage == RISCV_ALTERNATIVES_EARLY_BOOT)
		return;

	cpu_req_errata = andes_errata_probe(archid, impid);

	for (alt = begin; alt < end; alt++) {
		if (alt->vendor_id != ANDES_VENDOR_ID)
			continue;
		if (alt->patch_id >= ERRATA_ANDES_NUMBER)
			continue;

		tmp = (1U << alt->patch_id);
		if (cpu_req_errata & tmp) {
			mutex_lock(&text_mutex);
			patch_text_nosync(ALT_OLD_PTR(alt), ALT_ALT_PTR(alt),
					  alt->alt_len);
			mutex_unlock(&text_mutex);
		}
	}
}
