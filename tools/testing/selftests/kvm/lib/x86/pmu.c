// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2023, Tencent, Inc.
 */

#include "kvm_util.h"
#include "processor.h"
#include "pmu.h"

u64 pmu_errata_mask;
struct x86_pmu_info pmu_info;

void kvm_init_pmu(void)
{
	if (host_cpu_is_amd_compatible)
		pmu_info = amd_pmu_info;
	else
		pmu_info = intel_pmu_info;

	if (pmu_info.init)
		pmu_info.init();
}
