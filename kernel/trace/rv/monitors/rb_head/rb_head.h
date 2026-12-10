/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Automatically generated C representation of rb_head automaton
 * For further information about this format, see kernel documentation:
 *   Documentation/trace/rv/deterministic_automata.rst
 */

#define MONITOR_NAME rb_head

enum states_rb_head {
	head_rb_head,
	head_update_rb_head,
	update_rb_head,
	update_head_update_rb_head,
	state_max_rb_head,
};

#define INVALID_STATE state_max_rb_head

enum events_rb_head {
	clear_head_update_rb_head,
	clear_last_update_rb_head,
	clear_update_rb_head,
	set_head_rb_head,
	set_head_update_rb_head,
	set_update_rb_head,
	set_update_nested_rb_head,
	event_max_rb_head,
};

enum envs_rb_head {
	committing_rb_head,
	nr_head_update_rb_head,
	nr_update_rb_head,
	env_max_rb_head,
	env_max_stored_rb_head = committing_rb_head,
};

_Static_assert(env_max_stored_rb_head <= MAX_HA_ENV_LEN, "Not enough slots");

struct automaton_rb_head {
	char *state_names[state_max_rb_head];
	char *event_names[event_max_rb_head];
	char *env_names[env_max_rb_head];
	unsigned char function[state_max_rb_head][event_max_rb_head];
	unsigned char initial_state;
	bool final_states[state_max_rb_head];
};

static const struct automaton_rb_head automaton_rb_head = {
	.state_names = {
		"head",
		"head_update",
		"update",
		"update_head_update",
	},
	.event_names = {
		"clear_head_update",
		"clear_last_update",
		"clear_update",
		"set_head",
		"set_head_update",
		"set_update",
		"set_update_nested",
	},
	.env_names = {
		"committing",
		"nr_head_update",
		"nr_update",
	},
	.function = {
		{
			INVALID_STATE,
			INVALID_STATE,
			INVALID_STATE,
			INVALID_STATE,
			INVALID_STATE,
			update_rb_head,
			INVALID_STATE,
		},
		{
			INVALID_STATE,
			INVALID_STATE,
			INVALID_STATE,
			head_rb_head,
			INVALID_STATE,
			INVALID_STATE,
			update_rb_head,
		},
		{
			INVALID_STATE,
			INVALID_STATE,
			INVALID_STATE,
			INVALID_STATE,
			update_head_update_rb_head,
			INVALID_STATE,
			INVALID_STATE,
		},
		{
			update_head_update_rb_head,
			head_update_rb_head,
			update_head_update_rb_head,
			INVALID_STATE,
			update_head_update_rb_head,
			INVALID_STATE,
			update_rb_head,
		},
	},
	.initial_state = head_rb_head,
	.final_states = { 1, 0, 0, 0 },
};
