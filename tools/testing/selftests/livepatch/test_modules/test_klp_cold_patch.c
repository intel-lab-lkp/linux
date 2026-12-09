// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 Meta Platforms, Inc. and affiliates.

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/livepatch.h>

/*
 * Same as test_klp_cold_wait() in test_klp_cold_mod, so that the new
 * function also has a .cold part, in this module.
 */
static noinline __cold void livepatch_test_klp_cold_wait(bool *block,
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

static struct klp_func funcs[] = {
	{
		.old_name = "test_klp_cold_func",
		.new_func = livepatch_test_klp_cold_func,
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

static int test_klp_cold_patch_init(void)
{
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
