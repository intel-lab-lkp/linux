// SPDX-License-Identifier: GPL-2.0-only

#include <linux/spslr.h>
#include <linux/irqflags.h>
#include <asm/sync_core.h>

#include "spslr_randomizer.h"
#include "spslr_env.h"
#include "pinpoint.h"

/*
 * Runtime portion of SPSLR.
 *
 * This code consumes the metadata emitted by pinpoint, randomizes target
 * layouts, rewrites static data objects, and patches instruction immediates.
 */

static struct spslr_status spslr_patch(const struct spslr_ctx *ctx, int mod);
static void *workspace_reorder_buffer(void *workspace);

static int spslr_patch_rpins(const struct spslr_rpin *begin,
			     const struct spslr_rpin *end);
static int spslr_patch_dpins(const struct spslr_dpin *begin,
			     const struct spslr_dpin *end,
			     void *reorder_buffer);
static int spslr_patch_dpin(void *addr, const struct spslr_target *target,
			    void *reorder_buffer);
static int spslr_patch_ipins(const struct spslr_ipin *begin,
			     const struct spslr_ipin *end);

static int reorder_object(void *dst, const void *src,
			  const struct spslr_target *target);
static const struct spslr_target *
spslr_host_target(const struct spslr_target *t);

static void spslr_memset(void *dst, int v, spslr_u64 n);
static void spslr_memcpy(void *dst, const void *src, spslr_u64 n);

static int spslr_allocate_runtime_layouts(void);
static spslr_u64 *spslr_runtime_offsets(const struct spslr_target *target);
static int spslr_runtime_offset(const struct spslr_target *target,
				spslr_u64 fidx, spslr_u64 *off);

static int spslr_runtime_offset_getter(const void *opaque_target_ref,
				       spslr_u64 field_index, spslr_u64 *off);

static int initialized = 0, patched = 0;
static enum spslr_viability viable = SPSLR_VIABLE;

struct spslr_runtime_layout {
	spslr_u64 *offsets;
};

static struct spslr_runtime_layout *spslr_runtime_layouts;

/* Host image spslr metadata entry point */

#define SPSLR_START_TARGETS_SYM __start_spslr_targets
#define SPSLR_STOP_TARGETS_SYM __stop_spslr_targets

extern const struct spslr_target SPSLR_START_TARGETS_SYM[];
extern const struct spslr_target SPSLR_STOP_TARGETS_SYM[];
extern struct spslr_target_ref SPSLR_START_TARGET_REFS_SYM[];
extern struct spslr_target_ref SPSLR_STOP_TARGET_REFS_SYM[];
extern const struct spslr_ipin SPSLR_START_IPINS_SYM[];
extern const struct spslr_ipin SPSLR_STOP_IPINS_SYM[];
extern const struct spslr_dpin SPSLR_START_DPINS_SYM[];
extern const struct spslr_dpin SPSLR_STOP_DPINS_SYM[];
extern const struct spslr_rpin SPSLR_START_RPINS_SYM[];
extern const struct spslr_rpin SPSLR_STOP_RPINS_SYM[];

#define FOREACH_TARGET(it)                                            \
	for (const struct spslr_target *it = SPSLR_START_TARGETS_SYM; \
	     it != SPSLR_STOP_TARGETS_SYM; it++)

static void spslr_memset(void *dst, int v, spslr_u64 n)
{
	unsigned char *d = (unsigned char *)dst;

	for (spslr_u64 i = 0; i < n; i++)
		d[i] = (unsigned char)v;
}

static void spslr_memcpy(void *dst, const void *src, spslr_u64 n)
{
	unsigned char *d = (unsigned char *)dst;
	unsigned char *s = (unsigned char *)src;

	for (spslr_u64 i = 0; i < n; i++)
		d[i] = s[i];
}

