// SPDX-License-Identifier: GPL-2.0
/*
 * Two translation units where non-local (STB_GLOBAL / STB_WEAK) symbols share
 * names with STB_LOCAL symbols in the other TU.
 *
 *   - TU_LOCAL defines the STB_LOCAL counterparts: data symbols placed in
 *     SEC_LOCAL / SEC_LOCAL_LO, a static function event_fn (mirroring
 *     kernel/events/core.c's static event_function() colliding with
 *     trace_export.c's global event_function object), and a static function
 *     dup_target colliding with the patched global function of the same name.
 *
 *   - TU_GLOBAL defines the STB_GLOBAL and STB_WEAK symbols (placed in
 *     SEC_GLOBAL / SEC_GLOBAL_HI) and the patched global function dup_target()
 *     that references them.  When TEST_MODULE_EXTRA is set, TU_LOCAL also
 *     defines a local variable whose name appears as SHN_UNDEF in TU_GLOBAL
 *     (local_vs_undef), a local sharing a name with another module's export
 *     (ext_export), and an .init.data local sharing a name with a non-init
 *     global (global_vs_init).
 *
 * SEC_GLOBAL and SEC_LOCAL place globals in ".data.aaa" and locals in
 * ".data.zzz" (reversed for dup_second) so link_vmlinux()'s
 * SORT_BY_NAME(.data.*) reverses address order relative to symbol table order
 * in the vmlinux segments.
 */

#ifdef MODNAME
static const char __modinfo[]
	__attribute__((section(".modinfo"), used, aligned(1))) =
	"\0name=" MODNAME;
#endif

#ifdef TU_LOCAL

#define SEC_LOCAL	".data.zzz"
#define SEC_LOCAL_LO	".data.aaa"

/* volatile keeps reads and STT_OBJECT symbols from being constant-folded */
static volatile int dup_global __attribute__((section(SEC_LOCAL))) = 1;
static volatile int dup_second __attribute__((section(SEC_LOCAL_LO))) = 2;
static volatile int dup_weak __attribute__((section(SEC_LOCAL))) = 3;
static volatile int dup_export __attribute__((section(SEC_LOCAL))) = 4;

#ifdef TEST_MODULE_EXTRA
static volatile int ext_export = 5;
static volatile int local_vs_undef = 7;
static volatile int global_vs_init
	__attribute__((section(".init.data"), used)) = 9;
#endif

static __attribute__((noinline)) int event_fn(int x)
{
	return x + dup_global + dup_second + dup_weak + dup_export;
}

static __attribute__((noinline)) int dup_target(int x)
{
	return event_fn(x) + 1;
}

int local_tu_entry(int x)
{
#if defined(PATCHED) && defined(PATCH_LOCAL_TU)
	int r = dup_target(x) + dup_global + dup_second +
		dup_weak + dup_export;
#ifdef TEST_MODULE_EXTRA
	r += ext_export + local_vs_undef;
#endif
	return r + 1;
#elif defined(TEST_MODULE_EXTRA)
	return dup_target(x) + ext_export + local_vs_undef;
#else
	return dup_target(x);
#endif
}

#else /* TU_GLOBAL */

#define SEC_GLOBAL	".data.aaa"
#define SEC_GLOBAL_HI	".data.zzz"

/* volatile keeps reads and STT_OBJECT symbols from being constant-folded */
volatile int dup_global __attribute__((section(SEC_GLOBAL))) = 10;
volatile int dup_second __attribute__((section(SEC_GLOBAL_HI))) = 20;
volatile int dup_weak __attribute__((weak, section(SEC_GLOBAL))) = 30;
volatile int dup_export __attribute__((section(SEC_GLOBAL))) = 40;
volatile int event_fn __attribute__((section(SEC_GLOBAL))) = 50;
volatile int unique_global = 60;

#ifdef TEST_MODULE_EXTRA
extern volatile int local_vs_undef;
extern volatile int ext_export;
volatile int global_vs_init = 70;

int ref_undef_sym(void)
{
	return local_vs_undef;
}
#endif

int dup_target(int x)
{
	int r = dup_global + dup_second + dup_weak +
		dup_export + event_fn + unique_global;
#ifdef TEST_MODULE_EXTRA
	r += ext_export + global_vs_init;
#endif
#ifdef PATCHED
	return r + x + 1;
#else
	return r + x;
#endif
}

#endif
