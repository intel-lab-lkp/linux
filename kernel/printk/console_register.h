/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _CONSOLE_REGISTER_H
#define _CONSOLE_REGISTER_H

#include <linux/list.h>

struct preferred_console
{
	char	name[16];			/* Name of the driver	    */
	int	index;				/* Minor dev. to use	    */
	char	devname[32];			/* DEVNAME:0.0 style device name */
	bool	user_specified;			/* Specified by command line vs. platform */
	char	*options;			/* Options for the driver   */
#ifdef CONFIG_A11Y_BRAILLE_CONSOLE
	char	*brl_options;			/* Options for braille driver */
#endif
	struct list_head preferred_dev_node;
};

#endif