static int __init spslr_allocate_runtime_layouts(void)
{
	spslr_u64 target_count =
		SPSLR_STOP_TARGETS_SYM - SPSLR_START_TARGETS_SYM;

	spslr_runtime_layouts = spslr_env_early_malloc(
		target_count * sizeof(struct spslr_runtime_layout));
	if (!spslr_runtime_layouts)
		return -1;

	for (spslr_u64 i = 0; i < target_count; ++i) {
		const struct spslr_target *target = &SPSLR_START_TARGETS_SYM[i];
		spslr_u64 bytes = target->layout->field_cnt * sizeof(spslr_u64);

		spslr_runtime_layouts[i].offsets =
			spslr_env_early_malloc(bytes);
		if (!spslr_runtime_layouts[i].offsets)
			return -1;
	}

	return 0;
}

static spslr_u64 *spslr_runtime_offsets(const struct spslr_target *target)
{
	if (!spslr_runtime_layouts || !target)
		return NULL;

	if (target < SPSLR_START_TARGETS_SYM ||
	    target >= SPSLR_STOP_TARGETS_SYM)
		return NULL;

	spslr_u64 idx = target - SPSLR_START_TARGETS_SYM;
	return spslr_runtime_layouts[idx].offsets;
}

static int spslr_runtime_offset(const struct spslr_target *target,
				spslr_u64 fidx, spslr_u64 *off)
{
	if (!off || !target || fidx >= target->layout->field_cnt)
		return -1;

	/* NOTE: This function should check if the current task is actually in
	   the process of patching. Potential task_struct fields for this should
	   reside outside the randomized area. */

	const spslr_u64 *toffsets = spslr_runtime_offsets(target);
	if (!toffsets)
		return -1;

	*off = toffsets[fidx];
	return 0;
}

/* The callback invoked by the calculator and refresh functions. */
static int spslr_runtime_offset_getter(const void *opaque_target_ref,
				       spslr_u64 field_index, spslr_u64 *off)
{
	const struct spslr_target_ref *target_ref =
		(const struct spslr_target_ref *)opaque_target_ref;

	if (!target_ref || !target_ref->target || !off)
		return -1;

	return spslr_runtime_offset(target_ref->target, field_index, off);
}

/*
 * Initialize runtime randomization state.
 *
 * After this point target layouts are randomized, but code/data does still
 * contain original-layout offsets until the patching entry points run.
 */

struct spslr_status __init spslr_init(void)
{
	if (initialized)
		return (struct spslr_status){ .viability = viable,
					      .error = SPSLR_OK };

	if (spslr_allocate_runtime_layouts() != 0)
		return (struct spslr_status){ .viability = viable,
					      .error = SPSLR_ERROR_MEMORY };

	FOREACH_TARGET(target)
	{
		if (spslr_randomize(target, spslr_runtime_offsets(target)) < 0)
			return (struct spslr_status){
				.viability = viable,
				.error = SPSLR_ERROR_RANDOMIZE
			};
	}

	initialized = 1;
	return (struct spslr_status){ .viability = viable, .error = SPSLR_OK };
}

/*
 * Calculate required workspace buffer size. This currently only effects
 * the reorder buffer for dpins.
 */

unsigned long spslr_workspace_size(const struct spslr_entry *entry)
{
	if (!entry || !entry->start_dpins || !entry->stop_dpins)
		return 0;

	const struct spslr_dpin *start_dpins =
		(const struct spslr_dpin *)entry->start_dpins;
	const struct spslr_dpin *stop_dpins =
		(const struct spslr_dpin *)entry->stop_dpins;

	spslr_u64 max_dpin_size = 0;
	for (const struct spslr_dpin *dpin = start_dpins; dpin != stop_dpins;
	     dpin++) {
		spslr_u64 target_size = dpin->target_ref->target->layout->size;
		if (target_size > max_dpin_size)
			max_dpin_size = target_size;
	}

	return max_dpin_size;
}

