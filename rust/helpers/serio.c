// SPDX-License-Identifier: GPL-2.0

#include <linux/serio.h>

__rust_helper void *rust_helper_serio_get_drvdata(struct serio *serio)
{
	return serio_get_drvdata(serio);
}

__rust_helper void rust_helper_serio_set_drvdata(struct serio *serio, void *data)
{
	serio_set_drvdata(serio, data);
}

__rust_helper int rust_helper_serio_register_driver(struct serio_driver *drv)
{
	return __serio_register_driver(drv, THIS_MODULE, KBUILD_MODNAME);
}

__rust_helper void rust_helper_serio_unregister_driver(struct serio_driver *drv)
{
	serio_unregister_driver(drv);
}
