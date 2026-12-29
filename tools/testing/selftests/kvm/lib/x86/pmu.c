// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2023, Tencent, Inc.
 */

#include "kvm_util.h"
#include "processor.h"
#include "pmu.h"

u64 pmu_errata_mask;

void kvm_init_pmu_errata(void)
{
	if (host_cpu_is_intel)
		pmu_errata_mask = intel_get_pmu_errata();
}