static int spslr_target_hash_eq(const char *a, const char *b)
{
	if (!a || !b)
		return 0;

	/* Pinpoint is expected to produce lower-case hex strings, so
	   this boils down to string equivalence. */
	char ca, cb;
	while ((ca = *a++, cb = *b++) && ca && cb && ca == cb)
		;

	return ca == cb;
}

static const struct spslr_target *
spslr_host_target(const struct spslr_target *t)
{
	FOREACH_TARGET(ht)
	{
		if (spslr_target_hash_eq(t->hash, ht->hash))
			return ht;
	}

	return NULL;
}

static void *workspace_reorder_buffer(void *workspace)
{
	return workspace;
}

static struct spslr_status spslr_patch(const struct spslr_ctx *ctx, int mod)
{
	enum spslr_error err = SPSLR_OK;
	enum spslr_viability via = SPSLR_VIABLE;

	void *reorder_buffer = NULL;

	struct spslr_target_ref *start_target_refs = NULL;
	struct spslr_target_ref *stop_target_refs = NULL;
	const struct spslr_ipin *start_ipins = NULL;
	const struct spslr_ipin *stop_ipins = NULL;
	const struct spslr_dpin *start_dpins = NULL;
	const struct spslr_dpin *stop_dpins = NULL;
	const struct spslr_rpin *start_rpins = NULL;
	const struct spslr_rpin *stop_rpins = NULL;

	if (!ctx || !ctx->entry.start_target_refs ||
	    !ctx->entry.stop_target_refs || !ctx->entry.start_ipins ||
	    !ctx->entry.stop_ipins || !ctx->entry.start_dpins ||
	    !ctx->entry.stop_dpins || !ctx->entry.start_rpins ||
	    !ctx->entry.stop_rpins || !ctx->workspace) {
		err = SPSLR_ERROR_INCOMPLETE_CTX;
		goto finish;
	}

	start_target_refs =
		(struct spslr_target_ref *)ctx->entry.start_target_refs;
	stop_target_refs =
		(struct spslr_target_ref *)ctx->entry.stop_target_refs;
	start_ipins = (const struct spslr_ipin *)ctx->entry.start_ipins;
	stop_ipins = (const struct spslr_ipin *)ctx->entry.stop_ipins;
	start_dpins = (const struct spslr_dpin *)ctx->entry.start_dpins;
	stop_dpins = (const struct spslr_dpin *)ctx->entry.stop_dpins;
	start_rpins = (const struct spslr_rpin *)ctx->entry.start_rpins;
	stop_rpins = (const struct spslr_rpin *)ctx->entry.stop_rpins;

	if (mod) {
		for (struct spslr_target_ref *r = start_target_refs;
		     r != stop_target_refs; r++) {
			const struct spslr_target *mod_target = r->target;
			const struct spslr_target *host_target;

			host_target = spslr_host_target(mod_target);
			if (!host_target) {
				err = SPSLR_ERROR_INCOMPATIBLE_CTX;
				goto finish;
			}

			/* Redirect module target refs to host targets. */
			r->target = host_target;
		}
	}

	reorder_buffer = workspace_reorder_buffer(ctx->workspace);
	via = SPSLR_NONVIABLE;

	/* Patch order is: rpins, dpins, ipins. */

	if (spslr_patch_rpins(start_rpins, stop_rpins) < 0) {
		err = SPSLR_ERROR_PATCH_RPINS;
		goto finish;
	}

	if (spslr_patch_dpins(start_dpins, stop_dpins, reorder_buffer) < 0) {
		err = SPSLR_ERROR_PATCH_DPINS;
		goto finish;
	}

	if (spslr_patch_ipins(start_ipins, stop_ipins) < 0) {
		err = SPSLR_ERROR_PATCH_IPINS;
		goto finish;
	}

	via = SPSLR_VIABLE;
finish:
	return (struct spslr_status){ .viability = via, .error = err };
}

