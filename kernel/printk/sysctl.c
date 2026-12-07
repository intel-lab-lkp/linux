// SPDX-License-Identifier: GPL-2.0-only
/*
 * sysctl.c: General linux system control interface
 */

#include <linux/printk.h>
#include <linux/capability.h>
#include <linux/ratelimit.h>
#include "internal.h"

static const int ten_thousand = 10000;

static int min_msg_loglevel = LOGLEVEL_EMERG;
static int max_msg_loglevel = LOGLEVEL_DEBUG;

static int proc_dointvec_minmax_sysadmin(const struct ctl_table *table, int write,
				void *buffer, size_t *lenp, loff_t *ppos)
{
	if (write && !capable(CAP_SYS_ADMIN))
		return -EPERM;

	return proc_dointvec_minmax(table, write, buffer, lenp, ppos);
}

static int console_loglevel_u2k_conv(const bool *negp, const ulong *u_ptr,
				     int *k_ptr)
{
	int level, ret;

	ret = proc_int_u2k_conv_uop(u_ptr, &level, negp, NULL);
	if (ret)
		return ret;

	if (level != console_clamp_loglevel(level))
		return -ERANGE;

	/*
	 * Honour the administrator-configured minimum console
	 * loglevel (third element of kernel.printk), so that once the
	 * floor is raised we do not let this sysctl silently bypass it.
	 * A value below the floor is raised to it, as
	 * SYSLOG_ACTION_CONSOLE_LEVEL does. The sysfs loglevel file
	 * rejects such a value with -ERANGE instead.
	 */
	if (minimum_console_loglevel > CONSOLE_LOGLEVEL_MIN &&
	    level < minimum_console_loglevel)
		level = minimum_console_loglevel;

	syslog_set_console_loglevel(level);

	return 0;
}

static int console_loglevel_k2u_conv(bool *negp, ulong *u_ptr, const int *k_ptr)
{
	return proc_int_k2u_conv_kop(u_ptr, k_ptr, negp, NULL);
}

static int do_proc_int_conv_console_loglevel(bool *negp, ulong *u_ptr,
					     int *k_ptr, int dir,
					     const struct ctl_table *table)
{
	return proc_int_conv(negp, u_ptr, k_ptr, dir, table, false,
			     console_loglevel_u2k_conv,
			     console_loglevel_k2u_conv);
}

static int proc_dointvec_console_loglevel(const struct ctl_table *table,
					  int dir, void *buffer, size_t *lenp,
					  loff_t *ppos)
{
	return proc_dointvec_conv(table, dir, buffer, lenp, ppos,
				  do_proc_int_conv_console_loglevel);
}

static int proc_dointvec_printk_deprecated(const struct ctl_table *table, int dir,
					   void *buffer, size_t *lenp, loff_t *ppos)
{
	pr_warn_once("printk: The kernel.printk sysctl is deprecated. Consider using kernel.console_loglevel or kernel.default_message_loglevel instead.\n");

	return proc_dointvec(table, dir, buffer, lenp, ppos);
}

static const struct ctl_table printk_sysctls[] = {
	{
		.procname	= "printk",
		.data		= &console_loglevel,
		.maxlen		= 4*sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_printk_deprecated,
	},
	{
		.procname	= "printk_ratelimit",
		.data		= &printk_ratelimit_state.interval,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_jiffies,
	},
	{
		.procname	= "printk_ratelimit_burst",
		.data		= &printk_ratelimit_state.burst,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec,
	},
	{
		.procname	= "printk_delay",
		.data		= &printk_delay_msec,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= (void *)&ten_thousand,
	},
	{
		.procname	= "printk_devkmsg",
		.data		= devkmsg_log_str,
		.maxlen		= DEVKMSG_STR_MAX_SIZE,
		.mode		= 0644,
		.proc_handler	= devkmsg_sysctl_set_loglvl,
	},
	{
		.procname	= "dmesg_restrict",
		.data		= &dmesg_restrict,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax_sysadmin,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_ONE,
	},
	{
		.procname	= "kptr_restrict",
		.data		= &kptr_restrict,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax_sysadmin,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_TWO,
	},
	{
		.procname	= "console_loglevel",
		.data		= &console_loglevel,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_console_loglevel,
	},
	{
		.procname	= "default_message_loglevel",
		.data		= &default_message_loglevel,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &min_msg_loglevel,
		.extra2		= &max_msg_loglevel,
	},
};

void __init printk_sysctl_init(void)
{
	register_sysctl_init("kernel", printk_sysctls);
}
