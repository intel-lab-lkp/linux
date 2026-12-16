// SPDX-License-Identifier: GPL-2.0-only
#include "cgroup.h"
#include "counts.h"
#include "cputopo.h"
#include "debug.h"
#include "evlist.h"
#include "evsel.h"
#include "pmu.h"
#include "print-events.h"
#include "rlimit.h"
#include "smt.h"
#include "stat.h"
#include "time-utils.h"
#include "tool_pmu.h"
#include "tsc.h"
#include <api/fs/fs.h>
#include <api/io.h>
#include <api/io_dir.h>
#include <internal/threadmap.h>
#include <perf/threadmap.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define INVALID_START_TIME ~0ULL
#define NR_MEMORY_EVENTS \
	(TOOL_PMU__EVENT_MEMORY_USS - TOOL_PMU__EVENT_MEMORY_ANON_HUGE_PAGES + 1)
#define NR_NET_EVENTS \
	(TOOL_PMU__EVENT_NET_TX_COMPRESSED - TOOL_PMU__EVENT_NET_RX_BYTES + 1)

static const char *const tool_pmu__event_names[TOOL_PMU__EVENT_MAX] = {
	NULL,
	"duration_time",
	"user_time",
	"system_time",
	"has_pmem",
	"num_cores",
	"num_cpus",
	"num_cpus_online",
	"num_dies",
	"num_packages",
	"slots",
	"smt_on",
	"system_tsc_freq",
	"core_wide",
	"target_cpu",
	"memory_anon_huge_pages",
	"memory_anonymous",
	"memory_data",
	"memory_file_pmd_mapped",
	"memory_ksm",
	"memory_lazyfree",
	"memory_locked",
	"memory_private_clean",
	"memory_private_dirty",
	"memory_private_hugetlb",
	"memory_pss",
	"memory_pss_anon",
	"memory_pss_dirty",
	"memory_pss_file",
	"memory_pss_shmem",
	"memory_referenced",
	"memory_rss",
	"memory_shared_clean",
	"memory_shared_dirty",
	"memory_shared_hugetlb",
	"memory_shmem_pmd_mapped",
	"memory_size",
	"memory_swap",
	"memory_swap_pss",
	"memory_text",
	"memory_uss",
	"net_rx_bytes",
	"net_rx_packets",
	"net_rx_errors",
	"net_rx_drop",
	"net_rx_fifo",
	"net_rx_frame",
	"net_rx_compressed",
	"net_rx_multicast",
	"net_tx_bytes",
	"net_tx_packets",
	"net_tx_errors",
	"net_tx_drop",
	"net_tx_fifo",
	"net_tx_colls",
	"net_tx_carrier",
	"net_tx_compressed",
	"schedstat_yield",
	"schedstat_schedule",
	"schedstat_schedule_idle",
	"schedstat_wake",
	"schedstat_wake_local",
	"schedstat_runtime",
	"schedstat_wait",
	"schedstat_timeslices",
};

bool tool_pmu__skip_event(const char *name __maybe_unused)
{
#if !defined(__aarch64__)
	/* The slots event should only appear on arm64. */
	if (strcasecmp(name, "slots") == 0)
		return true;
#endif
#if !defined(__i386__) && !defined(__x86_64__)
	/* The system_tsc_freq event should only appear on x86. */
	if (strcasecmp(name, "system_tsc_freq") == 0)
		return true;
#endif
	return false;
}

int tool_pmu__num_skip_events(void)
{
	int num = 0;

#if !defined(__aarch64__)
	num++;
#endif
#if !defined(__i386__) && !defined(__x86_64__)
	num++;
#endif
	return num;
}

const char *tool_pmu__event_to_str(enum tool_pmu_event ev)
{
	if ((ev > TOOL_PMU__EVENT_NONE && ev < TOOL_PMU__EVENT_MAX) &&
	    !tool_pmu__skip_event(tool_pmu__event_names[ev]))
		return tool_pmu__event_names[ev];

	return NULL;
}

enum tool_pmu_event tool_pmu__str_to_event(const char *str)
{
	int i;

	if (tool_pmu__skip_event(str))
		return TOOL_PMU__EVENT_NONE;

	tool_pmu__for_each_event(i) {
		if (!strcasecmp(str, tool_pmu__event_names[i]))
			return i;
	}
	return TOOL_PMU__EVENT_NONE;
}

bool perf_pmu__is_tool(const struct perf_pmu *pmu)
{
	return pmu && pmu->type == PERF_PMU_TYPE_TOOL;
}

bool evsel__is_tool(const struct evsel *evsel)
{
	return perf_pmu__is_tool(evsel->pmu);
}

enum tool_pmu_event evsel__tool_event(const struct evsel *evsel)
{
	if (!evsel__is_tool(evsel))
		return TOOL_PMU__EVENT_NONE;

	return (enum tool_pmu_event)evsel->core.attr.config;
}

const char *evsel__tool_pmu_event_name(const struct evsel *evsel)
{
	return tool_pmu__event_to_str(evsel->core.attr.config);
}

static bool read_until_char(struct io *io, char e)
{
	int c;

	do {
		c = io__get_char(io);
		if (c == -1 && io->eof)
			return false;
	} while (c != e);
	return true;
}

static int read_stat_field(int fd, struct perf_cpu cpu, int field, __u64 *val)
{
	char buf[256];
	struct io io;
	int i;

	io__init(&io, fd, buf, sizeof(buf));

	/* Skip lines to relevant CPU. */
	for (i = -1; i < cpu.cpu; i++) {
		if (!read_until_char(&io, '\n'))
			return -EINVAL;
	}
	/* Skip to "cpu". */
	if (io__get_char(&io) != 'c') return -EINVAL;
	if (io__get_char(&io) != 'p') return -EINVAL;
	if (io__get_char(&io) != 'u') return -EINVAL;

	/* Skip N of cpuN. */
	if (!read_until_char(&io, ' '))
		return -EINVAL;

	i = 1;
	while (true) {
		if (io__get_dec(&io, val) != ' ')
			break;
		if (field == i)
			return 0;
		i++;
	}
	return -EINVAL;
}

#define NR_SCHEDSTAT_EVENTS \
	(TOOL_PMU__EVENT_SCHEDSTAT_TIMESLICES - TOOL_PMU__EVENT_SCHEDSTAT_YIELD + 1)
#define SCHEDSTAT_MAX_CPU 65536

struct schedstat_cpu_entry {
	__u64 vals[NR_SCHEDSTAT_EVENTS];
	bool present;
};

struct schedstat_snapshot {
	size_t nr_cpus;
	size_t cap;
	struct schedstat_cpu_entry *cpus;
};

static void schedstat_snapshot__exit(struct schedstat_snapshot *snap)
{
	free(snap->cpus);
	snap->cpus = NULL;
	snap->nr_cpus = 0;
	snap->cap = 0;
}

bool tool_pmu__is_sched_stat_event(enum tool_pmu_event ev)
{
	return ev >= TOOL_PMU__EVENT_SCHEDSTAT_YIELD &&
	       ev <= TOOL_PMU__EVENT_SCHEDSTAT_TIMESLICES;
}

static bool tool_pmu__schedstat_needs_sysctl(enum tool_pmu_event ev)
{
	return ev >= TOOL_PMU__EVENT_SCHEDSTAT_YIELD &&
	       ev <= TOOL_PMU__EVENT_SCHEDSTAT_WAKE_LOCAL;
}

static void tool_pmu__warn_schedstat_disabled(const char *procfs)
{
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	static bool warned;
	char path[PATH_MAX], val[4];
	ssize_t n;
	int fd;

	pthread_mutex_lock(&lock);
	if (warned) {
		pthread_mutex_unlock(&lock);
		return;
	}
	snprintf(path, sizeof(path), "%s/sys/kernel/sched_schedstats", procfs);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		n = read(fd, val, sizeof(val) - 1);
		close(fd);
		if (n > 0 && val[0] == '0') {
			warned = true;
			pr_warning("Warning: kernel.sched_schedstats is 0; schedstat yield/schedule/wake events will report 0 (enable with: sysctl kernel.sched_schedstats=1)\n");
		}
	}
	pthread_mutex_unlock(&lock);
}

static __u64 tool_pmu__counter_delta(enum tool_pmu_event ev, __u64 cur, __u64 start)
{
	if (ev >= TOOL_PMU__EVENT_SCHEDSTAT_YIELD &&
	    ev <= TOOL_PMU__EVENT_SCHEDSTAT_WAKE_LOCAL)
		return (__u32)(cur - start);
	if (ev == TOOL_PMU__EVENT_SCHEDSTAT_TIMESLICES) {
		if (cur >= start)
			return cur - start;
		if (start <= UINT_MAX && cur <= UINT_MAX)
			return (__u32)(cur - start);
		return cur - start;
	}
	return cur >= start ? cur - start : 0;
}

static int read_u64_dec(struct io *io, __u64 *val, int *term)
{
	int ch = io__get_char(io);

	if (ch < '0' || ch > '9') {
		*term = ch;
		return -EINVAL;
	}

	*val = ch - '0';
	while (true) {
		ch = io__get_char(io);
		if (ch >= '0' && ch <= '9') {
			*val = (*val * 10) + (ch - '0');
		} else {
			*term = ch;
			return 0;
		}
	}
}

static int read_sched_stat_version(struct io *io, __u64 *version)
{
	static const char prefix[] = "version ";
	int term;

	for (size_t i = 0; i < sizeof(prefix) - 1; i++) {
		if (io__get_char(io) != prefix[i])
			return -EINVAL;
	}
	if (read_u64_dec(io, version, &term) || term != '\n')
		return -EINVAL;
	return (*version >= 15 && *version <= 17) ? 0 : -EINVAL;
}

static int tool_pmu__validate_schedstat_version(int fd)
{
	char buf[64];
	struct io io;
	__u64 version;

	io__init(&io, fd, buf, sizeof(buf));
	lseek(fd, 0, SEEK_SET);
	return read_sched_stat_version(&io, &version);
}

static int parse_sched_stat_cpu_line(struct io *io, __u64 vals[NR_SCHEDSTAT_EVENTS])
{
	__u64 v;
	int sep, ret;

	for (int i = 1; i <= 9; i++) {
		ret = read_u64_dec(io, &v, &sep);
		if (ret || (sep != ' ' && sep != '\n' && !(sep == -1 && io->eof))) {
			if (sep != '\n' && !(sep == -1 && io->eof))
				read_until_char(io, '\n');
			return -EINVAL;
		}
		if (i == 1)
			vals[0] = v;
		else if (i >= 3)
			vals[i - 2] = v;
		if (sep == '\n' || (sep == -1 && io->eof))
			return i == 9 ? 0 : -EINVAL;
	}
	read_until_char(io, '\n');
	return 0;
}

static int read_sched_stat_all(int fd, struct schedstat_snapshot *snap)
{
	size_t max_cpu = 0;
	char buf[8192];
	struct io io;
	__u64 version;
	int ch;

	for (size_t i = 0; i < snap->cap; i++)
		snap->cpus[i].present = false;

	io__init(&io, fd, buf, sizeof(buf));
	lseek(fd, 0, SEEK_SET);

	if (read_sched_stat_version(&io, &version)) {
		snap->nr_cpus = 0;
		return -EINVAL;
	}

	while (!((ch = io__get_char(&io)) == -1 && io.eof)) {
		__u64 cpu_num, vals[NR_SCHEDSTAT_EVENTS];
		int c, ret;

		if (ch != 'c') {
			if (ch != '\n')
				read_until_char(&io, '\n');
			continue;
		}
		c = io__get_char(&io);
		if (c != 'p') {
			if (c != '\n' && !(c == -1 && io.eof))
				read_until_char(&io, '\n');
			continue;
		}
		c = io__get_char(&io);
		if (c != 'u') {
			if (c != '\n' && !(c == -1 && io.eof))
				read_until_char(&io, '\n');
			continue;
		}
		ret = read_u64_dec(&io, &cpu_num, &c);
		if (ret || c != ' ' || cpu_num >= SCHEDSTAT_MAX_CPU) {
			if (c != '\n' && !(c == -1 && io.eof))
				read_until_char(&io, '\n');
			continue;
		}
		if (parse_sched_stat_cpu_line(&io, vals))
			continue;

		if (cpu_num >= snap->cap) {
			size_t new_cap = snap->cap ? snap->cap : 64;
			struct schedstat_cpu_entry *tmp;

			while (new_cap <= cpu_num)
				new_cap *= 2;
			if (new_cap > SCHEDSTAT_MAX_CPU)
				new_cap = SCHEDSTAT_MAX_CPU;
			tmp = realloc(snap->cpus, new_cap * sizeof(*tmp));
			if (!tmp) {
				snap->nr_cpus = 0;
				return -ENOMEM;
			}
			memset(tmp + snap->cap, 0,
			       (new_cap - snap->cap) * sizeof(*tmp));
			snap->cpus = tmp;
			snap->cap = new_cap;
		}
		memcpy(snap->cpus[cpu_num].vals, vals, sizeof(vals));
		snap->cpus[cpu_num].present = true;
		if (cpu_num + 1 > max_cpu)
			max_cpu = cpu_num + 1;
	}

	if (!max_cpu) {
		snap->nr_cpus = 0;
		return -EINVAL;
	}
	snap->nr_cpus = max_cpu;
	return 0;
}