/* Public entrypoint for patching the host image. */
struct spslr_status __init spslr_selfpatch(void)
{
	enum spslr_error err = SPSLR_OK;

	spslr_u64 host_workspace_size;

	struct spslr_ctx host_ctx;
	host_ctx.entry.start_target_refs = SPSLR_START_TARGET_REFS_SYM;
	host_ctx.entry.stop_target_refs = SPSLR_STOP_TARGET_REFS_SYM;
	host_ctx.entry.start_ipins = SPSLR_START_IPINS_SYM;
	host_ctx.entry.stop_ipins = SPSLR_STOP_IPINS_SYM;
	host_ctx.entry.start_dpins = SPSLR_START_DPINS_SYM;
	host_ctx.entry.stop_dpins = SPSLR_STOP_DPINS_SYM;
	host_ctx.entry.start_rpins = SPSLR_START_RPINS_SYM;
	host_ctx.entry.stop_rpins = SPSLR_STOP_RPINS_SYM;
	host_ctx.workspace = NULL;

	unsigned long flags;

	struct spslr_status internal_patch_status;

	if (patched) {
		err = SPSLR_ERROR_ALREADY_PATCHED;
		goto finish;
	}

	if (!initialized) {
		err = SPSLR_ERROR_UNINITIALIZED;
		goto finish;
	}

	host_workspace_size = spslr_workspace_size(&host_ctx.entry);
	host_ctx.workspace = spslr_env_early_malloc(host_workspace_size);

	if (!host_ctx.workspace) {
		err = SPSLR_ERROR_MEMORY;
		goto finish;
	}

	local_irq_save(flags);

	internal_patch_status = spslr_patch(&host_ctx, 0);
	if (internal_patch_status.error == SPSLR_OK)
		patched = 1;

	sync_core();
	local_irq_restore(flags);

	viable = internal_patch_status.viability;
	err = internal_patch_status.error;

finish:
	if (host_ctx.workspace)
		spslr_env_early_free(host_ctx.workspace, host_workspace_size);

	return (struct spslr_status){ .viability = viable, .error = err };
}

/* Public entrypoint for patching a modular image. Reuses the target
   randomization state owned by the main executable. */
struct spslr_status spslr_patch_module(const struct spslr_ctx *m)
{
	if (!initialized)
		return (struct spslr_status){
			.viability = SPSLR_VIABLE,
			.error = SPSLR_ERROR_UNINITIALIZED
		};

	struct spslr_status s = spslr_patch(m, 1);

	/* Even if a module state may still be viable in itself, it can not
	   safely be used on a randomized host if the patching is incomplete. */
	if (s.error != SPSLR_OK)
		s.viability = SPSLR_NONVIABLE;

	return s;
}

/*
 * Rewrite one object instance from original layout into randomized layout.
 *
 * A temporary buffer is used so overlapping source/destination field ranges do
 * not corrupt data while fields are moved.
 */

static int reorder_object(void *dst, const void *src,
			  const struct spslr_target *target)
{
	if (!dst || !src || !target || !target->layout ||
	    !target->layout->fields)
		return -1;

	const struct spslr_target_layout *layout = target->layout;

	const spslr_u8 *source = (const spslr_u8 *)src;
	spslr_u8 *destination = (spslr_u8 *)dst;

	for (spslr_u64 i = 0; i < layout->field_cnt; ++i) {
		const struct spslr_target_field *field = &layout->fields[i];

		spslr_u64 initial_offset = field->offset;
		spslr_u64 runtime_offset = 0;

		if (spslr_runtime_offset(target, i, &runtime_offset) != 0)
			return -1;

		if (initial_offset > layout->size ||
		    field->size > layout->size - initial_offset)
			return -1;

		if (runtime_offset > layout->size ||
		    field->size > layout->size - runtime_offset)
			return -1;

		spslr_memcpy(destination + runtime_offset,
			     source + initial_offset, field->size);
	}

	return 0;
}

/* Apply data refresh pin patches. */

