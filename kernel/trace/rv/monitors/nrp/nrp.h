/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Automatically generated C representation of nrp automaton
 * For further information about this format, see kernel documentation:
 *   Documentation/trace/rv/deterministic_automata.rst
 */

#define MONITOR_NAME nrp

enum states_nrp {
	preempt_irq_nrp,
	any_thread_running_nrp,
	nested_preempt_nrp,
	racing_preempt_nrp,
	racing_resched_nrp,
	rescheduling_nrp,
	state_max_nrp,
};

#define INVALID_STATE state_max_nrp

enum events_nrp {
	irq_entry_nrp,
	irq_entry_preempt_nrp,
	sched_need_resched_nrp,
	sched_switch_preempt_nrp,
	schedule_entry_nrp,
	schedule_entry_preempt_nrp,
	schedule_exit_vain_nrp,
	event_max_nrp,
};

enum envs_nrp {
	need_resched_nrp,
	env_max_nrp,
	env_max_stored_nrp = need_resched_nrp,
};

_Static_assert(env_max_stored_nrp <= MAX_HA_ENV_LEN, "Not enough slots");

struct automaton_nrp {
	char *state_names[state_max_nrp];
	char *event_names[event_max_nrp];
	char *env_names[env_max_nrp];
	unsigned char function[state_max_nrp][event_max_nrp];
	unsigned char initial_state;
	bool final_states[state_max_nrp];
};

static const struct automaton_nrp automaton_nrp = {
	.state_names = {
		"preempt_irq",
		"any_thread_running",
		"nested_preempt",
		"racing_preempt",
		"racing_resched",
		"rescheduling",
	},
	.event_names = {
		"irq_entry",
		"irq_entry_preempt",
		"sched_need_resched",
		"sched_switch_preempt",
		"schedule_entry",
		"schedule_entry_preempt",
		"schedule_exit_vain",
	},
	.env_names = {
		"need_resched",
	},
	.function = {
		{
			preempt_irq_nrp,
			preempt_irq_nrp,
			preempt_irq_nrp,
			preempt_irq_nrp,
			nested_preempt_nrp,
			nested_preempt_nrp,
			preempt_irq_nrp,
		},
		{
			any_thread_running_nrp,
			preempt_irq_nrp,
			rescheduling_nrp,
			any_thread_running_nrp,
			any_thread_running_nrp,
			racing_preempt_nrp,
			any_thread_running_nrp,
		},
		{
			preempt_irq_nrp,
			preempt_irq_nrp,
			preempt_irq_nrp,
			nested_preempt_nrp,
			any_thread_running_nrp,
			any_thread_running_nrp,
			nested_preempt_nrp,
		},
		{
			racing_preempt_nrp,
			racing_preempt_nrp,
			racing_resched_nrp,
			INVALID_STATE,
			INVALID_STATE,
			INVALID_STATE,
			INVALID_STATE,
		},
		{
			racing_resched_nrp,
			racing_resched_nrp,
			rescheduling_nrp,
			any_thread_running_nrp,
			INVALID_STATE,
			INVALID_STATE,
			any_thread_running_nrp,
		},
		{
			rescheduling_nrp,
			preempt_irq_nrp,
			rescheduling_nrp,
			rescheduling_nrp,
			any_thread_running_nrp,
			any_thread_running_nrp,
			rescheduling_nrp,
		},
	},
	.initial_state = preempt_irq_nrp,
	.final_states = { 0, 1, 0, 0, 0, 0 },
};
