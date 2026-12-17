/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LIVEPATCH_TRANSITION_H
#define _LIVEPATCH_TRANSITION_H

#include <linux/livepatch.h>

extern struct klp_patch *klp_transition_patch;

void klp_init_transition(struct klp_patch *patch, int state);
void klp_cancel_transition(void);
void klp_start_transition(void);
void klp_try_complete_transition(void);
void klp_reverse_transition(void);
void klp_force_transition(void);
bool klp_resched_pause(void);
void klp_resched_resume(void);

/*
 * resched_cpu() is intentionally not in <linux/sched.h>, but livepatch needs
 * it to force CPU-bound tasks through __schedule() so they can transition in
 * klp_sched_try_switch().
 */
void resched_cpu(int cpu);

#endif /* _LIVEPATCH_TRANSITION_H */