static int schedstat_snapshot__lookup(const struct schedstat_snapshot *snap,
				      struct perf_cpu cpu,
				      enum tool_pmu_event ev, __u64 *val)
{
	int ev_idx = ev - TOOL_PMU__EVENT_SCHEDSTAT_YIELD;

	if (!tool_pmu__is_sched_stat_event(ev) || cpu.cpu < 0)
		return -EINVAL;
	if ((size_t)cpu.cpu >= snap->nr_cpus || !snap->cpus[cpu.cpu].present)
		return -ENOENT;
	*val = snap->cpus[cpu.cpu].vals[ev_idx];
	return 0;
}

static int read_pid_stat_field(int fd, int field, __u64 *val)
{
	char buf[256];
	struct io io;
	int c, i;

	io__init(&io, fd, buf, sizeof(buf));
	if (io__get_dec(&io, val) != ' ')
		return -EINVAL;
	if (field == 1)
		return 0;

	/* Skip comm. */
	if (io__get_char(&io) != '(' || !read_until_char(&io, ')'))
		return -EINVAL;
	if (field == 2)
		return -EINVAL; /* String can't be returned. */

	/* Skip state */
	if (io__get_char(&io) != ' ' || io__get_char(&io) == -1)
		return -EINVAL;
	if (field == 3)
		return -EINVAL; /* String can't be returned. */

	/* Loop over numeric fields*/
	if (io__get_char(&io) != ' ')
		return -EINVAL;

	i = 4;
	while (true) {
		c = io__get_dec(&io, val);
		if (c == -1)
			return -EINVAL;
		if (c == -2) {
			/* Assume a -ve was read */
			c = io__get_dec(&io, val);
			*val *= -1;
		}
		if (c != ' ')
			return -EINVAL;
		if (field == i)
			return 0;
		i++;
	}
	return -EINVAL;
}

bool tool_pmu__is_memory_event(enum tool_pmu_event ev)
{
	return ev >= TOOL_PMU__EVENT_MEMORY_ANON_HUGE_PAGES &&
	       ev <= TOOL_PMU__EVENT_MEMORY_USS;
}

static bool tool_pmu__is_statm_event(enum tool_pmu_event ev)
{
	return ev == TOOL_PMU__EVENT_MEMORY_SIZE ||
	       ev == TOOL_PMU__EVENT_MEMORY_RSS ||
	       ev == TOOL_PMU__EVENT_MEMORY_DATA ||
	       ev == TOOL_PMU__EVENT_MEMORY_TEXT;
}

static int tool_pmu__memory_event_idx(enum tool_pmu_event ev)
{
	return ev - TOOL_PMU__EVENT_MEMORY_ANON_HUGE_PAGES;
}

struct smaps_rollup_key {
	const char *key;
	enum tool_pmu_event ev;
};

static const struct smaps_rollup_key smaps_rollup_keys[] = {
	{ "AnonHugePages", TOOL_PMU__EVENT_MEMORY_ANON_HUGE_PAGES },
	{ "Anonymous", TOOL_PMU__EVENT_MEMORY_ANONYMOUS },
	{ "FilePmdMapped", TOOL_PMU__EVENT_MEMORY_FILE_PMD_MAPPED },
	{ "KSM", TOOL_PMU__EVENT_MEMORY_KSM },
	{ "LazyFree", TOOL_PMU__EVENT_MEMORY_LAZYFREE },
	{ "Locked", TOOL_PMU__EVENT_MEMORY_LOCKED },
	{ "Private_Clean", TOOL_PMU__EVENT_MEMORY_PRIVATE_CLEAN },
	{ "Private_Dirty", TOOL_PMU__EVENT_MEMORY_PRIVATE_DIRTY },
	{ "Private_Hugetlb", TOOL_PMU__EVENT_MEMORY_PRIVATE_HUGETLB },
	{ "Pss", TOOL_PMU__EVENT_MEMORY_PSS },
	{ "Pss_Anon", TOOL_PMU__EVENT_MEMORY_PSS_ANON },
	{ "Pss_Dirty", TOOL_PMU__EVENT_MEMORY_PSS_DIRTY },
	{ "Pss_File", TOOL_PMU__EVENT_MEMORY_PSS_FILE },
	{ "Pss_Shmem", TOOL_PMU__EVENT_MEMORY_PSS_SHMEM },
	{ "Referenced", TOOL_PMU__EVENT_MEMORY_REFERENCED },
	{ "Shared_Clean", TOOL_PMU__EVENT_MEMORY_SHARED_CLEAN },
	{ "Shared_Dirty", TOOL_PMU__EVENT_MEMORY_SHARED_DIRTY },
	{ "Shared_Hugetlb", TOOL_PMU__EVENT_MEMORY_SHARED_HUGETLB },
	{ "ShmemPmdMapped", TOOL_PMU__EVENT_MEMORY_SHMEM_PMD_MAPPED },
	{ "Swap", TOOL_PMU__EVENT_MEMORY_SWAP },
	{ "SwapPss", TOOL_PMU__EVENT_MEMORY_SWAP_PSS },
};

static int read_proc_status_u64(struct io *io, const char *key, u64 *val)
{
	int ch;

	while (!((ch = io__get_char(io)) == -1 && io->eof)) {
		/* Check if line starts with key */
		if (ch == key[0]) {
			const char *k = key + 1;

			while (*k && (ch = io__get_char(io)) == *k)
				k++;

			if (!*k) {
				/* Found key, skip whitespace */
				while ((ch = io__get_char(io)) == ' ' || ch == '\t')
					;
				/* Read value */
				if (ch >= '0' && ch <= '9') {
					*val = ch - '0';
					while ((ch = io__get_char(io)) >= '0' && ch <= '9')
						*val = *val * 10 + (ch - '0');
					if (ch != '\n' && !(ch == -1 && io->eof))
						read_until_char(io, '\n');
					return 0;
				}
			}
		}
		/* Skip rest of line */
		if (ch != '\n' && !(ch == -1 && io->eof))
			read_until_char(io, '\n');
	}
	return -EINVAL;
}

