// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 Meta Platforms, Inc. and affiliates.

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/livepatch.h>

/* See test_klp_cold_mod.c. */
#ifdef CONFIG_X86
#define __test_cold	__attribute__((__cold__))
#else
#define __test_cold	__cold
#endif

/*
 * Same as test_klp_cold_wait() in test_klp_cold_mod, so that the new
 * function also has a .cold part, in this module.
 */
static noinline __test_cold void livepatch_test_klp_cold_wait(bool *block,
							      struct completion *started)
{
	pr_info("%s enter\n", __func__);
	complete(started);

	while (READ_ONCE(*block))
		msleep(20);

	pr_info("%s exit\n", __func__);
}

static noinline __noclone int livepatch_test_klp_cold_func(bool *block,
							   struct completion *started)
{
	if (READ_ONCE(*block)) {
		livepatch_test_klp_cold_wait(block, started);
		return 1;
	}

	return 0;
}

/*
 * GCC and clang call the .cold part of livepatch_test_klp_cold_func()
 * "livepatch_test_klp_cold_func.cold".  objtool needs it to be a local
 * symbol to find the function it belongs to.
 *
 * With the list from the Makefile, clang always splits the function, so
 * refer to the part directly.  Otherwise, use a weak reference, which
 * resolves to NULL if the compiler didn't split the function.  Unlike
 * __weak, weakref leaves the .cold part local with GCC, but not with clang.
 */
#ifdef TEST_KLP_COLD_LIST
extern char livepatch_test_klp_cold_func_cold[]
	__asm__("livepatch_test_klp_cold_func.cold");
#else
static void livepatch_test_klp_cold_func_cold(void)
	__attribute__((weakref("livepatch_test_klp_cold_func.cold")));
#endif

/*
 * Nothing calls the .cold part through this pointer, but objtool warns about
 * a data reference to code without ENDBR.  It doesn't check .init.klp_funcs,
 * where klp-build puts such references, so keep the pointer there until
 * test_klp_cold_patch_init() runs.
 */
static void *livepatch_cold_part __section(".init.klp_funcs") =
	livepatch_test_klp_cold_func_cold;

static struct klp_func funcs[] = {
	{
		.old_name = "test_klp_cold_func",
		.new_func = livepatch_test_klp_cold_func,
	},
	/*
	 * The stack check can't tell that a .cold part belongs to the function
	 * it was split off, so name the parts explicitly.  klp-build puts both
	 * in one stack_only function, but either may be missing, as only the
	 * old or only the new function may have one.  Test both cases.
	 */
	{
		.old_name = "test_klp_cold_func.cold",
		.stack_only = true,
	},
	{
		/* .new_func is set by test_klp_cold_patch_init(). */
		.stack_only = true,
	},
	{},
};

static struct klp_object objs[] = {
	{
		.name = "test_klp_cold_mod",
		.funcs = funcs,
	},
	{},
};

static struct klp_patch patch = {
	.mod = THIS_MODULE,
	.objs = objs,
};

static int __init test_klp_cold_patch_init(void)
{
	/* Don't let the compiler move the reference into .init.text. */
	funcs[2].new_func = READ_ONCE(livepatch_cold_part);
	if (!funcs[2].new_func) {
		pr_err("livepatch_test_klp_cold_func() has no .cold part\n");
		return -ENOENT;
	}

	return klp_enable_patch(&patch);
}

static void test_klp_cold_patch_exit(void)
{
}

module_init(test_klp_cold_patch_init);
module_exit(test_klp_cold_patch_exit);
MODULE_LICENSE("GPL");
MODULE_INFO(livepatch, "Y");
MODULE_AUTHOR("Song Liu <song@kernel.org>");
MODULE_DESCRIPTION("Livepatch test: replacement function with a .cold part");
