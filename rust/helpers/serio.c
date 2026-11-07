// SPDX-License-Identifier: GPL-2.0

#include <linux/serio.h>

#if IS_REACHABLE(CONFIG_SERIO)

__rust_helper void *rust_helper_serio_get_drvdata(struct serio *serio)
{
	return serio_get_drvdata(serio);
}

__rust_helper void rust_helper_serio_set_drvdata(struct serio *serio, void *data)
{
	serio_set_drvdata(serio, data);
}

__rust_helper void rust_helper_serio_pause_rx(struct serio *serio)
{
	serio_pause_rx(serio);
}

__rust_helper void rust_helper_serio_continue_rx(struct serio *serio)
{
	serio_continue_rx(serio);
}

#endif /* IS_REACHABLE(CONFIG_SERIO) */