static int read_pid_tgid(int dir_fd, int *tgid)
{
	char buf[1024];
	struct io io;
	u64 val;
	int fd, ret, saved_errno;

	fd = openat(dir_fd, "status", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return errno == ENOENT ? -ESRCH : -errno;

	errno = 0;
	io__init(&io, fd, buf, sizeof(buf));
	ret = read_proc_status_u64(&io, "Tgid:", &val);
	saved_errno = errno;
	close(fd);
	if (!ret) {
		*tgid = (int)val;
		return 0;
	}
	if (saved_errno == ESRCH || saved_errno == ENOENT ||
	    faccessat(dir_fd, "stat", F_OK, 0) < 0)
		return -ESRCH;
	return saved_errno ? -saved_errno : ret;
}

static int read_smaps_rollup_all(int fd, u64 vals[NR_MEMORY_EVENTS], u32 *present_mask)
{
	char buf[4096], key[32];
	struct io io;
	int ch;

	memset(vals, 0, sizeof(u64) * NR_MEMORY_EVENTS);
	*present_mask = 0;
	io__init(&io, fd, buf, sizeof(buf));

	while (!((ch = io__get_char(&io)) == -1 && io.eof)) {
		size_t len = 0;

		while (ch != ':' && ch != '\n' && !(ch == -1 && io.eof)) {
			if (len + 1 < sizeof(key))
				key[len++] = ch;
			ch = io__get_char(&io);
		}
		if (ch == ':') {
			u64 v = 0;

			key[len] = '\0';
			while ((ch = io__get_char(&io)) == ' ' || ch == '\t')
				;
			if (ch >= '0' && ch <= '9') {
				v = ch - '0';
				while ((ch = io__get_char(&io)) >= '0' && ch <= '9')
					v = v * 10 + (ch - '0');
				for (size_t i = 0; i < ARRAY_SIZE(smaps_rollup_keys); i++) {
					if (!strcmp(key, smaps_rollup_keys[i].key)) {
						int idx = tool_pmu__memory_event_idx(
							smaps_rollup_keys[i].ev);

						vals[idx] = v * 1024;
						*present_mask |= 1U << idx;
						break;
					}
				}
			}
		}
		if (ch != '\n' && !(ch == -1 && io.eof))
			read_until_char(&io, '\n');
	}

	if ((*present_mask & (1U << tool_pmu__memory_event_idx(
			      TOOL_PMU__EVENT_MEMORY_PRIVATE_CLEAN))) &&
	    (*present_mask & (1U << tool_pmu__memory_event_idx(
			      TOOL_PMU__EVENT_MEMORY_PRIVATE_DIRTY)))) {
		int pc = tool_pmu__memory_event_idx(TOOL_PMU__EVENT_MEMORY_PRIVATE_CLEAN);
		int pd = tool_pmu__memory_event_idx(TOOL_PMU__EVENT_MEMORY_PRIVATE_DIRTY);
		int uss = tool_pmu__memory_event_idx(TOOL_PMU__EVENT_MEMORY_USS);

		vals[uss] = vals[pc] + vals[pd];
		*present_mask |= 1U << uss;
	}

	return *present_mask ? 0 : -EINVAL;
}

static int read_statm_all(int fd, u64 vals[NR_MEMORY_EVENTS], u32 *present_mask)
{
	long page_sz = sysconf(_SC_PAGE_SIZE);
	char buf[128];
	struct io io;
	__u64 size, res, shared, text, lib, data;

	if (page_sz <= 0)
		return -EINVAL;

	memset(vals, 0, sizeof(u64) * NR_MEMORY_EVENTS);
	*present_mask = 0;
	io__init(&io, fd, buf, sizeof(buf));

	if (io__get_dec(&io, &size) != ' ' ||
	    io__get_dec(&io, &res) != ' ' ||
	    io__get_dec(&io, &shared) != ' ' ||
	    io__get_dec(&io, &text) != ' ' ||
	    io__get_dec(&io, &lib) != ' ' ||
	    io__get_dec(&io, &data) < 0)
		return -EINVAL;

	vals[tool_pmu__memory_event_idx(TOOL_PMU__EVENT_MEMORY_SIZE)] = size * page_sz;
	vals[tool_pmu__memory_event_idx(TOOL_PMU__EVENT_MEMORY_RSS)] = res * page_sz;
	vals[tool_pmu__memory_event_idx(TOOL_PMU__EVENT_MEMORY_TEXT)] = text * page_sz;
	vals[tool_pmu__memory_event_idx(TOOL_PMU__EVENT_MEMORY_DATA)] = data * page_sz;
	*present_mask = (1U << tool_pmu__memory_event_idx(TOOL_PMU__EVENT_MEMORY_SIZE)) |
			(1U << tool_pmu__memory_event_idx(TOOL_PMU__EVENT_MEMORY_RSS)) |
			(1U << tool_pmu__memory_event_idx(TOOL_PMU__EVENT_MEMORY_TEXT)) |
			(1U << tool_pmu__memory_event_idx(TOOL_PMU__EVENT_MEMORY_DATA));
	return 0;
}

static int read_pid_memory_all(int dir_fd, bool is_statm,
			       u64 vals[NR_MEMORY_EVENTS], u32 *present_mask)
{
	int fd, ret;

	fd = openat(dir_fd, is_statm ? "statm" : "smaps_rollup", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	ret = is_statm ? read_statm_all(fd, vals, present_mask)
		       : read_smaps_rollup_all(fd, vals, present_mask);
	close(fd);
	return ret;
}

struct tool_pmu_memory_snapshot {
	u64 val;
	u64 sum_hi;
	u64 sum_lo;
	u64 samples;
	int tgid;
	int err;
	bool valid;
};

static u64 u128_div_u64(u64 hi, u64 lo, u64 d)
{
	u64 q = 0, rem = hi;

	if (!hi)
		return lo / d;

	for (int i = 63; i >= 0; i--) {
		u64 carry = rem >> 63;

		rem = (rem << 1) | ((lo >> i) & 1ULL);
		if (carry || rem >= d) {
			rem -= d;
			q |= 1ULL << i;
		}
	}
	return q;
}

void evsel__tool_pmu_memory_record_sample(struct evsel *evsel, int cpu_map_idx,
					  int thread, u64 val)
{
	struct tool_pmu_memory_snapshot *snap;

	if (cpu_map_idx != 0 || !evsel->memory_stat.snapshots ||
	    thread < 0 || thread >= xyarray__max_y(evsel->memory_stat.snapshots))
		return;

	snap = xyarray__entry(evsel->memory_stat.snapshots, 0, thread);
	if (snap->samples == UINT64_MAX)
		return;

	snap->sum_lo += val;
	if (snap->sum_lo < val)
		snap->sum_hi++;
	snap->samples++;
}

bool evsel__tool_pmu_memory_mean(struct evsel *evsel, int cpu_map_idx,
				 int thread, u64 *mean)
{
	struct tool_pmu_memory_snapshot *snap;

	if (cpu_map_idx != 0 || !evsel->memory_stat.snapshots ||
	    thread < 0 || thread >= xyarray__max_y(evsel->memory_stat.snapshots))
		return false;

	snap = xyarray__entry(evsel->memory_stat.snapshots, 0, thread);
	if (!snap->samples)
		return false;

	*mean = u128_div_u64(snap->sum_hi, snap->sum_lo, snap->samples);
	return true;
}

void evsel__tool_pmu_reset_memory_summary(struct evsel *evsel)
{
	int nthreads;

	if (!evsel->memory_stat.snapshots)
		return;

	nthreads = xyarray__max_y(evsel->memory_stat.snapshots);
	for (int thread = 0; thread < nthreads; thread++) {
		struct tool_pmu_memory_snapshot *snap =
			xyarray__entry(evsel->memory_stat.snapshots, 0, thread);

		snap->sum_hi = 0;
		snap->sum_lo = 0;
		snap->samples = 0;
	}
}

static bool tool_pmu__is_net_event(enum tool_pmu_event ev)
{
	return ev >= TOOL_PMU__EVENT_NET_RX_BYTES &&
	       ev <= TOOL_PMU__EVENT_NET_TX_COMPRESSED;
}

static int tool_pmu__net_event_idx(enum tool_pmu_event ev)
{
	return ev - TOOL_PMU__EVENT_NET_RX_BYTES;
}

static bool tool_pmu__has_start_times(enum tool_pmu_event ev)
{
	return ev == TOOL_PMU__EVENT_USER_TIME ||
	       ev == TOOL_PMU__EVENT_SYSTEM_TIME ||
	       tool_pmu__is_net_event(ev) ||
	       tool_pmu__is_sched_stat_event(ev);
}

static int read_net_dev_col(struct io *io, __u64 *val, int *term)
{
	int ch;

	do {
		ch = io__get_char(io);
		if ((ch == -1 && io->eof) || ch == '\n') {
			*term = ch;
			return -EINVAL;
		}
	} while (ch == ' ' || ch == '\t');

	if (ch < '0' || ch > '9') {
		*term = ch;
		return -EINVAL;
	}

	*val = ch - '0';
	while (true) {
		ch = io__get_char(io);
		if (ch >= '0' && ch <= '9') {
			*val = (*val * 10) + (ch - '0');
		} else {
			*term = ch;
			return 0;
		}
	}
}

static int read_net_dev_all(int fd, __u64 vals[NR_NET_EVENTS])
{
	struct io io;
	char buf[4096];

	memset(vals, 0, sizeof(__u64) * NR_NET_EVENTS);
	io__init(&io, fd, buf, sizeof(buf));
	lseek(fd, 0, SEEK_SET);

	/*
	 * Drop two header lines:
	 * Inter-|   Receive                                                |  Transmit
	 *  face |bytes    packets errs drop fifo frame compressed multicast|bytes ...
	 */
	if (!read_until_char(&io, '\n'))
		return -EINVAL;
	if (!read_until_char(&io, '\n'))
		return -EINVAL;

	while (true) {
		int ch = io__get_char(&io);
		int i, term = 0;
		__u64 v;

		if (ch == -1 && io.eof)
			break;
		while (ch == ' ' || ch == '\t')
			ch = io__get_char(&io);
		if (ch == -1 && io.eof)
			break;
		while (ch != ':' && !(ch == -1 && io.eof) && ch != '\n')
			ch = io__get_char(&io);
		if (ch != ':') {
			if (ch == '\n')
				continue;
			if (ch == -1 && io.eof)
				break;
			read_until_char(&io, '\n');
			continue;
		}
		for (i = 0; i < NR_NET_EVENTS; i++) {
			if (read_net_dev_col(&io, &v, &term))
				break;
			if (vals[i] > UINT64_MAX - v)
				vals[i] = UINT64_MAX;
			else
				vals[i] += v;
			if (term == '\n' || (term == -1 && io.eof))
				break;
		}
		if (term != '\n' && !(term == -1 && io.eof))
			read_until_char(&io, '\n');
		if (term == -1 && io.eof)
			break;
	}
	return 0;
}

int evsel__tool_pmu_prepare_open(struct evsel *evsel,
				 struct perf_cpu_map *cpus,
				 int nthreads)
{
	enum tool_pmu_event ev = evsel__tool_event(evsel);

	if (tool_pmu__has_start_times(ev)) {
		int nr_cpus = perf_cpu_map__nr(cpus);

		if (evsel->process_time.start_times &&
		    (xyarray__max_x(evsel->process_time.start_times) < nr_cpus ||
		     xyarray__max_y(evsel->process_time.start_times) < nthreads)) {
			xyarray__delete(evsel->process_time.start_times);
			evsel->process_time.start_times = NULL;
		}
		if (!evsel->process_time.start_times) {
			evsel->process_time.start_times =
				xyarray__new(nr_cpus, nthreads, sizeof(__u64));
			if (!evsel->process_time.start_times)
				return -ENOMEM;
		}
		if (evsel->process_time.accumulated_times &&
		    (xyarray__max_x(evsel->process_time.accumulated_times) < nr_cpus ||
		     xyarray__max_y(evsel->process_time.accumulated_times) < nthreads)) {
			xyarray__delete(evsel->process_time.accumulated_times);
			evsel->process_time.accumulated_times = NULL;
		}
		if (!evsel->process_time.accumulated_times) {
			evsel->process_time.accumulated_times =
				xyarray__new(nr_cpus, nthreads, sizeof(__u64));
			if (!evsel->process_time.accumulated_times)
				return -ENOMEM;
		}
	} else if (tool_pmu__is_memory_event(ev)) {
		if (evsel->memory_stat.snapshots &&
		    xyarray__max_y(evsel->memory_stat.snapshots) < nthreads) {
			xyarray__delete(evsel->memory_stat.snapshots);
			evsel->memory_stat.snapshots = NULL;
		}
		if (!evsel->memory_stat.snapshots) {
			evsel->memory_stat.snapshots =
				xyarray__new(1, nthreads, sizeof(struct tool_pmu_memory_snapshot));
			if (!evsel->memory_stat.snapshots)
				return -ENOMEM;
		}
	}
	return 0;
}

#define FD(e, x, y) (*(int *)xyarray__entry(e->core.fd, x, y))

static int tool_pmu__read_stat(struct evsel *evsel, int cpu_map_idx, int thread,
			       __u64 *val)
{
	enum tool_pmu_event ev = evsel__tool_event(evsel);
	bool system = ev == TOOL_PMU__EVENT_SYSTEM_TIME;
	int *fd_ptr = evsel->core.fd ? xyarray__entry(evsel->core.fd, cpu_map_idx, thread) : NULL;
	int fd = fd_ptr ? *fd_ptr : -1;
	int err = 0;

	if (fd < 0) {
		*val = 0;
		return 0;
	}

	if (tool_pmu__is_net_event(ev)) {
		__u64 vals[NR_NET_EVENTS];

		if (cpu_map_idx != 0 || thread != 0) {
			*val = 0;
			return 0;
		}
		err = read_net_dev_all(fd, vals);
		if (err)
			return err;
		*val = vals[tool_pmu__net_event_idx(ev)];
		return 0;
	}

	lseek(fd, 0, SEEK_SET);
	if (evsel->pid_stat) {
		if (cpu_map_idx == 0)
			err = read_pid_stat_field(fd, system ? 15 : 14, val);
		else
			*val = 0;
	} else {
		if (thread == 0) {
			struct perf_cpu cpu = perf_cpu_map__cpu(evsel->core.cpus, cpu_map_idx);

			err = read_stat_field(fd, cpu, system ? 3 : 1, val);
		} else {
			*val = 0;
		}
	}
	return err;
}

/*
 * Probe whether @dir_fd references a task with a live mm and an openable @file.
 * Returns 1 if live and openable, 0 if the task still exists with a NULL mm
 * (e.g. a zombie thread-group leader or kernel thread), or a negative errno.
 */
static int memory_dir_probe_mm(int dir_fd, const char *file)
{
	u64 vals[NR_MEMORY_EVENTS];
	u32 present;
	int fd, ret;

	fd = openat(dir_fd, "statm", O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		int err = -errno;

		if (err == -ENOENT && faccessat(dir_fd, "stat", F_OK, 0) < 0)
			return -ESRCH;
		return err;
	}
	ret = read_statm_all(fd, vals, &present);
	close(fd);
	if (ret) {
		if (faccessat(dir_fd, "stat", F_OK, 0) < 0)
			return -ESRCH;
		return ret;
	}
	if (vals[tool_pmu__memory_event_idx(TOOL_PMU__EVENT_MEMORY_SIZE)] == 0)
		return 0;

	if (!strcmp(file, "statm"))
		return 1;

	fd = openat(dir_fd, file, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		int err = -errno;

		if (err == -ENOENT && faccessat(dir_fd, "stat", F_OK, 0) < 0)
			return -ESRCH;
		if (err == -ESRCH && faccessat(dir_fd, "stat", F_OK, 0) == 0)
			return 0;
		return err;
	}
	close(fd);
	return 1;
}

static bool memory_dir_has_sibling_after(int dir_fd,
					 struct perf_thread_map *threads,
					 int thread)
{
	int nthreads = threads ? perf_thread_map__nr(threads) : 0;
	struct stat st;
	char buf[64];

	/*
	 * procfs sets /proc/<pid>/task st_nlink to 2 + nr_threads; skip the
	 * scan for single-threaded tasks (such as kernel threads under -a
	 * --per-thread).
	 */
	if (fstatat(dir_fd, "task", &st, 0) < 0 || st.st_nlink <= 3)
		return false;

	for (int t = thread + 1; t < nthreads; t++) {
		int tid = perf_thread_map__pid(threads, t);

		if (tid <= 0)
			continue;
		snprintf(buf, sizeof(buf), "task/%d", tid);
		if (faccessat(dir_fd, buf, F_OK, 0) == 0)
			return true;
	}
	return false;
}

static int open_memory_pid_dir(enum tool_pmu_event ev, int pid,
			       struct perf_thread_map *threads, int thread,
			       int *seen_tgids, size_t seen_tgids_cap,
			       int *out_fd, int *out_tgid)
{
	const char *procfs = procfs__mountpoint();
	const char *file = tool_pmu__is_statm_event(ev) ? "statm" : "smaps_rollup";
	bool redirected = false;
	int dir_fd, tgid = -1;
	char buf[PATH_MAX];

	*out_fd = -1;
	if (out_tgid)
		*out_tgid = -1;
	if (!procfs)
		return -ENOENT;

	snprintf(buf, sizeof(buf), "%s/%d", procfs, pid);
	dir_fd = open(buf, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dir_fd < 0)
		return errno == ENOENT ? -ESRCH : -errno;

	if (seen_tgids && seen_tgids_cap) {
		int err = read_pid_tgid(dir_fd, &tgid);
		size_t mask = seen_tgids_cap - 1;
		size_t slot;

		if (err) {
			close(dir_fd);
			return err;
		}
		if (out_tgid)
			*out_tgid = tgid;
		if (tgid > 0) {
			slot = ((size_t)tgid * 2654435761U) & mask;
			while (seen_tgids[slot]) {
				if (seen_tgids[slot] == tgid) {
					close(dir_fd);
					return 0;
				}
				slot = (slot + 1) & mask;
			}
		}
		if (tgid > 0 && tgid != pid) {
			int tgid_fd;

			snprintf(buf, sizeof(buf), "%s/%d", procfs, tgid);
			tgid_fd = open(buf, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
			if (tgid_fd >= 0) {
				int check_tgid = -1;

				/*
				 * Re-verify dir_fd is still alive in the same
				 * thread group after opening tgid_fd so a
				 * recycled PID cannot redirect to an unrelated
				 * process.
				 */
				snprintf(buf, sizeof(buf), "task/%d", pid);
				if (faccessat(tgid_fd, buf, F_OK, 0) == 0 &&
				    read_pid_tgid(dir_fd, &check_tgid) == 0 &&
				    check_tgid == tgid &&
				    memory_dir_probe_mm(tgid_fd, file) == 1) {
					close(dir_fd);
					dir_fd = tgid_fd;
					redirected = true;
				} else {
					close(tgid_fd);
				}
			}
		}
	}

	if (!redirected) {
		int probe = memory_dir_probe_mm(dir_fd, file);

		if (probe < 0) {
			close(dir_fd);
			return probe;
		}
		if (probe == 0) {
			/*
			 * Skip a NULL-mm thread (such as a zombie thread-group
			 * leader after pthread_exit()) without recording its
			 * tgid so a live sibling later in @threads opens it.
			 */
			if (seen_tgids && seen_tgids_cap && tgid > 0 &&
			    memory_dir_has_sibling_after(dir_fd, threads, thread)) {
				close(dir_fd);
				return 0;
			}
			if (!tool_pmu__is_statm_event(ev)) {
				int test_fd = openat(dir_fd, file, O_RDONLY | O_CLOEXEC);

				if (test_fd < 0) {
					int err = -errno;

					if (err == -ENOENT &&
					    faccessat(dir_fd, "stat", F_OK, 0) < 0)
						err = -ESRCH;
					close(dir_fd);
					return err;
				}
				close(test_fd);
			}
		}
	}

	if (seen_tgids && seen_tgids_cap && tgid > 0) {
		size_t mask = seen_tgids_cap - 1;
		size_t slot = ((size_t)tgid * 2654435761U) & mask;

		while (seen_tgids[slot] && seen_tgids[slot] != tgid)
			slot = (slot + 1) & mask;
		seen_tgids[slot] = tgid;
	}

	*out_fd = dir_fd;
	return 0;
}

/*
 * Try to hand off or reopen @old_fd for a surviving sibling thread sharing the
 * same tgid. Consumes (transfers or closes) @old_fd.
 */
static void tool_pmu__transfer_memory_fd(struct evsel *evsel,
					 struct perf_thread_map *threads,
					 int fd_nr, int snap_nr,
					 int thread_idx, int old_fd)
{
	enum tool_pmu_event ev = evsel__tool_event(evsel);
	const char *file = tool_pmu__is_statm_event(ev) ? "statm" : "smaps_rollup";
	bool old_fd_live;
	int old_tgid = -1, limit;

	if (evsel->memory_stat.snapshots && thread_idx < snap_nr) {
		struct tool_pmu_memory_snapshot *snap =
			xyarray__entry(evsel->memory_stat.snapshots, 0, thread_idx);

		old_tgid = snap->tgid;
	}
	if (old_tgid <= 0)
		read_pid_tgid(old_fd, &old_tgid);
	if (old_tgid <= 0 || !threads)
		goto out_close;

	old_fd_live = memory_dir_probe_mm(old_fd, file) == 1;
	limit = perf_thread_map__nr(threads);
	if (fd_nr < limit)
		limit = fd_nr;

	for (int t = 0; t < limit; t++) {
		int t_tgid = -1, pid_t, new_fd = -1;
		int tmp_seen[2] = { 0, 0 };
		char buf[64];

		if (t == thread_idx || FD(evsel, 0, t) >= 0)
			continue;
		if (evsel->memory_stat.snapshots && t < snap_nr) {
			struct tool_pmu_memory_snapshot *t_snap =
				xyarray__entry(evsel->memory_stat.snapshots, 0, t);

			t_tgid = t_snap->tgid;
		}
		if (t_tgid != old_tgid)
			continue;

		pid_t = perf_thread_map__pid(threads, t);
		if (pid_t <= 0)
			continue;

		if (old_fd_live) {
			snprintf(buf, sizeof(buf), "task/%d", pid_t);
			if (faccessat(old_fd, buf, F_OK, 0) == 0) {
				FD(evsel, 0, t) = old_fd;
				return;
			}
		}
		if (open_memory_pid_dir(ev, pid_t, threads, t, tmp_seen,
					ARRAY_SIZE(tmp_seen), &new_fd, NULL) == 0 &&
		    new_fd >= 0) {
			FD(evsel, 0, t) = new_fd;
			break;
		}
	}
out_close:
	close(old_fd);
}

void evsel__tool_pmu_remove_thread_fd(struct evsel *evsel, int nr_cpus,
				      struct perf_thread_map *threads,
				      int nr_threads, int thread_idx)
{
	int max_cpus = evsel->core.fd ? xyarray__max_x(evsel->core.fd) : 0;
	int fd_nr = evsel->core.fd ? xyarray__max_y(evsel->core.fd) : 0;
	int snap_nr = evsel->memory_stat.snapshots ?
		xyarray__max_y(evsel->memory_stat.snapshots) : 0;

	if (!evsel->pid_stat || thread_idx < 0)
		return;

	if (nr_cpus > max_cpus)
		nr_cpus = max_cpus;
	if (nr_threads < fd_nr)
		fd_nr = nr_threads;
	if (nr_threads < snap_nr)
		snap_nr = nr_threads;

	if (evsel->core.fd && nr_cpus > 0 && thread_idx < fd_nr) {
		int old_fd = FD(evsel, 0, thread_idx);

		if (old_fd >= 0) {
			FD(evsel, 0, thread_idx) = -1;
			tool_pmu__transfer_memory_fd(evsel, threads, fd_nr, snap_nr,
						     thread_idx, old_fd);
		}

		for (int cpu = 0; cpu < nr_cpus; cpu++) {
			if (cpu > 0 && FD(evsel, cpu, thread_idx) >= 0)
				close(FD(evsel, cpu, thread_idx));
			for (int t = thread_idx; t < fd_nr - 1; t++)
				FD(evsel, cpu, t) = FD(evsel, cpu, t + 1);
			FD(evsel, cpu, fd_nr - 1) = -1;
		}
	}

	if (evsel->memory_stat.snapshots && thread_idx < snap_nr) {
		struct tool_pmu_memory_snapshot *last;

		for (int t = thread_idx; t < snap_nr - 1; t++) {
			struct tool_pmu_memory_snapshot *dst =
				xyarray__entry(evsel->memory_stat.snapshots, 0, t);
			struct tool_pmu_memory_snapshot *src =
				xyarray__entry(evsel->memory_stat.snapshots, 0, t + 1);

			*dst = *src;
		}
		last = xyarray__entry(evsel->memory_stat.snapshots, 0, snap_nr - 1);
		memset(last, 0, sizeof(*last));
		last->tgid = -1;
	}
}

static bool tool_pmu__is_initially_disabled(const struct evsel *evsel)
{
	const struct evsel *leader = evsel__leader(evsel);

	return evsel->core.attr.disabled || (leader && leader->core.attr.disabled);
}

static int tool_pmu__schedstat_open_start_time(struct evsel *evsel,
					       enum tool_pmu_event ev,
					       int idx, int thread,
					       struct schedstat_snapshot *snap,
					       bool *snap_loaded,
					       __u64 *start_time)
{
	int sfd = (evsel->core.fd && xyarray__max_x(evsel->core.fd) > 0 &&
		   xyarray__max_y(evsel->core.fd) > 0) ? FD(evsel, 0, 0) : -1;
	int err;

	if (thread != 0 || sfd < 0 || idx < 0 ||
	    (unsigned int)idx >= perf_cpu_map__nr(evsel->core.cpus)) {
		*start_time = 0;
		return 0;
	}

	if (!*snap_loaded) {
		err = read_sched_stat_all(sfd, snap);
		if (err)
			return err;
		*snap_loaded = true;
	}

	err = schedstat_snapshot__lookup(snap, perf_cpu_map__cpu(evsel->core.cpus, idx),
					 ev, start_time);
	if (err == -ENOENT) {
		*start_time = INVALID_START_TIME;
		return 0;
	}
	return err;
}

static int evsel__tool_pmu_open_one(struct evsel *evsel, enum tool_pmu_event ev,
				    int pid, int idx, int thread,
				    struct perf_thread_map *threads,
				    int *seen_tgids, size_t seen_tgids_cap,
				    struct schedstat_snapshot *schedstat_snap,
				    bool *schedstat_snap_loaded)
{
	if (evsel->core.attr.sample_period) /* no sampling */
		return -EINVAL;

	if (tool_pmu__has_start_times(ev)) {
		const char *procfs = procfs__mountpoint();
		__u64 *start_time = NULL;
		__u64 *accumulated_time = NULL;
		char buf[PATH_MAX];
		int fd = -1, err = 0;

		if (!procfs)
			return -ENOENT;
		if (tool_pmu__is_net_event(ev)) {
			if (pid > -1 || evsel->cgrp)
				return -EINVAL;
			if (idx == 0 && thread == 0) {
				snprintf(buf, sizeof(buf), "%s/net/dev", procfs);
				fd = open(buf, O_RDONLY | O_CLOEXEC);
				if (fd < 0)
					return -errno;
			}
		} else if (tool_pmu__is_sched_stat_event(ev)) {
			if (pid > -1 || evsel->cgrp)
				return -EINVAL;
			if (idx == 0 && thread == 0) {
				snprintf(buf, sizeof(buf), "%s/schedstat", procfs);
				fd = open(buf, O_RDONLY | O_CLOEXEC);
				if (fd < 0)
					return -errno;
				err = tool_pmu__validate_schedstat_version(fd);
				if (err) {
					close(fd);
					return err;
				}
				if (tool_pmu__schedstat_needs_sysctl(ev))
					tool_pmu__warn_schedstat_disabled(procfs);
			}
		} else {
			if (pid > -1) {
				snprintf(buf, sizeof(buf), "%s/%d/stat", procfs, pid);
				evsel->pid_stat = true;
			} else {
				snprintf(buf, sizeof(buf), "%s/stat", procfs);
			}
			fd = open(buf, O_RDONLY | O_CLOEXEC);
			if (fd < 0)
				return -errno;
		}
		FD(evsel, idx, thread) = fd;
		start_time = xyarray__entry(evsel->process_time.start_times, idx, thread);
		accumulated_time = xyarray__entry(evsel->process_time.accumulated_times,
						  idx, thread);
		*accumulated_time = 0;

		if (tool_pmu__is_initially_disabled(evsel)) {
			evsel->disabled = true;
			evsel->process_time.synced_disabled = true;
			*start_time = INVALID_START_TIME;
		} else {
			evsel->disabled = false;
			evsel->process_time.synced_disabled = false;
			if (tool_pmu__is_sched_stat_event(ev)) {
				err = tool_pmu__schedstat_open_start_time(evsel, ev, idx, thread,
									  schedstat_snap,
									  schedstat_snap_loaded,
									  start_time);
			} else {
				err = tool_pmu__read_stat(evsel, idx, thread, start_time);
			}
			if (err) {
				if (fd >= 0)
					close(fd);
				FD(evsel, idx, thread) = -1;
				return err;
			}
		}
	} else if (tool_pmu__is_memory_event(ev)) {
		int fd = -1;

		if (evsel->cgrp)
			return -EINVAL;

		evsel->disabled = tool_pmu__is_initially_disabled(evsel);
		if (idx == 0 && evsel->memory_stat.snapshots &&
		    thread < xyarray__max_y(evsel->memory_stat.snapshots)) {
			struct tool_pmu_memory_snapshot *snap =
				xyarray__entry(evsel->memory_stat.snapshots, 0, thread);

			memset(snap, 0, sizeof(*snap));
			snap->tgid = -1;
		}
		if (pid > -1) {
			evsel->pid_stat = true;
			if (idx == 0) {
				int tgid = -1;
				int err = open_memory_pid_dir(ev, pid, threads, thread,
							      seen_tgids, seen_tgids_cap,
							      &fd, &tgid);

				if (err)
					return err;
				if (evsel->memory_stat.snapshots &&
				    thread < xyarray__max_y(evsel->memory_stat.snapshots)) {
					struct tool_pmu_memory_snapshot *snap =
						xyarray__entry(evsel->memory_stat.snapshots,
							       0, thread);

					snap->tgid = tgid;
				}
			}
		}
		/*
		 * For per-process, FD holds /proc/<pid> directory fd so
		 * smaps_rollup/statm are opened on read (avoiding caching a
		 * pre-exec mm_struct), or -1 for deduplicated sibling threads.
		 * For system-wide (pid == -1), we aggregate in read().
		 */
		FD(evsel, idx, thread) = fd;
	}
	return 0;
}

int evsel__tool_pmu_open(struct evsel *evsel,
			 struct perf_thread_map *threads,
			 int start_cpu_map_idx, int end_cpu_map_idx)
{
	enum tool_pmu_event ev = evsel__tool_event(evsel);
	enum rlimit_action set_rlimit = NO_CHANGE;
	int pid = -1, idx = 0, thread = 0, nthreads, err = 0;
	int *seen_tgids = NULL;
	size_t seen_tgids_cap = 0;
	struct schedstat_snapshot schedstat_snap = {};
	bool schedstat_snap_loaded = false;

	if (ev == TOOL_PMU__EVENT_NUM_CPUS) {
		if (evsel->core.attr.sample_period) { /* no sampling */
			errno = EINVAL;
			return -EINVAL;
		}
		return 0;
	}

	if (ev == TOOL_PMU__EVENT_DURATION_TIME) {
		if (evsel->core.attr.sample_period) { /* no sampling */
			errno = EINVAL;
			return -EINVAL;
		}
		evsel->duration_time.accumulated_time = 0;
		if (tool_pmu__is_initially_disabled(evsel)) {
			evsel->disabled = true;
			evsel->duration_time.start_time = INVALID_START_TIME;
		} else {
			evsel->disabled = false;
			evsel->duration_time.start_time = rdclock();
		}
		return 0;
	}

	if (evsel->cgrp)
		pid = evsel->cgrp->fd;

	nthreads = perf_thread_map__nr(threads);
	if (tool_pmu__is_memory_event(ev) && !evsel->cgrp && !evsel->core.system_wide &&
	    nthreads > 1 && start_cpu_map_idx == 0 && end_cpu_map_idx > 0) {
		size_t min_cap;

		if ((size_t)nthreads > SIZE_MAX / 4 / sizeof(*seen_tgids)) {
			errno = ENOMEM;
			return -ENOMEM;
		}
		min_cap = (size_t)nthreads * 2;
		seen_tgids_cap = 16;
		while (seen_tgids_cap < min_cap)
			seen_tgids_cap <<= 1;
		seen_tgids = calloc(seen_tgids_cap, sizeof(*seen_tgids));
		if (!seen_tgids) {
			errno = ENOMEM;
			return -ENOMEM;
		}
	}

	for (idx = start_cpu_map_idx; idx < end_cpu_map_idx; idx++) {
		for (thread = 0; thread < nthreads; thread++) {
retry_open:
			if (thread >= nthreads)
				break;
			if (!evsel->cgrp && !evsel->core.system_wide)
				pid = perf_thread_map__pid(threads, thread);

			err = evsel__tool_pmu_open_one(evsel, ev, pid, idx, thread,
						       threads, seen_tgids, seen_tgids_cap,
						       &schedstat_snap,
						       &schedstat_snap_loaded);
			if (err) {
				if (evsel__ignore_missing_thread(evsel, end_cpu_map_idx,
								 idx, threads, thread,
								 err)) {
					nthreads--;
					err = 0;
					goto retry_open;
				}
				if (err == -EMFILE && rlimit__increase_nofile(&set_rlimit)) {
					err = 0;
					goto retry_open;
				}
				goto out_close;
			}
			set_rlimit = NO_CHANGE;
		}
	}
	schedstat_snapshot__exit(&schedstat_snap);
	free(seen_tgids);
	return 0;
out_close:
	schedstat_snapshot__exit(&schedstat_snap);
	free(seen_tgids);
	if (err)
		threads->err_thread = thread;

	do {
		while (--thread >= 0) {
			if (FD(evsel, idx, thread) >= 0)
				close(FD(evsel, idx, thread));
			FD(evsel, idx, thread) = -1;
		}
		thread = nthreads;
	} while (--idx >= start_cpu_map_idx);
	errno = -err;
	return err;
}

#if !defined(__i386__) && !defined(__x86_64__)
u64 arch_get_tsc_freq(void)
{
	return 0;
}
#endif

#if !defined(__aarch64__)
u64 tool_pmu__cpu_slots_per_cycle(void)
{
	return 0;
}
#endif

static bool has_pmem(void)
{
	static bool has_pmem, cached;
	const char *sysfs = sysfs__mountpoint();
	char path[PATH_MAX];

	if (!cached) {
		snprintf(path, sizeof(path), "%s/firmware/acpi/tables/NFIT", sysfs);
		has_pmem = access(path, F_OK) == 0;
		cached = true;
	}
	return has_pmem;
}

bool tool_pmu__read_event(enum tool_pmu_event ev,
			  struct evsel *evsel,
			  bool system_wide,
			  const char *user_requested_cpu_list,
			  u64 *result)
{
	const struct cpu_topology *topology;

	switch (ev) {
	case TOOL_PMU__EVENT_HAS_PMEM:
		*result = has_pmem() ? 1 : 0;
		return true;

	case TOOL_PMU__EVENT_NUM_CORES:
		topology = online_topology();
		*result = topology->core_cpus_lists;
		return true;

	case TOOL_PMU__EVENT_NUM_CPUS:
		if (!evsel || perf_cpu_map__is_empty(evsel->core.cpus)) {
			/* No evsel to be specific to. */
			*result = cpu__max_present_cpu().cpu;
		} else if (!perf_cpu_map__has_any_cpu(evsel->core.cpus)) {
			/* Evsel just has specific CPUs. */
			*result = perf_cpu_map__nr(evsel->core.cpus);
		} else {
			/*
			 * "Any CPU" event that can be scheduled on any CPU in
			 * the PMU's cpumask. The PMU cpumask should be saved in
			 * pmu_cpus. If not present fall back to max.
			 */
			if (!perf_cpu_map__is_empty(evsel->core.pmu_cpus))
				*result = perf_cpu_map__nr(evsel->core.pmu_cpus);
			else
				*result = cpu__max_present_cpu().cpu;
		}
		return true;

	case TOOL_PMU__EVENT_NUM_CPUS_ONLINE: {
		struct perf_cpu_map *online = cpu_map__online();

		if (!online)
			return false;

		if (!evsel || perf_cpu_map__is_empty(evsel->core.cpus)) {
			/* No evsel to be specific to. */
			*result = perf_cpu_map__nr(online);
		} else if (!perf_cpu_map__has_any_cpu(evsel->core.cpus)) {
			/* Evsel just has specific CPUs. */
			struct perf_cpu_map *tmp =
				perf_cpu_map__intersect(online, evsel->core.cpus);

			*result = perf_cpu_map__nr(tmp);
			perf_cpu_map__put(tmp);
		} else {
			/*
			 * "Any CPU" event that can be scheduled on any CPU in
			 * the PMU's cpumask. The PMU cpumask should be saved in
			 * pmu_cpus, if not present then just the online cpu
			 * mask.
			 */
			if (!perf_cpu_map__is_empty(evsel->core.pmu_cpus)) {
				struct perf_cpu_map *tmp =
					perf_cpu_map__intersect(online, evsel->core.pmu_cpus);

				*result = perf_cpu_map__nr(tmp);
				perf_cpu_map__put(tmp);
			} else {
				*result = perf_cpu_map__nr(online);
			}
		}
		perf_cpu_map__put(online);
		return true;
	}
	case TOOL_PMU__EVENT_NUM_DIES:
		topology = online_topology();
		*result = topology->die_cpus_lists;
		return true;

	case TOOL_PMU__EVENT_NUM_PACKAGES:
		topology = online_topology();
		*result = topology->package_cpus_lists;
		return true;

	case TOOL_PMU__EVENT_SLOTS:
		*result = tool_pmu__cpu_slots_per_cycle();
		return *result ? true : false;

	case TOOL_PMU__EVENT_SMT_ON:
		*result = smt_on() ? 1 : 0;
		return true;

	case TOOL_PMU__EVENT_SYSTEM_TSC_FREQ:
		*result = arch_get_tsc_freq();
		return true;

	case TOOL_PMU__EVENT_CORE_WIDE:
		*result = core_wide(system_wide, user_requested_cpu_list) ? 1 : 0;
		return true;

	case TOOL_PMU__EVENT_TARGET_CPU:
		*result = system_wide || (user_requested_cpu_list != NULL) ? 1 : 0;
		return true;

	case TOOL_PMU__EVENT_MEMORY_SIZE:
	case TOOL_PMU__EVENT_MEMORY_RSS:
	case TOOL_PMU__EVENT_MEMORY_PSS:
	case TOOL_PMU__EVENT_MEMORY_SHARED_CLEAN:
	case TOOL_PMU__EVENT_MEMORY_SHARED_DIRTY:
	case TOOL_PMU__EVENT_MEMORY_PRIVATE_CLEAN:
	case TOOL_PMU__EVENT_MEMORY_PRIVATE_DIRTY:
	case TOOL_PMU__EVENT_MEMORY_USS:
	case TOOL_PMU__EVENT_MEMORY_SWAP:
	case TOOL_PMU__EVENT_MEMORY_SWAP_PSS:
	case TOOL_PMU__EVENT_MEMORY_PSS_DIRTY:
	case TOOL_PMU__EVENT_MEMORY_PSS_ANON:
	case TOOL_PMU__EVENT_MEMORY_PSS_FILE:
	case TOOL_PMU__EVENT_MEMORY_PSS_SHMEM:
	case TOOL_PMU__EVENT_MEMORY_REFERENCED:
	case TOOL_PMU__EVENT_MEMORY_ANONYMOUS:
	case TOOL_PMU__EVENT_MEMORY_KSM:
	case TOOL_PMU__EVENT_MEMORY_LAZYFREE:
	case TOOL_PMU__EVENT_MEMORY_ANON_HUGE_PAGES:
	case TOOL_PMU__EVENT_MEMORY_SHMEM_PMD_MAPPED:
	case TOOL_PMU__EVENT_MEMORY_FILE_PMD_MAPPED:
	case TOOL_PMU__EVENT_MEMORY_SHARED_HUGETLB:
	case TOOL_PMU__EVENT_MEMORY_PRIVATE_HUGETLB:
	case TOOL_PMU__EVENT_MEMORY_LOCKED:
	case TOOL_PMU__EVENT_MEMORY_DATA:
	case TOOL_PMU__EVENT_MEMORY_TEXT:
	case TOOL_PMU__EVENT_NET_RX_BYTES:
	case TOOL_PMU__EVENT_NET_RX_PACKETS:
	case TOOL_PMU__EVENT_NET_RX_ERRORS:
	case TOOL_PMU__EVENT_NET_RX_DROP:
	case TOOL_PMU__EVENT_NET_RX_FIFO:
	case TOOL_PMU__EVENT_NET_RX_FRAME:
	case TOOL_PMU__EVENT_NET_RX_COMPRESSED:
	case TOOL_PMU__EVENT_NET_RX_MULTICAST:
	case TOOL_PMU__EVENT_NET_TX_BYTES:
	case TOOL_PMU__EVENT_NET_TX_PACKETS:
	case TOOL_PMU__EVENT_NET_TX_ERRORS:
	case TOOL_PMU__EVENT_NET_TX_DROP:
	case TOOL_PMU__EVENT_NET_TX_FIFO:
	case TOOL_PMU__EVENT_NET_TX_COLLS:
	case TOOL_PMU__EVENT_NET_TX_CARRIER:
	case TOOL_PMU__EVENT_NET_TX_COMPRESSED:
	case TOOL_PMU__EVENT_SCHEDSTAT_YIELD:
	case TOOL_PMU__EVENT_SCHEDSTAT_SCHEDULE:
	case TOOL_PMU__EVENT_SCHEDSTAT_SCHEDULE_IDLE:
	case TOOL_PMU__EVENT_SCHEDSTAT_WAKE:
	case TOOL_PMU__EVENT_SCHEDSTAT_WAKE_LOCAL:
	case TOOL_PMU__EVENT_SCHEDSTAT_RUNTIME:
	case TOOL_PMU__EVENT_SCHEDSTAT_WAIT:
	case TOOL_PMU__EVENT_SCHEDSTAT_TIMESLICES:
	case TOOL_PMU__EVENT_NONE:
	case TOOL_PMU__EVENT_DURATION_TIME:
	case TOOL_PMU__EVENT_USER_TIME:
	case TOOL_PMU__EVENT_SYSTEM_TIME:
	case TOOL_PMU__EVENT_MAX:
	default:
		return false;
	}
}

static void perf_counts__update(struct perf_counts_values *count,
				const struct perf_counts_values *old_count,
				bool raw, u64 val)
{
	/*
	 * The values of enabled and running must make a ratio of 100%. The
	 * exact values don't matter as long as they are non-zero to avoid
	 * issues with evsel__count_has_error.
	 */
	if (old_count) {
		count->val = raw ? val : old_count->val + val;
		count->run = old_count->run + 1;
		count->ena = old_count->ena + 1;
		count->lost = old_count->lost;
	} else {
		count->val = val;
		count->run++;
		count->ena++;
		count->lost = 0;
	}
}

static int tool_pmu__aggregate_memory_all(bool is_statm,
					  u64 vals[NR_MEMORY_EVENTS],
					  u32 *present_mask)
{
	const char *procfs = procfs__mountpoint();
	struct io_dir iod;
	struct io_dirent64 *ent;
	char buf[PATH_MAX];
	int fd, proc_fd;

	memset(vals, 0, sizeof(u64) * NR_MEMORY_EVENTS);
	*present_mask = 0;

	if (!procfs)
		return -ENOENT;

	proc_fd = open(procfs, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
	if (proc_fd < 0)
		return -errno;

	io_dir__init(&iod, proc_fd);

	while ((ent = io_dir__readdir(&iod)) != NULL) {
		u64 pid_vals[NR_MEMORY_EVENTS];
		u32 pid_present;
		int ret;

		if (!isdigit((unsigned char)ent->d_name[0]))
			continue;

		if (!io_dir__is_dir(&iod, ent))
			continue;

		snprintf(buf, sizeof(buf), "%s/%s", ent->d_name,
			 is_statm ? "statm" : "smaps_rollup");

		fd = openat(proc_fd, buf, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			continue;

		ret = is_statm ? read_statm_all(fd, pid_vals, &pid_present)
			       : read_smaps_rollup_all(fd, pid_vals, &pid_present);
		close(fd);
		if (ret)
			continue;

		for (int i = 0; i < NR_MEMORY_EVENTS; i++) {
			if (pid_present & (1U << i)) {
				if (vals[i] > UINT64_MAX - pid_vals[i])
					vals[i] = UINT64_MAX;
				else
					vals[i] += pid_vals[i];
				*present_mask |= 1U << i;
			}
		}
	}
	close(proc_fd);
	return 0;
}

static bool tool_pmu__memory_events_compatible(struct evsel *evsel,
					       struct evsel *member,
					       int thread,
					       const struct stat *evsel_st)
{
	enum tool_pmu_event ev, m_ev;

	if (member == evsel || !evsel__is_tool(member))
		return false;

	ev = evsel__tool_event(evsel);
	m_ev = evsel__tool_event(member);
	if (!tool_pmu__is_memory_event(m_ev) ||
	    tool_pmu__is_statm_event(m_ev) != tool_pmu__is_statm_event(ev) ||
	    member->pid_stat != evsel->pid_stat ||
	    !member->core.fd)
		return false;

	if (evsel->pid_stat) {
		struct stat m_st;
		int m_fd;

		if (!evsel_st || xyarray__max_x(member->core.fd) <= 0 ||
		    thread < 0 || thread >= xyarray__max_y(member->core.fd))
			return false;

		m_fd = FD(member, 0, thread);
		if (m_fd < 0 || fstat(m_fd, &m_st) < 0)
			return false;

		return m_st.st_dev == evsel_st->st_dev &&
		       m_st.st_ino == evsel_st->st_ino;
	}
	return true;
}

static void tool_pmu__memory_store_snapshot(struct tool_pmu_memory_snapshot *snap,
					    int ret,
					    const u64 vals[NR_MEMORY_EVENTS],
					    u32 present_mask, int idx)
{
	if (ret) {
		snap->val = 0;
		snap->err = ret;
	} else if (!(present_mask & (1U << idx))) {
		snap->val = 0;
		snap->err = -EINVAL;
	} else {
		snap->val = vals[idx];
		snap->err = 0;
	}
	snap->valid = true;
}

static void tool_pmu__memory_load_group(struct evsel *evsel, int cpu_map_idx,
					int thread, int dir_fd,
					const u64 vals[NR_MEMORY_EVENTS],
					u32 present_mask)
{
	struct evsel *leader = evsel__leader(evsel);
	struct evsel *member;
	struct stat st;
	const struct stat *evsel_st = NULL;
	bool seen_self = false;

	if (!(evsel->core.attr.read_format & PERF_FORMAT_GROUP) ||
	    !leader || !leader->evlist || leader->core.nr_members <= 1)
		return;

	if (evsel->pid_stat) {
		if (dir_fd < 0 || fstat(dir_fd, &st) < 0)
			return;
		evsel_st = &st;
	}

	for_each_group_evsel(member, leader) {
		struct perf_counts_values *m_count, *m_old_count = NULL;
		int m_idx;

		if (!seen_self) {
			if (member == evsel)
				seen_self = true;
			continue;
		}

		if (member->disabled ||
		    !tool_pmu__memory_events_compatible(evsel, member, thread, evsel_st))
			continue;

		if (!member->counts ||
		    cpu_map_idx < 0 || cpu_map_idx >= xyarray__max_x(member->counts->values) ||
		    thread < 0 || thread >= xyarray__max_y(member->counts->values))
			continue;

		if (perf_counts__is_loaded(member->counts, cpu_map_idx, thread))
			continue;

		m_idx = tool_pmu__memory_event_idx(evsel__tool_event(member));
		if (!(present_mask & (1U << m_idx)))
			continue;

		m_count = perf_counts(member->counts, cpu_map_idx, thread);
		if (member->prev_raw_counts &&
		    cpu_map_idx < xyarray__max_x(member->prev_raw_counts->values) &&
		    thread < xyarray__max_y(member->prev_raw_counts->values))
			m_old_count = perf_counts(member->prev_raw_counts,
						  cpu_map_idx, thread);

		perf_counts__update(m_count, m_old_count, /*raw=*/false, vals[m_idx]);
		perf_counts__set_loaded(member->counts, cpu_map_idx, thread, true);
	}
}

static bool tool_pmu__net_events_compatible(struct evsel *evsel,
					    struct evsel *member,
					    const struct stat *evsel_st)
{
	struct stat m_st;
	int m_fd;

	if (member == evsel || !evsel__is_tool(member) ||
	    !tool_pmu__is_net_event(evsel__tool_event(member)) ||
	    !member->core.fd || !evsel_st ||
	    xyarray__max_x(member->core.fd) <= 0 ||
	    xyarray__max_y(member->core.fd) <= 0)
		return false;

	m_fd = FD(member, 0, 0);
	if (m_fd < 0 || fstat(m_fd, &m_st) < 0)
		return false;

	return m_st.st_dev == evsel_st->st_dev &&
	       m_st.st_ino == evsel_st->st_ino;
}

static void tool_pmu__net_load_group(struct evsel *evsel, int fd,
				     const __u64 vals[NR_NET_EVENTS])
{
	struct evsel *leader = evsel__leader(evsel);
	struct evsel *member;
	struct stat st;
	bool seen_self = false;

	if (!(evsel->core.attr.read_format & PERF_FORMAT_GROUP) ||
	    !leader || !leader->evlist || leader->core.nr_members <= 1 ||
	    fstat(fd, &st) < 0)
		return;

	for_each_group_evsel(member, leader) {
		struct perf_counts_values *m_count, *m_old_count = NULL;
		__u64 *m_acc, *m_start, cur_val;

		if (!seen_self) {
			if (member == evsel)
				seen_self = true;
			continue;
		}

		if (member->disabled ||
		    !tool_pmu__net_events_compatible(evsel, member, &st))
			continue;

		if (!member->counts ||
		    xyarray__max_x(member->counts->values) <= 0 ||
		    xyarray__max_y(member->counts->values) <= 0 ||
		    perf_counts__is_loaded(member->counts, 0, 0))
			continue;

		if (!member->process_time.accumulated_times ||
		    xyarray__max_x(member->process_time.accumulated_times) <= 0 ||
		    xyarray__max_y(member->process_time.accumulated_times) <= 0)
			continue;

		m_acc = xyarray__entry(member->process_time.accumulated_times, 0, 0);
		m_start = (member->process_time.start_times &&
			   xyarray__max_x(member->process_time.start_times) > 0 &&
			   xyarray__max_y(member->process_time.start_times) > 0) ?
			xyarray__entry(member->process_time.start_times, 0, 0) : NULL;
		cur_val = vals[tool_pmu__net_event_idx(evsel__tool_event(member))];

		if (m_start) {
			if (*m_start != INVALID_START_TIME && cur_val >= *m_start)
				*m_acc += cur_val - *m_start;
			*m_start = cur_val;
		}

		m_count = perf_counts(member->counts, 0, 0);
		if (member->prev_raw_counts &&
		    xyarray__max_x(member->prev_raw_counts->values) > 0 &&
		    xyarray__max_y(member->prev_raw_counts->values) > 0)
			m_old_count = perf_counts(member->prev_raw_counts, 0, 0);

		perf_counts__update(m_count, m_old_count, /*raw=*/true, *m_acc);
		perf_counts__set_loaded(member->counts, 0, 0, true);
	}
}

static bool tool_pmu__schedstat_events_compatible(struct evsel *evsel,
						  struct evsel *member,
						  const struct stat *evsel_st)
{
	struct stat m_st;
	int m_fd;

	if (member == evsel || !evsel__is_tool(member) ||
	    !tool_pmu__is_sched_stat_event(evsel__tool_event(member)) ||
	    !member->core.fd || !evsel_st ||
	    xyarray__max_x(member->core.fd) <= 0 ||
	    xyarray__max_y(member->core.fd) <= 0)
		return false;

	m_fd = FD(member, 0, 0);
	if (m_fd < 0 || fstat(m_fd, &m_st) < 0)
		return false;

	return m_st.st_dev == evsel_st->st_dev &&
	       m_st.st_ino == evsel_st->st_ino;
}

static void tool_pmu__schedstat_apply_enable(struct evsel *evsel,
					     const struct schedstat_snapshot *snap,
					     int parse_err)
{
	enum tool_pmu_event ev = evsel__tool_event(evsel);
	int nr_cpus, idx;

	if (!evsel->process_time.start_times ||
	    xyarray__max_y(evsel->process_time.start_times) <= 0)
		return;

	nr_cpus = perf_cpu_map__nr(evsel->core.cpus);
	if (xyarray__max_x(evsel->process_time.start_times) < nr_cpus)
		nr_cpus = xyarray__max_x(evsel->process_time.start_times);

	for (idx = 0; idx < nr_cpus; idx++) {
		__u64 *start_time = xyarray__entry(evsel->process_time.start_times, idx, 0);
		__u64 val;

		if (!parse_err &&
		    !schedstat_snapshot__lookup(snap,
						perf_cpu_map__cpu(evsel->core.cpus, idx),
						ev, &val))
			*start_time = val;
		else
			*start_time = INVALID_START_TIME;
	}
	evsel->process_time.synced_disabled = false;
}

static void tool_pmu__schedstat_apply_disable(struct evsel *evsel,
					      const struct schedstat_snapshot *snap,
					      int parse_err)
{
	enum tool_pmu_event ev = evsel__tool_event(evsel);
	int nr_cpus, idx;

	if (!evsel->process_time.start_times || !evsel->process_time.accumulated_times ||
	    xyarray__max_y(evsel->process_time.start_times) <= 0 ||
	    xyarray__max_y(evsel->process_time.accumulated_times) <= 0)
		return;

	nr_cpus = perf_cpu_map__nr(evsel->core.cpus);
	if (xyarray__max_x(evsel->process_time.start_times) < nr_cpus)
		nr_cpus = xyarray__max_x(evsel->process_time.start_times);
	if (xyarray__max_x(evsel->process_time.accumulated_times) < nr_cpus)
		nr_cpus = xyarray__max_x(evsel->process_time.accumulated_times);

	for (idx = 0; idx < nr_cpus; idx++) {
		__u64 *start_time = xyarray__entry(evsel->process_time.start_times, idx, 0);
		__u64 *accumulated = xyarray__entry(evsel->process_time.accumulated_times, idx, 0);
		__u64 val;

		if (!parse_err && *start_time != INVALID_START_TIME &&
		    !schedstat_snapshot__lookup(snap,
						perf_cpu_map__cpu(evsel->core.cpus, idx),
						ev, &val))
			*accumulated += tool_pmu__counter_delta(ev, val, *start_time);
		*start_time = INVALID_START_TIME;
	}
	evsel->process_time.synced_disabled = true;
}

static void tool_pmu__schedstat_apply_read_cpu(struct evsel *evsel, int idx,
					       const struct schedstat_snapshot *snap,
					       bool set_loaded)
{
	enum tool_pmu_event ev = evsel__tool_event(evsel);
	struct perf_counts_values *count, *old_count = NULL;
	__u64 *acc_ptr, *start_ptr, cur_val;

	if (!evsel->counts ||
	    idx < 0 || idx >= xyarray__max_x(evsel->counts->values) ||
	    xyarray__max_y(evsel->counts->values) <= 0)
		return;

	if (set_loaded && perf_counts__is_loaded(evsel->counts, idx, 0))
		return;

	if (!evsel->process_time.accumulated_times ||
	    idx >= xyarray__max_x(evsel->process_time.accumulated_times) ||
	    xyarray__max_y(evsel->process_time.accumulated_times) <= 0)
		return;

	acc_ptr = xyarray__entry(evsel->process_time.accumulated_times, idx, 0);
	start_ptr = (evsel->process_time.start_times &&
		     idx < xyarray__max_x(evsel->process_time.start_times) &&
		     xyarray__max_y(evsel->process_time.start_times) > 0) ?
		xyarray__entry(evsel->process_time.start_times, idx, 0) : NULL;

	if (!schedstat_snapshot__lookup(snap,
					perf_cpu_map__cpu(evsel->core.cpus, idx),
					ev, &cur_val)) {
		if (start_ptr) {
			if (*start_ptr != INVALID_START_TIME)
				*acc_ptr += tool_pmu__counter_delta(ev, cur_val, *start_ptr);
			*start_ptr = cur_val;
		}
	} else if (start_ptr) {
		/* CPU offline / hot-unplugged: preserve accumulated count. */
		*start_ptr = INVALID_START_TIME;
	}

	count = perf_counts(evsel->counts, idx, 0);
	if (evsel->prev_raw_counts &&
	    idx < xyarray__max_x(evsel->prev_raw_counts->values) &&
	    xyarray__max_y(evsel->prev_raw_counts->values) > 0)
		old_count = perf_counts(evsel->prev_raw_counts, idx, 0);

	perf_counts__update(count, old_count, /*raw=*/true, *acc_ptr);
	if (set_loaded)
		perf_counts__set_loaded(evsel->counts, idx, 0, true);
}

static void tool_pmu__schedstat_load_group(struct evsel *evsel, int fd,
					   const struct schedstat_snapshot *snap)
{
	struct evsel *leader = evsel__leader(evsel);
	struct evsel *member;
	struct stat st;
	bool seen_self = false;

	if (!(evsel->core.attr.read_format & PERF_FORMAT_GROUP) ||
	    !leader || !leader->evlist || leader->core.nr_members <= 1 ||
	    fstat(fd, &st) < 0)
		return;

	for_each_group_evsel(member, leader) {
		int m_nr_cpus, m_idx;

		if (!seen_self) {
			if (member == evsel)
				seen_self = true;
			continue;
		}

		if (member->disabled ||
		    !tool_pmu__schedstat_events_compatible(evsel, member, &st))
			continue;

		m_nr_cpus = perf_cpu_map__nr(member->core.cpus);
		for (m_idx = 0; m_idx < m_nr_cpus; m_idx++)
			tool_pmu__schedstat_apply_read_cpu(member, m_idx, snap,
							   /*set_loaded=*/true);
	}
}

int evsel__tool_pmu_enable_cpu(struct evsel *evsel, int cpu_map_idx)
{
	enum tool_pmu_event ev = evsel__tool_event(evsel);
	int thread, nthreads;

	if (!evsel->disabled)
		return 0;

	if (ev == TOOL_PMU__EVENT_DURATION_TIME) {
		if (cpu_map_idx == 0)
			evsel->duration_time.start_time = rdclock();
		return 0;
	}

	if (tool_pmu__is_memory_event(ev)) {
		if (cpu_map_idx != 0 || !evsel->memory_stat.snapshots)
			return 0;

		nthreads = xyarray__max_y(evsel->memory_stat.snapshots);
		for (thread = 0; thread < nthreads; thread++) {
			struct tool_pmu_memory_snapshot *snap =
				xyarray__entry(evsel->memory_stat.snapshots, 0, thread);

			snap->valid = false;
		}
		return 0;
	}

	if (tool_pmu__is_net_event(ev)) {
		struct evsel *leader = evsel__leader(evsel);
		__u64 vals[NR_NET_EVENTS];
		__u64 *start_time;
		struct stat st;
		int fd, err;

		if (cpu_map_idx != 0 || !evsel->process_time.start_times ||
		    xyarray__max_x(evsel->process_time.start_times) <= 0 ||
		    xyarray__max_y(evsel->process_time.start_times) <= 0 ||
		    !evsel->process_time.synced_disabled)
			return 0;

		fd = (evsel->core.fd && xyarray__max_x(evsel->core.fd) > 0 &&
		      xyarray__max_y(evsel->core.fd) > 0) ? FD(evsel, 0, 0) : -1;
		if (fd < 0)
			return 0;

		err = read_net_dev_all(fd, vals);
		start_time = xyarray__entry(evsel->process_time.start_times, 0, 0);
		*start_time = err ? INVALID_START_TIME : vals[tool_pmu__net_event_idx(ev)];
		evsel->process_time.synced_disabled = false;

		if (leader && leader->evlist && leader->core.fd &&
		    leader->core.nr_members > 1 && fstat(fd, &st) == 0) {
			struct evsel *member;

			for_each_group_evsel(member, leader) {
				__u64 *m_start;

				if (!member->disabled ||
				    !tool_pmu__net_events_compatible(evsel, member, &st) ||
				    !member->process_time.synced_disabled ||
				    !member->process_time.start_times ||
				    xyarray__max_x(member->process_time.start_times) <= 0 ||
				    xyarray__max_y(member->process_time.start_times) <= 0)
					continue;

				m_start = xyarray__entry(member->process_time.start_times, 0, 0);
				*m_start = err ? INVALID_START_TIME
					       : vals[tool_pmu__net_event_idx(
							evsel__tool_event(member))];
				member->process_time.synced_disabled = false;
			}
		}
		return 0;
	}

	if (tool_pmu__is_sched_stat_event(ev)) {
		struct evsel *leader = evsel__leader(evsel);
		struct schedstat_snapshot snap = {};
		struct stat st;
		int fd, err;

		if (!evsel->process_time.synced_disabled)
			return 0;

		fd = (evsel->core.fd && xyarray__max_x(evsel->core.fd) > 0 &&
		      xyarray__max_y(evsel->core.fd) > 0) ? FD(evsel, 0, 0) : -1;
		if (fd < 0)
			return 0;

		err = read_sched_stat_all(fd, &snap);
		tool_pmu__schedstat_apply_enable(evsel, &snap, err);

		if (leader && leader->evlist && leader->core.fd &&
		    leader->core.nr_members > 1 && fstat(fd, &st) == 0) {
			struct evsel *member;

			for_each_group_evsel(member, leader) {
				if (!member->disabled ||
				    !tool_pmu__schedstat_events_compatible(evsel, member, &st) ||
				    !member->process_time.synced_disabled)
					continue;
				tool_pmu__schedstat_apply_enable(member, &snap, err);
			}
		}
		schedstat_snapshot__exit(&snap);
		return 0;
	}

	if (tool_pmu__has_start_times(ev)) {
		if (!evsel->process_time.start_times || cpu_map_idx < 0 ||
		    cpu_map_idx >= xyarray__max_x(evsel->process_time.start_times))
			return 0;
		nthreads = xyarray__max_y(evsel->process_time.start_times);
		for (thread = 0; thread < nthreads; thread++) {
			__u64 *start_time = xyarray__entry(evsel->process_time.start_times,
							   cpu_map_idx, thread);
			__u64 val;
			int err;

			err = tool_pmu__read_stat(evsel, cpu_map_idx, thread, &val);
			if (!err)
				*start_time = val;
			else
				*start_time = INVALID_START_TIME;
		}
	}
	return 0;
}

int evsel__tool_pmu_enable(struct evsel *evsel)
{
	unsigned int idx;
	int err = 0;

	if (!evsel->disabled)
		return 0;

	for (idx = 0; idx < perf_cpu_map__nr(evsel->core.cpus); idx++) {
		err = evsel__tool_pmu_enable_cpu(evsel, idx);
		if (err)
			break;
	}
	return err;
}

int evsel__tool_pmu_disable_cpu(struct evsel *evsel, int cpu_map_idx)
{
	enum tool_pmu_event ev = evsel__tool_event(evsel);
	int thread, nthreads;

	if (evsel->disabled)
		return 0;

	if (ev == TOOL_PMU__EVENT_DURATION_TIME) {
		if (cpu_map_idx == 0) {
			__u64 delta = rdclock() - evsel->duration_time.start_time;

			evsel->duration_time.accumulated_time += delta;
		}
		return 0;
	}

	if (tool_pmu__is_memory_event(ev)) {
		bool is_statm = tool_pmu__is_statm_event(ev);
		int idx = tool_pmu__memory_event_idx(ev);
		struct evsel *leader = evsel__leader(evsel);

		if (cpu_map_idx != 0 || !evsel->memory_stat.snapshots)
			return 0;

		nthreads = xyarray__max_y(evsel->memory_stat.snapshots);
		if (evsel->core.fd && xyarray__max_y(evsel->core.fd) < nthreads)
			nthreads = xyarray__max_y(evsel->core.fd);
		if (evsel->core.threads &&
		    perf_thread_map__nr(evsel->core.threads) < nthreads)
			nthreads = perf_thread_map__nr(evsel->core.threads);

		for (thread = 0; thread < nthreads; thread++) {
			struct tool_pmu_memory_snapshot *snap =
				xyarray__entry(evsel->memory_stat.snapshots, 0, thread);
			u64 vals[NR_MEMORY_EVENTS] = { 0 };
			u32 present_mask = 0;
			int dir_fd = -1, ret = 0;

			if (snap->valid)
				continue;

			if (evsel->pid_stat) {
				dir_fd = evsel->core.fd ? FD(evsel, 0, thread) : -1;
				if (dir_fd < 0) {
					snap->val = 0;
					snap->err = 0;
					snap->valid = true;
					continue;
				}
				ret = read_pid_memory_all(dir_fd, is_statm, vals, &present_mask);
			} else if (thread == 0) {
				ret = tool_pmu__aggregate_memory_all(is_statm, vals, &present_mask);
			} else {
				snap->val = 0;
				snap->err = 0;
				snap->valid = true;
				continue;
			}

			tool_pmu__memory_store_snapshot(snap, ret, vals, present_mask, idx);

			if (leader && leader->evlist && leader->core.fd &&
			    leader->core.nr_members > 1) {
				struct evsel *member;
				struct stat st;
				const struct stat *evsel_st = NULL;

				if (evsel->pid_stat) {
					if (fstat(dir_fd, &st) < 0)
						continue;
					evsel_st = &st;
				}

				for_each_group_evsel(member, leader) {
					struct tool_pmu_memory_snapshot *m_snap;
					int m_idx;

					if (member->disabled ||
					    !tool_pmu__memory_events_compatible(evsel, member,
										thread, evsel_st) ||
					    !member->memory_stat.snapshots ||
					    thread >= xyarray__max_y(
						member->memory_stat.snapshots))
						continue;

					m_snap = xyarray__entry(member->memory_stat.snapshots,
								0, thread);
					if (m_snap->valid)
						continue;

					m_idx = tool_pmu__memory_event_idx(
						evsel__tool_event(member));
					tool_pmu__memory_store_snapshot(m_snap, ret, vals,
									present_mask, m_idx);
				}
			}
		}
		return 0;
	}

	if (tool_pmu__is_net_event(ev)) {
		struct evsel *leader = evsel__leader(evsel);
		__u64 vals[NR_NET_EVENTS];
		__u64 *start_time, *accumulated_time;
		struct stat st;
		int fd, err;

		if (cpu_map_idx != 0 || !evsel->process_time.start_times ||
		    !evsel->process_time.accumulated_times ||
		    xyarray__max_x(evsel->process_time.start_times) <= 0 ||
		    xyarray__max_y(evsel->process_time.start_times) <= 0 ||
		    xyarray__max_x(evsel->process_time.accumulated_times) <= 0 ||
		    xyarray__max_y(evsel->process_time.accumulated_times) <= 0 ||
		    evsel->process_time.synced_disabled)
			return 0;

		fd = (evsel->core.fd && xyarray__max_x(evsel->core.fd) > 0 &&
		      xyarray__max_y(evsel->core.fd) > 0) ? FD(evsel, 0, 0) : -1;
		if (fd < 0)
			return 0;

		err = read_net_dev_all(fd, vals);
		start_time = xyarray__entry(evsel->process_time.start_times, 0, 0);
		accumulated_time = xyarray__entry(evsel->process_time.accumulated_times, 0, 0);
		if (!err && *start_time != INVALID_START_TIME) {
			__u64 val = vals[tool_pmu__net_event_idx(ev)];

			if (val >= *start_time)
				*accumulated_time += val - *start_time;
		}
		*start_time = INVALID_START_TIME;
		evsel->process_time.synced_disabled = true;

		if (leader && leader->evlist && leader->core.fd &&
		    leader->core.nr_members > 1 && fstat(fd, &st) == 0) {
			struct evsel *member;

			for_each_group_evsel(member, leader) {
				__u64 *m_start, *m_acc;

				if (member->disabled ||
				    !tool_pmu__net_events_compatible(evsel, member, &st) ||
				    member->process_time.synced_disabled ||
				    !member->process_time.start_times ||
				    !member->process_time.accumulated_times ||
				    xyarray__max_x(member->process_time.start_times) <= 0 ||
				    xyarray__max_y(member->process_time.start_times) <= 0 ||
				    xyarray__max_x(member->process_time.accumulated_times) <= 0 ||
				    xyarray__max_y(member->process_time.accumulated_times) <= 0)
					continue;

				m_start = xyarray__entry(member->process_time.start_times, 0, 0);
				m_acc = xyarray__entry(member->process_time.accumulated_times,
						       0, 0);
				if (!err && *m_start != INVALID_START_TIME) {
					__u64 val = vals[tool_pmu__net_event_idx(
						evsel__tool_event(member))];

					if (val >= *m_start)
						*m_acc += val - *m_start;
				}
				*m_start = INVALID_START_TIME;
				member->process_time.synced_disabled = true;
			}
		}
		return 0;
	}

	if (tool_pmu__is_sched_stat_event(ev)) {
		struct evsel *leader = evsel__leader(evsel);
		struct schedstat_snapshot snap = {};
		struct stat st;
		int fd, err;

		if (evsel->process_time.synced_disabled)
			return 0;

		fd = (evsel->core.fd && xyarray__max_x(evsel->core.fd) > 0 &&
		      xyarray__max_y(evsel->core.fd) > 0) ? FD(evsel, 0, 0) : -1;
		if (fd < 0)
			return 0;

		err = read_sched_stat_all(fd, &snap);
		tool_pmu__schedstat_apply_disable(evsel, &snap, err);

		if (leader && leader->evlist && leader->core.fd &&
		    leader->core.nr_members > 1 && fstat(fd, &st) == 0) {
			struct evsel *member;

			for_each_group_evsel(member, leader) {
				if (member->disabled ||
				    !tool_pmu__schedstat_events_compatible(evsel, member, &st) ||
				    member->process_time.synced_disabled)
					continue;
				tool_pmu__schedstat_apply_disable(member, &snap, err);
			}
		}
		schedstat_snapshot__exit(&snap);
		return 0;
	}

	if (tool_pmu__has_start_times(ev)) {
		if (!evsel->process_time.start_times || !evsel->process_time.accumulated_times ||
		    cpu_map_idx < 0 ||
		    cpu_map_idx >= xyarray__max_x(evsel->process_time.start_times))
			return 0;
		nthreads = xyarray__max_y(evsel->process_time.start_times);
		for (thread = 0; thread < nthreads; thread++) {
			__u64 *start_time = xyarray__entry(evsel->process_time.start_times,
							   cpu_map_idx, thread);
			__u64 *accumulated_time = xyarray__entry(
				evsel->process_time.accumulated_times, cpu_map_idx, thread);
			__u64 val;
			int err;

			err = tool_pmu__read_stat(evsel, cpu_map_idx, thread, &val);
			if (!err) {
				if (*start_time != INVALID_START_TIME && val >= *start_time)
					*accumulated_time += (val - *start_time);
			}
			*start_time = INVALID_START_TIME;
		}
	}
	return 0;
}

int evsel__tool_pmu_disable(struct evsel *evsel)
{
	unsigned int idx;
	int err = 0;

	if (evsel->disabled)
		return 0;

	for (idx = 0; idx < perf_cpu_map__nr(evsel->core.cpus); idx++) {
		err = evsel__tool_pmu_disable_cpu(evsel, idx);
		if (err)
			break;
	}
	return err;
}

int evsel__tool_pmu_read(struct evsel *evsel, int cpu_map_idx, int thread)
{
	__u64 delta_start = 0;
	int err = 0;
	struct perf_counts_values *count, *old_count = NULL;
	bool adjust = false;
	enum tool_pmu_event ev = evsel__tool_event(evsel);

	count = perf_counts(evsel->counts, cpu_map_idx, thread);
	if (evsel->prev_raw_counts)
		old_count = perf_counts(evsel->prev_raw_counts, cpu_map_idx, thread);

	switch (ev) {
	case TOOL_PMU__EVENT_HAS_PMEM:
	case TOOL_PMU__EVENT_NUM_CORES:
	case TOOL_PMU__EVENT_NUM_CPUS:
	case TOOL_PMU__EVENT_NUM_CPUS_ONLINE:
	case TOOL_PMU__EVENT_NUM_DIES:
	case TOOL_PMU__EVENT_NUM_PACKAGES:
	case TOOL_PMU__EVENT_SLOTS:
	case TOOL_PMU__EVENT_SMT_ON:
	case TOOL_PMU__EVENT_CORE_WIDE:
	case TOOL_PMU__EVENT_TARGET_CPU:
	case TOOL_PMU__EVENT_SYSTEM_TSC_FREQ: {
		u64 val = 0;

		if (cpu_map_idx == 0 && thread == 0) {
			if (!tool_pmu__read_event(ev, evsel,
						  stat_config.system_wide,
						  stat_config.user_requested_cpu_list,
						  &val)) {
				count->lost++;
				val = 0;
			}
		}
		perf_counts__update(count, old_count, /*raw=*/false, val);
		return 0;
	}
	case TOOL_PMU__EVENT_DURATION_TIME:
		if (cpu_map_idx == 0 && thread == 0) {
			delta_start = evsel->duration_time.accumulated_time;
			if (!evsel->disabled &&
			    evsel->duration_time.start_time != INVALID_START_TIME)
				delta_start += (rdclock() - evsel->duration_time.start_time);
		} else {
			delta_start = 0;
		}
		break;
	case TOOL_PMU__EVENT_USER_TIME:
	case TOOL_PMU__EVENT_SYSTEM_TIME: {
		__u64 *accumulated_ptr = evsel->process_time.accumulated_times ?
			xyarray__entry(evsel->process_time.accumulated_times, cpu_map_idx, thread) :
			NULL;
		__u64 accumulated = accumulated_ptr ? *accumulated_ptr : 0;

		if (!accumulated_ptr || evsel->disabled) {
			delta_start = accumulated;
		} else {
			__u64 *start_time = evsel->process_time.start_times ?
				xyarray__entry(evsel->process_time.start_times,
					       cpu_map_idx, thread) :
				NULL;
			__u64 cur_time;

			err = tool_pmu__read_stat(evsel, cpu_map_idx, thread, &cur_time);
			if (!err) {
				if (start_time) {
					if (*start_time != INVALID_START_TIME &&
					    cur_time >= *start_time)
						*accumulated_ptr += cur_time - *start_time;
					*start_time = cur_time;
				}
				delta_start = *accumulated_ptr;
			}
		}
		adjust = true;
		break;
	}
	case TOOL_PMU__EVENT_SCHEDSTAT_YIELD:
	case TOOL_PMU__EVENT_SCHEDSTAT_SCHEDULE:
	case TOOL_PMU__EVENT_SCHEDSTAT_SCHEDULE_IDLE:
	case TOOL_PMU__EVENT_SCHEDSTAT_WAKE:
	case TOOL_PMU__EVENT_SCHEDSTAT_WAKE_LOCAL:
	case TOOL_PMU__EVENT_SCHEDSTAT_RUNTIME:
	case TOOL_PMU__EVENT_SCHEDSTAT_WAIT:
	case TOOL_PMU__EVENT_SCHEDSTAT_TIMESLICES: {
		__u64 *accumulated_ptr = (evsel->process_time.accumulated_times &&
					  cpu_map_idx >= 0 &&
					  cpu_map_idx < xyarray__max_x(
						evsel->process_time.accumulated_times) &&
					  thread >= 0 &&
					  thread < xyarray__max_y(
						evsel->process_time.accumulated_times)) ?
			xyarray__entry(evsel->process_time.accumulated_times, cpu_map_idx, thread) :
			NULL;
		__u64 accumulated = accumulated_ptr ? *accumulated_ptr : 0;
		int fd = (evsel->core.fd && xyarray__max_x(evsel->core.fd) > 0 &&
			  xyarray__max_y(evsel->core.fd) > 0) ? FD(evsel, 0, 0) : -1;

		if (!accumulated_ptr || evsel->disabled || thread != 0 || fd < 0 ||
		    cpu_map_idx < 0 ||
		    (unsigned int)cpu_map_idx >= perf_cpu_map__nr(evsel->core.cpus)) {
			delta_start = accumulated;
			break;
		}
		{
			struct schedstat_snapshot snap = {};

			err = read_sched_stat_all(fd, &snap);
			if (err) {
				schedstat_snapshot__exit(&snap);
				return err;
			}
			tool_pmu__schedstat_apply_read_cpu(evsel, cpu_map_idx, &snap,
							   /*set_loaded=*/false);
			if (cpu_map_idx == 0) {
				int nr_cpus = perf_cpu_map__nr(evsel->core.cpus);

				for (int idx = 1; idx < nr_cpus; idx++)
					tool_pmu__schedstat_apply_read_cpu(evsel, idx, &snap,
									   /*set_loaded=*/true);
			}
			tool_pmu__schedstat_load_group(evsel, fd, &snap);
			schedstat_snapshot__exit(&snap);
			return 0;
		}
	}
	case TOOL_PMU__EVENT_NET_RX_BYTES:
	case TOOL_PMU__EVENT_NET_RX_PACKETS:
	case TOOL_PMU__EVENT_NET_RX_ERRORS:
	case TOOL_PMU__EVENT_NET_RX_DROP:
	case TOOL_PMU__EVENT_NET_RX_FIFO:
	case TOOL_PMU__EVENT_NET_RX_FRAME:
	case TOOL_PMU__EVENT_NET_RX_COMPRESSED:
	case TOOL_PMU__EVENT_NET_RX_MULTICAST:
	case TOOL_PMU__EVENT_NET_TX_BYTES:
	case TOOL_PMU__EVENT_NET_TX_PACKETS:
	case TOOL_PMU__EVENT_NET_TX_ERRORS:
	case TOOL_PMU__EVENT_NET_TX_DROP:
	case TOOL_PMU__EVENT_NET_TX_FIFO:
	case TOOL_PMU__EVENT_NET_TX_COLLS:
	case TOOL_PMU__EVENT_NET_TX_CARRIER:
	case TOOL_PMU__EVENT_NET_TX_COMPRESSED: {
		__u64 *accumulated_ptr = (evsel->process_time.accumulated_times &&
					  cpu_map_idx >= 0 &&
					  cpu_map_idx < xyarray__max_x(
						evsel->process_time.accumulated_times) &&
					  thread >= 0 &&
					  thread < xyarray__max_y(
						evsel->process_time.accumulated_times)) ?
			xyarray__entry(evsel->process_time.accumulated_times, cpu_map_idx, thread) :
			NULL;
		__u64 accumulated = accumulated_ptr ? *accumulated_ptr : 0;
		int fd = (evsel->core.fd && xyarray__max_x(evsel->core.fd) > 0 &&
			  xyarray__max_y(evsel->core.fd) > 0) ? FD(evsel, 0, 0) : -1;

		if (!accumulated_ptr || evsel->disabled ||
		    cpu_map_idx != 0 || thread != 0 || fd < 0) {
			delta_start = accumulated;
			break;
		}
		{
			__u64 vals[NR_NET_EVENTS];
			__u64 *start_time = (evsel->process_time.start_times &&
					     xyarray__max_x(evsel->process_time.start_times) > 0 &&
					     xyarray__max_y(evsel->process_time.start_times) > 0) ?
				xyarray__entry(evsel->process_time.start_times, 0, 0) : NULL;

			err = read_net_dev_all(fd, vals);
			if (!err) {
				__u64 cur_val = vals[tool_pmu__net_event_idx(ev)];

				if (start_time) {
					if (*start_time != INVALID_START_TIME &&
					    cur_val >= *start_time)
						*accumulated_ptr += cur_val - *start_time;
					*start_time = cur_val;
				}
				delta_start = *accumulated_ptr;
				tool_pmu__net_load_group(evsel, fd, vals);
			}
		}
		break;
	}
	case TOOL_PMU__EVENT_MEMORY_SIZE:
	case TOOL_PMU__EVENT_MEMORY_RSS:
	case TOOL_PMU__EVENT_MEMORY_PSS:
	case TOOL_PMU__EVENT_MEMORY_SHARED_CLEAN:
	case TOOL_PMU__EVENT_MEMORY_SHARED_DIRTY:
	case TOOL_PMU__EVENT_MEMORY_PRIVATE_CLEAN:
	case TOOL_PMU__EVENT_MEMORY_PRIVATE_DIRTY:
	case TOOL_PMU__EVENT_MEMORY_USS:
	case TOOL_PMU__EVENT_MEMORY_SWAP:
	case TOOL_PMU__EVENT_MEMORY_SWAP_PSS:
	case TOOL_PMU__EVENT_MEMORY_PSS_DIRTY:
	case TOOL_PMU__EVENT_MEMORY_PSS_ANON:
	case TOOL_PMU__EVENT_MEMORY_PSS_FILE:
	case TOOL_PMU__EVENT_MEMORY_PSS_SHMEM:
	case TOOL_PMU__EVENT_MEMORY_REFERENCED:
	case TOOL_PMU__EVENT_MEMORY_ANONYMOUS:
	case TOOL_PMU__EVENT_MEMORY_KSM:
	case TOOL_PMU__EVENT_MEMORY_LAZYFREE:
	case TOOL_PMU__EVENT_MEMORY_ANON_HUGE_PAGES:
	case TOOL_PMU__EVENT_MEMORY_SHMEM_PMD_MAPPED:
	case TOOL_PMU__EVENT_MEMORY_FILE_PMD_MAPPED:
	case TOOL_PMU__EVENT_MEMORY_SHARED_HUGETLB:
	case TOOL_PMU__EVENT_MEMORY_PRIVATE_HUGETLB:
	case TOOL_PMU__EVENT_MEMORY_LOCKED:
	case TOOL_PMU__EVENT_MEMORY_DATA:
	case TOOL_PMU__EVENT_MEMORY_TEXT: {
		bool is_statm = tool_pmu__is_statm_event(ev);
		int idx = tool_pmu__memory_event_idx(ev);
		u64 vals[NR_MEMORY_EVENTS] = { 0 };
		u32 present_mask = 0;
		u64 val = 0;

		if (evsel->disabled) {
			struct tool_pmu_memory_snapshot *snap = NULL;

			if (cpu_map_idx == 0 && evsel->memory_stat.snapshots &&
			    thread >= 0 && thread < xyarray__max_y(evsel->memory_stat.snapshots))
				snap = xyarray__entry(evsel->memory_stat.snapshots, 0, thread);

			if (!snap || !snap->valid) {
				/* Paused: hold the last reported value. */
				if (old_count)
					*count = *old_count;
				return 0;
			}
			snap->valid = false;
			if (snap->err)
				return snap->err;
			perf_counts__update(count, old_count, /*raw=*/false, snap->val);
			return 0;
		}

		if (evsel->pid_stat) {
			if (cpu_map_idx == 0) {
				int dir_fd = FD(evsel, 0, thread);

				if (dir_fd >= 0) {
					int ret = read_pid_memory_all(dir_fd, is_statm,
								      vals, &present_mask);

					if (ret)
						return ret;
					tool_pmu__memory_load_group(evsel, cpu_map_idx, thread,
								    dir_fd, vals, present_mask);
					if (!(present_mask & (1U << idx)))
						return -EINVAL;
					val = vals[idx];
				}
			}
		} else if (cpu_map_idx == 0 && thread == 0) {
			int ret = tool_pmu__aggregate_memory_all(is_statm, vals, &present_mask);

			if (ret)
				return ret;
			tool_pmu__memory_load_group(evsel, cpu_map_idx, thread,
						    -1, vals, present_mask);
			if (!(present_mask & (1U << idx)))
				return -EINVAL;
			val = vals[idx];
		}
		perf_counts__update(count, old_count, /*raw=*/false, val);
		return 0;
	}
	case TOOL_PMU__EVENT_NONE:
	case TOOL_PMU__EVENT_MAX:
	default:
		err = -EINVAL;
	}
	if (err)
		return err;

	if (adjust) {
		__u64 ticks_per_sec = sysconf(_SC_CLK_TCK);

		delta_start *= 1e9 / ticks_per_sec;
	}
	perf_counts__update(count, old_count, /*raw=*/true, delta_start);
	return 0;
}

void evsel__tool_pmu_exit(struct evsel *evsel)
{
	enum tool_pmu_event ev = evsel__tool_event(evsel);

	if (tool_pmu__has_start_times(ev)) {
		xyarray__delete(evsel->process_time.start_times);
		xyarray__delete(evsel->process_time.accumulated_times);
		evsel->process_time.start_times = NULL;
		evsel->process_time.accumulated_times = NULL;
	} else if (tool_pmu__is_memory_event(ev)) {
		xyarray__delete(evsel->memory_stat.snapshots);
		evsel->memory_stat.snapshots = NULL;
	}
}

struct perf_pmu *tool_pmu__new(void)
{
	struct perf_pmu *tool = zalloc(sizeof(struct perf_pmu));

	if (!tool)
		return NULL;

	if (perf_pmu__init(tool, PERF_PMU_TYPE_TOOL, "tool") != 0) {
		perf_pmu__delete(tool);
		return NULL;
	}
	tool->events_table = find_core_events_table("common", "common");
	return tool;
}