static int spslr_patch_rpins(const struct spslr_rpin *begin,
			     const struct spslr_rpin *end)
{
	for (const struct spslr_rpin *pin = begin; pin != end; pin++) {
		if (!pin->addr || pin->size == 0 || !pin->refresh)
			return -1;

		int fail_flag = 0;

		int pending_prot_pop =
			spslr_env_push_writable(pin->addr, pin->size);
		if (pending_prot_pop < 0)
			return -1;

		fail_flag = pin->refresh(spslr_runtime_offset_getter);

		if (pending_prot_pop &&
		    spslr_env_pop_writable(pin->addr, pin->size) < 0)
			return -1;

		if (fail_flag != 0)
			return -1;
	}

	return 0;
}

/*
 * Apply data pin patches.
 *
 * Each pin's address already points at an existing object in original layout. Patching
 * converts that storage in-place to the target's randomized layout.
 */

static int spslr_patch_dpins(const struct spslr_dpin *begin,
			     const struct spslr_dpin *end, void *reorder_buffer)
{
	for (const struct spslr_dpin *dpin = begin; dpin != end; dpin++) {
		if (!dpin->target_ref)
			return -1;

		if (spslr_patch_dpin(dpin->addr, dpin->target_ref->target,
				     reorder_buffer) < 0)
			return -1;
	}

	return 0;
}

static int spslr_patch_dpin(void *addr, const struct spslr_target *target,
			    void *reorder_buffer)
{
	if (!addr || !target || !target->layout || !reorder_buffer)
		return -1;

	int res = -1;
	int pending_prot_pop = 0;

	spslr_memset(reorder_buffer, 0, target->layout->size);

	if (reorder_object(reorder_buffer, addr, target) < 0)
		goto finish;

	pending_prot_pop = spslr_env_push_writable(addr, target->layout->size);
	if (pending_prot_pop < 0)
		goto finish;

	spslr_memcpy(addr, reorder_buffer, target->layout->size);

	if (pending_prot_pop &&
	    spslr_env_pop_writable(addr, target->layout->size) < 0)
		goto finish;

	res = 0;
finish:
	return res;
}

static spslr_u64 spslr_ipin_value_cut(spslr_u64 value, spslr_u64 size)
{
	if (size >= 8)
		return value;

	spslr_u64 mask = ((spslr_u64)1 << (8 * size)) - 1;
	return value & mask;
}

static int spslr_patch_ipins(const struct spslr_ipin *begin,
			     const struct spslr_ipin *end)
{
	for (const struct spslr_ipin *ip = begin; ip != end; ip++) {
		if (!ip->calculate)
			return -1;

		spslr_u64 value = 0;
		if (ip->calculate(spslr_runtime_offset_getter, &value) != 0)
			return -1;

		value = spslr_ipin_value_cut(value, ip->size);

		int pending_prot_pop =
			spslr_env_push_writable(ip->addr, ip->size);
		if (pending_prot_pop < 0)
			return -1;

		int invalid_size = 0;

		switch (ip->size) {
		case 1: {
			spslr_u8 v = (spslr_u8)value;
			spslr_memcpy(ip->addr, &v, sizeof(v));
			break;
		}
		case 2: {
			spslr_u16 v = (spslr_u16)value;
			spslr_memcpy(ip->addr, &v, sizeof(v));
			break;
		}
		case 4: {
			spslr_u32 v = (spslr_u32)value;
			spslr_memcpy(ip->addr, &v, sizeof(v));
			break;
		}
		case 8: {
			spslr_u64 v = (spslr_u64)value;
			spslr_memcpy(ip->addr, &v, sizeof(v));
			break;
		}
		default:
			invalid_size = 1;
		}

		if (pending_prot_pop &&
		    spslr_env_pop_writable(ip->addr, ip->size) < 0)
			return -1;

		if (invalid_size)
			return -1;
	}

	return 0;
}
