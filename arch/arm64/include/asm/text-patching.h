/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef	__ASM_PATCHING_H
#define	__ASM_PATCHING_H

#include <linux/types.h>

int aarch64_insn_read(void *addr, u32 *insnp);
int aarch64_insn_write(void *addr, u32 insn);

int aarch64_insn_write_literal_u64(void *addr, u64 val);
void *aarch64_insn_set(void *dst, u32 insn, size_t len);
void *aarch64_insn_copy(void *dst, void *src, size_t len);

int aarch64_insn_patch_text_nosync(void *addr, u32 insn);
int aarch64_insn_patch_text(void *addrs[], u32 insns[], int cnt);

struct module;

/*
 * Write @len bytes from @val to @place within a module.  While the module is
 * MODULE_STATE_UNFORMED the destination is writable and a plain copy is used;
 * once the module is fully formed the region is read-only and executable, so
 * the write is routed through the text-poke API.
 */
void module_write_place(void *place, const void *val, size_t len,
			struct module *mod);

#endif	/* __ASM_PATCHING_H */
