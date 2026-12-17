// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 Meta Platforms, Inc. and affiliates.

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/completion.h>
#include <linux/livepatch.h>

/*
 * Patches test_klp_cold_func() again, on top of test_klp_cold_patch, without
 * an atomic replace.  It's never called in the test.
 */
static int livepatch2_test_klp_cold_func(bool *block, struct completion *started)
{
	return 0;
}

static struct klp_func funcs[] = {
	{
		.old_name = "test_klp_cold_func",
		.new_func = livepatch2_test_klp_cold_func,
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

static int test_klp_cold_patch2_init(void)
{
	return klp_enable_patch(&patch);
}

static void test_klp_cold_patch2_exit(void)
{
}

module_init(test_klp_cold_patch2_init);
module_exit(test_klp_cold_patch2_exit);
MODULE_LICENSE("GPL");
MODULE_INFO(livepatch, "Y");
MODULE_AUTHOR("Song Liu <song@kernel.org>");
MODULE_DESCRIPTION("Livepatch test: livepatch stacked on test_klp_cold_patch");
