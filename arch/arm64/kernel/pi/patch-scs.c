// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2022 - Google LLC
 * Author: Ard Biesheuvel <ardb@google.com>
 */

#include <linux/errno.h>
#include <linux/init.h>
#include <linux/linkage.h>
#include <linux/types.h>

#include <asm/eh_frame.h>
#include <asm/scs.h>

#include "pi.h"

bool dynamic_scs_is_enabled;

enum {
	PACIASP		= 0xd503233f,
	AUTIASP		= 0xd50323bf,
	SCS_PUSH	= 0xf800865e,
	SCS_POP		= 0xf85f8e5e,
};

static __always_inline void scs_patch_loc(u64 loc)
{
	u32 insn = le32_to_cpup((void *)loc);

	switch (insn) {
	case PACIASP:
		*(u32 *)loc = cpu_to_le32(SCS_PUSH);
		break;
	case AUTIASP:
		*(u32 *)loc = cpu_to_le32(SCS_POP);
		break;
	default:
		/*
		 * While the DW_CFA_negate_ra_state directive is guaranteed to
		 * appear right after a PACIASP/AUTIASP instruction, it may
		 * also appear after a DW_CFA_restore_state directive that
		 * restores a state that is only partially accurate, and is
		 * followed by DW_CFA_negate_ra_state directive to toggle the
		 * PAC bit again. So we permit other instructions here, and ignore
		 * them.
		 */
		return;
	}
	if (IS_ENABLED(CONFIG_ARM64_WORKAROUND_CLEAN_CACHE))
		asm("dc civac, %0" :: "r"(loc));
	else
		asm(ALTERNATIVE("dc cvau, %0", "nop", ARM64_HAS_CACHE_IDC)
		    :: "r"(loc));
}

static int scs_handle_fde_frame(const struct eh_frame_fde_iter *it,
				bool dry_run)
{
	const struct eh_frame *frame = it->fde;
	struct eh_frame_cfi_state st = {
		.loc = it->use_sdata8 ?
		       (u64)&frame->initial_loc64 + frame->initial_loc64 :
		       (u64)offset_to_ptr(&frame->initial_loc),
		.reg = it->cie_reg,
	};
	const u8 *opcode;
	int size, ret;

	ret = eh_frame_fde_opcodes(frame, it->use_sdata8, &opcode, &size);
	if (ret)
		return ret;

	/*
	 * Starting from 'loc', apply the CFA opcodes that advance the location
	 * pointer, and identify the locations of the PAC instructions.
	 */
	while (size > 0) {
		ret = eh_frame_step_opcode(&opcode, &size, it, &st);
		if (ret)
			return ret;

		if (st.ra_negated && !dry_run)
			scs_patch_loc(st.loc - 4);
	}
	return 0;
}

int scs_patch(const u8 eh_frame[], int size, bool skip_dry_run)
{
	struct eh_frame_fde_iter it = EH_FRAME_FDE_ITER_INIT(eh_frame, size);
	int ret;

	while (!(ret = eh_frame_next_fde(&it)) && it.fde) {
		ret = scs_handle_fde_frame(&it, !skip_dry_run);
		if (ret)
			return ret;

		if (!skip_dry_run)
			scs_handle_fde_frame(&it, false);
	}
	return ret;
}
