// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Sysctl for AF_ALG restriction level.  This is built-in rather than part of
 * af_alg.ko so that it can be set before af_alg.ko is loaded.
 *
 * Copyright 2026 Google LLC
 */

#include <crypto/if_alg.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/sysctl.h>

int af_alg_restrict = AF_ALG_RESTRICT_DEFAULT;
EXPORT_SYMBOL_FOR_MODULES(af_alg_restrict, "af_alg");

static const struct ctl_table af_alg_table[] = {
	{
		.procname	= "af_alg_restrict",
		.data		= &af_alg_restrict,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= SYSCTL_ZERO,
		.extra2		= SYSCTL_TWO,
	},
};

static int __init af_alg_sysctl_init(void)
{
	register_sysctl_init("crypto", af_alg_table);
	return 0;
}
subsys_initcall(af_alg_sysctl_init);
