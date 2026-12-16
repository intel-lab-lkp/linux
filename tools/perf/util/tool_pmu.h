/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __TOOL_PMU_H
#define __TOOL_PMU_H

#include "pmu.h"

struct evsel;
struct perf_thread_map;
struct print_callbacks;

enum tool_pmu_event {
	TOOL_PMU__EVENT_NONE = 0,
	TOOL_PMU__EVENT_DURATION_TIME,
	TOOL_PMU__EVENT_USER_TIME,
	TOOL_PMU__EVENT_SYSTEM_TIME,
	TOOL_PMU__EVENT_HAS_PMEM,
	TOOL_PMU__EVENT_NUM_CORES,
	TOOL_PMU__EVENT_NUM_CPUS,
	TOOL_PMU__EVENT_NUM_CPUS_ONLINE,
	TOOL_PMU__EVENT_NUM_DIES,
	TOOL_PMU__EVENT_NUM_PACKAGES,
	TOOL_PMU__EVENT_SLOTS,
	TOOL_PMU__EVENT_SMT_ON,
	TOOL_PMU__EVENT_SYSTEM_TSC_FREQ,
	TOOL_PMU__EVENT_CORE_WIDE,
	TOOL_PMU__EVENT_TARGET_CPU,
	TOOL_PMU__EVENT_MEMORY_ANON_HUGE_PAGES,
	TOOL_PMU__EVENT_MEMORY_ANONYMOUS,
	TOOL_PMU__EVENT_MEMORY_DATA,
	TOOL_PMU__EVENT_MEMORY_FILE_PMD_MAPPED,
	TOOL_PMU__EVENT_MEMORY_KSM,
	TOOL_PMU__EVENT_MEMORY_LAZYFREE,
	TOOL_PMU__EVENT_MEMORY_LOCKED,
	TOOL_PMU__EVENT_MEMORY_PRIVATE_CLEAN,
	TOOL_PMU__EVENT_MEMORY_PRIVATE_DIRTY,
	TOOL_PMU__EVENT_MEMORY_PRIVATE_HUGETLB,
	TOOL_PMU__EVENT_MEMORY_PSS,
	TOOL_PMU__EVENT_MEMORY_PSS_ANON,
	TOOL_PMU__EVENT_MEMORY_PSS_DIRTY,
	TOOL_PMU__EVENT_MEMORY_PSS_FILE,
	TOOL_PMU__EVENT_MEMORY_PSS_SHMEM,
	TOOL_PMU__EVENT_MEMORY_REFERENCED,
	TOOL_PMU__EVENT_MEMORY_RSS,
	TOOL_PMU__EVENT_MEMORY_SHARED_CLEAN,
	TOOL_PMU__EVENT_MEMORY_SHARED_DIRTY,
	TOOL_PMU__EVENT_MEMORY_SHARED_HUGETLB,
	TOOL_PMU__EVENT_MEMORY_SHMEM_PMD_MAPPED,
	TOOL_PMU__EVENT_MEMORY_SIZE,
	TOOL_PMU__EVENT_MEMORY_SWAP,
	TOOL_PMU__EVENT_MEMORY_SWAP_PSS,
	TOOL_PMU__EVENT_MEMORY_TEXT,
	TOOL_PMU__EVENT_MEMORY_USS,
	TOOL_PMU__EVENT_NET_RX_BYTES,
	TOOL_PMU__EVENT_NET_RX_PACKETS,
	TOOL_PMU__EVENT_NET_RX_ERRORS,
	TOOL_PMU__EVENT_NET_RX_DROP,
	TOOL_PMU__EVENT_NET_RX_FIFO,
	TOOL_PMU__EVENT_NET_RX_FRAME,
	TOOL_PMU__EVENT_NET_RX_COMPRESSED,
	TOOL_PMU__EVENT_NET_RX_MULTICAST,
	TOOL_PMU__EVENT_NET_TX_BYTES,
	TOOL_PMU__EVENT_NET_TX_PACKETS,
	TOOL_PMU__EVENT_NET_TX_ERRORS,
	TOOL_PMU__EVENT_NET_TX_DROP,
	TOOL_PMU__EVENT_NET_TX_FIFO,
	TOOL_PMU__EVENT_NET_TX_COLLS,
	TOOL_PMU__EVENT_NET_TX_CARRIER,
	TOOL_PMU__EVENT_NET_TX_COMPRESSED,
	TOOL_PMU__EVENT_SCHEDSTAT_YIELD,
	TOOL_PMU__EVENT_SCHEDSTAT_SCHEDULE,
	TOOL_PMU__EVENT_SCHEDSTAT_SCHEDULE_IDLE,
	TOOL_PMU__EVENT_SCHEDSTAT_WAKE,
	TOOL_PMU__EVENT_SCHEDSTAT_WAKE_LOCAL,
	TOOL_PMU__EVENT_SCHEDSTAT_RUNTIME,
	TOOL_PMU__EVENT_SCHEDSTAT_WAIT,
	TOOL_PMU__EVENT_SCHEDSTAT_TIMESLICES,

	TOOL_PMU__EVENT_MAX,
};

#define tool_pmu__for_each_event(ev)					\
	for ((ev) = TOOL_PMU__EVENT_DURATION_TIME; (ev) < TOOL_PMU__EVENT_MAX; ev++)

const char *tool_pmu__event_to_str(enum tool_pmu_event ev);
enum tool_pmu_event tool_pmu__str_to_event(const char *str);
bool tool_pmu__skip_event(const char *name);
int tool_pmu__num_skip_events(void);
bool tool_pmu__is_memory_event(enum tool_pmu_event ev);
bool tool_pmu__is_sched_stat_event(enum tool_pmu_event ev);

bool tool_pmu__read_event(enum tool_pmu_event ev,
			  struct evsel *evsel,
			  bool system_wide,
			  const char *user_requested_cpu_list,
			  u64 *result);


u64 tool_pmu__cpu_slots_per_cycle(void);

bool perf_pmu__is_tool(const struct perf_pmu *pmu);

bool evsel__is_tool(const struct evsel *evsel);
enum tool_pmu_event evsel__tool_event(const struct evsel *evsel);
const char *evsel__tool_pmu_event_name(const struct evsel *evsel);
int evsel__tool_pmu_prepare_open(struct evsel *evsel,
				 struct perf_cpu_map *cpus,
				 int nthreads);
int evsel__tool_pmu_open(struct evsel *evsel,
			 struct perf_thread_map *threads,
			 int start_cpu_map_idx, int end_cpu_map_idx);
void evsel__tool_pmu_remove_thread_fd(struct evsel *evsel, int nr_cpus,
				      struct perf_thread_map *threads,
				      int nr_threads, int thread_idx);
void evsel__tool_pmu_memory_record_sample(struct evsel *evsel, int cpu_map_idx,
					  int thread, u64 val);
bool evsel__tool_pmu_memory_mean(struct evsel *evsel, int cpu_map_idx,
				 int thread, u64 *mean);
void evsel__tool_pmu_reset_memory_summary(struct evsel *evsel);
int evsel__tool_pmu_enable_cpu(struct evsel *evsel, int cpu_map_idx);
int evsel__tool_pmu_enable(struct evsel *evsel);
int evsel__tool_pmu_disable_cpu(struct evsel *evsel, int cpu_map_idx);
int evsel__tool_pmu_disable(struct evsel *evsel);
int evsel__tool_pmu_read(struct evsel *evsel, int cpu_map_idx, int thread);
void evsel__tool_pmu_exit(struct evsel *evsel);

struct perf_pmu *tool_pmu__new(void);

#endif /* __TOOL_PMU_H */
