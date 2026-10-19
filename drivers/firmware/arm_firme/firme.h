/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2026 Arm Ltd.
 */

#ifndef _FIRME_COMMON_H
#define _FIRME_COMMON_H

#include <linux/arm_firme.h>
#include <linux/arm-smccc.h>
#include <linux/arm-smccc-bus.h>
#include <linux/cleanup.h>
#include <linux/errno.h>
#include <linux/sched.h>
#include <linux/static_key.h>
#include <linux/types.h>

typedef struct arm_smccc_1_2_regs firme_value_t;
typedef int firme_status_t;

struct firme_service_info {
	u32 version;
	unsigned long service_list;
	struct firme_shared_buf_info shared_buf_info;
	struct firme_attest_info attest_info;
	struct firme_instance *instance;
};

extern struct firme_service_info *firme_service_info;

extern struct firme_base_ops base_ops;
extern struct firme_attest_ops attest_ops;

int firme_status_to_errno(firme_status_t status);

int firme_base_service_init(struct firme_service_info *info);
int firme_attest_service_init(struct firme_service_info *info);

#if IS_ENABLED(CONFIG_ARM_FIRME_TSM_REPORT)
int firme_tsm_report_register(void);
void firme_tsm_report_unregister(void);
#else
static __always_inline int firme_tsm_report_register(void) { return 0; }
static __always_inline void firme_tsm_report_unregister(void) { }
#endif

static __always_inline void invoke_firme_service(firme_value_t args,
						 firme_value_t *res)
{
	arm_smccc_1_2_smc(&args, res);
}

#endif /* _FIRME_COMMON_H */
