/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2013 Paul Burton <paul.burton@imgtec.com> */
#ifndef __MIPS_GENERIC_INGENIC_SMP_H__
#define __MIPS_GENERIC_INGENIC_SMP_H__

#include <linux/errno.h>
#include <linux/init.h>
#include <linux/kconfig.h>

#ifdef CONFIG_MIPS_INGENIC_SMP
int __init register_ingenic_smp_ops(void);
void jz4780_secondary_cpu_entry(void);
#else
static inline int register_ingenic_smp_ops(void)
{
	return -ENODEV;
}
#endif

#endif /* __MIPS_GENERIC_INGENIC_SMP_H__ */
