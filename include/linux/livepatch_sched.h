/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef _LINUX_LIVEPATCH_SCHED_H_
#define _LINUX_LIVEPATCH_SCHED_H_

#include <linux/jump_label.h>
#include <linux/sched.h>

#ifdef CONFIG_LIVEPATCH

void __klp_sched_try_switch(void);
void __klp_try_to_freeze(void);

DECLARE_STATIC_KEY_FALSE(klp_sched_try_switch_key);

static __always_inline void klp_sched_try_switch(struct task_struct *curr,
						 bool try_switch)
{
	if (static_branch_unlikely(&klp_sched_try_switch_key) &&
	    try_switch &&
	    unlikely(test_tsk_thread_flag(curr, TIF_PATCH_PENDING)))
		__klp_sched_try_switch();
}

/* Try a livepatch transition at voluntary freezer entry points. */
static __always_inline void klp_try_to_freeze(void)
{
	if (static_branch_unlikely(&klp_sched_try_switch_key) &&
	    unlikely(test_thread_flag(TIF_PATCH_PENDING)))
		__klp_try_to_freeze();
}

#else /* !CONFIG_LIVEPATCH */
static inline void klp_sched_try_switch(struct task_struct *curr,
					bool try_switch) {}
static inline void klp_try_to_freeze(void) {}
#endif /* CONFIG_LIVEPATCH */

#endif /* _LINUX_LIVEPATCH_SCHED_H_ */
