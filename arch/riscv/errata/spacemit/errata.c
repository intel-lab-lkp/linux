// SPDX-License-Identifier: GPL-2.0-only
/*
 * Errata workarounds for SpacemiT CPU cores
 *
 * Copyright (c) 2026 Han Gao <gaohan@iscas.ac.cn>
 */

#include <linux/bug.h>
#include <linux/cache.h>
#include <linux/cleanup.h>
#include <linux/kernel.h>
#include <linux/memory.h>
#include <linux/mutex.h>
#include <asm/alternative.h>
#include <asm/errata_list.h>
#include <asm/text-patching.h>
#include <asm/vendor_extensions.h>
#include <asm/vendorid_list.h>

#define SPACEMIT_K3_A100_ARCHID	0x8000000041000002UL
#define SPACEMIT_K3_A100_IMPID	0x10000000d5686200UL
#define SPACEMIT_K3_X100_ARCHID	0x8000000058000002UL
#define SPACEMIT_K3_X100_IMPID	0x33d8a600UL

static u32 spacemit_errata __ro_after_init;

static bool spacemit_errata_probe_wrs_nto(unsigned long archid, unsigned long impid)
{
	if (!IS_ENABLED(CONFIG_ERRATA_SPACEMIT_WRS_NTO))
		return false;

	/* Only A100 is affected, but K3 may boot on X100 and shares the text. */
	return (archid == SPACEMIT_K3_A100_ARCHID && impid == SPACEMIT_K3_A100_IMPID) ||
	       (archid == SPACEMIT_K3_X100_ARCHID && impid == SPACEMIT_K3_X100_IMPID);
}

static u32 spacemit_errata_probe(unsigned long archid, unsigned long impid)
{
	u32 cpu_req_errata = 0;

	if (spacemit_errata_probe_wrs_nto(archid, impid))
		cpu_req_errata |= BIT(ERRATA_SPACEMIT_WRS_NTO);

	return cpu_req_errata;
}

void spacemit_errata_patch_func(struct alt_entry *begin, struct alt_entry *end,
				unsigned long archid, unsigned long impid,
				unsigned int stage)
{
	struct alt_entry *alt;
	void *oldptr, *altptr;

	BUILD_BUG_ON(ERRATA_SPACEMIT_NUMBER >= RISCV_VENDOR_EXT_ALTERNATIVES_BASE);

	if (stage == RISCV_ALTERNATIVES_EARLY_BOOT)
		return;

	/* Module loading can migrate between core types while reading the IDs. */
	if (stage == RISCV_ALTERNATIVES_BOOT)
		spacemit_errata = spacemit_errata_probe(archid, impid);

	for (alt = begin; alt < end; alt++) {
		if (alt->vendor_id != SPACEMIT_VENDOR_ID ||
		    alt->patch_id >= ERRATA_SPACEMIT_NUMBER)
			continue;

		if (spacemit_errata & BIT(alt->patch_id)) {
			oldptr = ALT_OLD_PTR(alt);
			altptr = ALT_ALT_PTR(alt);

			guard(mutex)(&text_mutex);
			patch_text_nosync(oldptr, altptr, alt->alt_len);
		}
	}
}
