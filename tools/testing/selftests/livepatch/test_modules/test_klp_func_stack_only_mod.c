// SPDX-License-Identifier: GPL-2.0
// Copyright (C) 2021 Miroslav Benes <mbenes@suse.cz>

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/workqueue.h>

/* parent_function() sleeps while block_transition is set */
static bool block_transition;
module_param(block_transition, bool, 0644);
MODULE_PARM_DESC(block_transition, "block_transition (default=false)");

/*
 * work_started completion allows the _init function to make sure that the work
 * (parent_function()) has really been scheduled and has called
 * child_function() before returning.  It keeps the messages in order, and
 * child_function() unpatched when it's called.
 */
static DECLARE_COMPLETION(work_started);

static noinline void child_function(void)
{
	pr_info("%s\n", __func__);
}

/*
 * If block_transition is set, parent_function() sleeps and thus it might block
 * the live patching transition if it is specified as stack_only function.
 */
static void parent_function(struct work_struct *work)
{
	pr_info("%s enter\n", __func__);

	child_function();

	complete(&work_started);

	while (READ_ONCE(block_transition))
		msleep(20);

	pr_info("%s exit\n", __func__);
}

static DECLARE_WORK(work, parent_function);

static int test_klp_func_stack_only_mod_init(void)
{
	pr_info("%s\n", __func__);

	schedule_work(&work);
	wait_for_completion(&work_started);

	/* Print all messages from the work function before returning. */
	if (!block_transition)
		flush_work(&work);

	return 0;
}

static void test_klp_func_stack_only_mod_exit(void)
{
	pr_info("%s\n", __func__);

	WRITE_ONCE(block_transition, false);
	flush_work(&work);
}

module_init(test_klp_func_stack_only_mod_init);
module_exit(test_klp_func_stack_only_mod_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Miroslav Benes <mbenes@suse.cz>");
MODULE_DESCRIPTION("Livepatch test: func_stack_only module");
