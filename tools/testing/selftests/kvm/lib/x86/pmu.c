// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2023, Tencent, Inc.
 */

#include <linux/perf_event.h>

#include "kvm_syscalls.h"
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

bool host_can_open_perf_event(int cpu)
{
	struct perf_event_attr attr = {
		.type = PERF_TYPE_HARDWARE,
		.size = sizeof(attr),
		.config = PERF_COUNT_HW_CPU_CYCLES,
		.disabled = 1,
		.exclude_guest = 1,
	};
	int fd = __kvm_perf_event_open(&attr, -1, cpu, -1, 0);

	if (fd < 0)
		return false;

	kvm_close(fd);
	return true;
}
