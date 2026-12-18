// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 Meta Platforms, Inc. and affiliates.

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/workqueue.h>

/* load/run-time control from sysfs writer  */
static bool block_transition;
module_param(block_transition, bool, 0644);
MODULE_PARM_DESC(block_transition, "block_transition (default=false)");

static void test_klp_cold_work_func(struct work_struct *work);
static DECLARE_WORK(work, test_klp_cold_work_func);
static DECLARE_COMPLETION(test_klp_cold_started);

static void test_klp_cold_again_func(struct work_struct *work);
static DECLARE_WORK(work_again, test_klp_cold_again_func);
static DECLARE_COMPLETION(test_klp_cold_again_started);

/*
 * Setting call_again calls test_klp_cold_func() again, from another worker,
 * which sleeps in the same way until call_again is cleared.
 */
static bool call_again;

static int call_again_set(const char *val, const struct kernel_param *kp)
{
	bool again = READ_ONCE(call_again);
	int ret;

	ret = param_set_bool(val, kp);
	if (ret || again || !READ_ONCE(call_again))
		return ret;

	reinit_completion(&test_klp_cold_again_started);
	schedule_work(&work_again);
	/* Return once the worker is in the .cold part. */
	wait_for_completion(&test_klp_cold_again_started);

	return 0;
}

static const struct kernel_param_ops call_again_ops = {
	.set = call_again_set,
	.get = param_get_bool,
};
module_param_cb(call_again, &call_again_ops, &call_again, 0644);
MODULE_PARM_DESC(call_again, "call_again (default=false)");

/*
 * The kernel's __cold is empty with GCC older than 14 when functions are
 * aligned, which they always are on x86_64, because such GCC drops the
 * alignment of cold functions.  That doesn't matter for this test function,
 * so use the attribute directly on x86, where GCC splits functions.
 */
#ifdef CONFIG_X86
#define __test_cold	__attribute__((__cold__))
#else
#define __test_cold	__cold
#endif

/*
 * Because this function is cold, GCC moves the block that calls it out
 * of test_klp_cold_func() and into test_klp_cold_func.cold, which
 * test_klp_cold_func() enters with a jump.  Clang does the same, as the
 * Makefile gives it a basic block sections list.  While the worker sleeps
 * here, its return address points into test_klp_cold_func.cold only.
 */
static noinline __test_cold void test_klp_cold_wait(bool *block,
						    struct completion *started)
{
	pr_info("%s enter\n", __func__);
	complete(started);

	while (READ_ONCE(*block))
		msleep(20);

	pr_info("%s exit\n", __func__);
}

/*
 * test_klp_cold_patch replaces this function, so it must keep its name and
 * arguments.  __noclone stops GCC from cloning it for the constant
 * arguments, which would rename it to test_klp_cold_func.constprop.0.
 * Clang would drop the arguments of a static function instead, so it isn't
 * static.  "return 1" keeps the call above from becoming a tail call.
 */
int test_klp_cold_func(bool *block, struct completion *started);
noinline __noclone int test_klp_cold_func(bool *block,
					  struct completion *started)
{
	if (READ_ONCE(*block)) {
		test_klp_cold_wait(block, started);
		return 1;
	}

	return 0;
}

static void test_klp_cold_work_func(struct work_struct *work)
{
	/* Don't leave init waiting if block_transition was cleared already. */
	if (!test_klp_cold_func(&block_transition, &test_klp_cold_started))
		complete(&test_klp_cold_started);
}

static void test_klp_cold_again_func(struct work_struct *work)
{
	if (!test_klp_cold_func(&call_again, &test_klp_cold_again_started))
		complete(&test_klp_cold_again_started);
}

static int test_klp_cold_mod_init(void)
{
	pr_info("%s\n", __func__);

	if (READ_ONCE(block_transition)) {
		schedule_work(&work);
		/* Return once the worker is in the .cold part. */
		wait_for_completion(&test_klp_cold_started);
	}

	return 0;
}

static void test_klp_cold_mod_exit(void)
{
	WRITE_ONCE(block_transition, false);
	WRITE_ONCE(call_again, false);
	flush_work(&work);
	flush_work(&work_again);
	pr_info("%s\n", __func__);
}

module_init(test_klp_cold_mod_init);
module_exit(test_klp_cold_mod_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Song Liu <song@kernel.org>");
MODULE_DESCRIPTION("Livepatch test: target function with a .cold part");
