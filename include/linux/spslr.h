/* SPDX-License-Identifier: GPL-2.0 */

#ifndef SPSLR_SELFPATCH_H
#define SPSLR_SELFPATCH_H

#ifdef CONFIG_SPSLR

#include <linux/types.h>

extern bool spslr_enabled;

#define SPSLR_START_TARGET_REFS_SYM __start_spslr_target_refs
#define SPSLR_STOP_TARGET_REFS_SYM __stop_spslr_target_refs
#define SPSLR_START_IPINS_SYM __start_spslr_ipins
#define SPSLR_STOP_IPINS_SYM __stop_spslr_ipins
#define SPSLR_START_DPINS_SYM __start_spslr_dpins
#define SPSLR_STOP_DPINS_SYM __stop_spslr_dpins
#define SPSLR_START_RPINS_SYM __start_spslr_rpins
#define SPSLR_STOP_RPINS_SYM __stop_spslr_rpins

enum spslr_viability { SPSLR_VIABLE, SPSLR_NONVIABLE };

enum spslr_error {
	SPSLR_OK,
	SPSLR_ERROR_INCOMPLETE_CTX,
	SPSLR_ERROR_INCOMPATIBLE_CTX,
	SPSLR_ERROR_RANDOMIZE,
	SPSLR_ERROR_MEMORY,
	SPSLR_ERROR_UNINITIALIZED,
	SPSLR_ERROR_ALREADY_PATCHED,
	SPSLR_ERROR_PATCH_RPINS,
	SPSLR_ERROR_PATCH_DPINS,
	SPSLR_ERROR_PATCH_IPINS,
};

struct spslr_status {
	enum spslr_viability viability;
	enum spslr_error error;
};

struct spslr_entry {
	void *start_target_refs; // Address of SPSLR_START_TARGET_REFS_SYM
	void *stop_target_refs; // Address of SPSLR_STOP_TARGET_REFS_SYM
	const void *start_ipins; // Address of SPSLR_START_IPINS_SYM
	const void *stop_ipins; // Address of SPSLR_STOP_IPINS_SYM
	const void *start_dpins; // Address of SPSLR_START_DPINS_SYM
	const void *stop_dpins; // Address of SPSLR_STOP_DPINS_SYM
	const void *start_rpins; // Address of SPSLR_START_RPINS_SYM
	const void *stop_rpins; // Address of SPSLR_STOP_RPINS_SYM
};

struct spslr_ctx {
	struct spslr_entry entry;
	void *workspace; // Temporary buffer of spslr_workspace_size(&entry) bytes
};

/*
 * Runtime entry points are intentionally split:
 *
 * spslr_init() creates randomized layouts.
 * spslr_selfpatch() patches the main executable.
 * spslr_patch_module() patches with module-local metadata using host layouts.
 */

struct spslr_status spslr_init(void);
struct spslr_status spslr_selfpatch(void);
unsigned long spslr_workspace_size(const struct spslr_entry *entry);
struct spslr_status spslr_patch_module(const struct spslr_ctx *m);

#endif

#endif
