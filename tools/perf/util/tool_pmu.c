// SPDX-License-Identifier: GPL-2.0-only
#include "cgroup.h"
#include "counts.h"
#include "cputopo.h"
#include "evsel.h"
#include "pmu.h"
#include "print-events.h"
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
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <unistd.h>

#define INVALID_START_TIME ~0ULL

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
		if (c == -1)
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

bool tool_pmu__is_sched_stat_event(enum tool_pmu_event ev)
{
	return ev >= TOOL_PMU__EVENT_SCHEDSTAT_YIELD &&
	       ev <= TOOL_PMU__EVENT_SCHEDSTAT_TIMESLICES;
}

static int sched_stat_event_to_field(enum tool_pmu_event ev)
{
	if (!tool_pmu__is_sched_stat_event(ev))
		return -EINVAL;
	if (ev == TOOL_PMU__EVENT_SCHEDSTAT_YIELD)
		return 1;
	/* Field 2 is legacy 0 in /proc/schedstat v15+. */
	return (ev - TOOL_PMU__EVENT_SCHEDSTAT_YIELD) + 2;
}

static int read_sched_stat(int fd, struct perf_cpu cpu, enum tool_pmu_event ev, __u64 *val)
{
	int field = sched_stat_event_to_field(ev);
	char buf[4096];
	struct io io;
	int ch;

	if (field < 0)
		return field;

	io__init(&io, fd, buf, sizeof(buf));
	lseek(fd, 0, SEEK_SET);

	/* Search for "cpu<N> " */
	while ((ch = io__get_char(&io)) != -1) {
		__u64 cpu_num;
		int i = 1, c;

		if (ch != 'c') {
			if (ch != '\n')
				read_until_char(&io, '\n');
			continue;
		}
		c = io__get_char(&io);
		if (c != 'p') {
			if (c != '\n' && c != -1)
				read_until_char(&io, '\n');
			continue;
		}
		c = io__get_char(&io);
		if (c != 'u') {
			if (c != '\n' && c != -1)
				read_until_char(&io, '\n');
			continue;
		}
		c = io__get_dec(&io, &cpu_num);
		if (c != ' ' || (int)cpu_num != cpu.cpu) {
			if (c != '\n' && c != -1)
				read_until_char(&io, '\n');
			continue;
		}

		/* Found our CPU. Now read the field. */
		while (true) {
			__u64 v;
			int sep = io__get_dec(&io, &v);

			if (sep < 0)
				return -EINVAL;
			if (i == field) {
				*val = v;
				return 0;
			}
			if (sep == '\n')
				return -EINVAL; /* Field not found on line */
			i++;
		}
	}
	return -EINVAL;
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

static bool tool_pmu__is_memory_event(enum tool_pmu_event ev)
{
	return ev >= TOOL_PMU__EVENT_MEMORY_ANON_HUGE_PAGES &&
	       ev <= TOOL_PMU__EVENT_MEMORY_USS;
}

static const char *tool_pmu__memory_event_to_key(enum tool_pmu_event ev)
{
	switch (ev) {
	case TOOL_PMU__EVENT_MEMORY_ANON_HUGE_PAGES: return "AnonHugePages:";
	case TOOL_PMU__EVENT_MEMORY_ANONYMOUS: return "Anonymous:";
	case TOOL_PMU__EVENT_MEMORY_FILE_PMD_MAPPED: return "FilePmdMapped:";
	case TOOL_PMU__EVENT_MEMORY_KSM: return "KSM:";
	case TOOL_PMU__EVENT_MEMORY_LAZYFREE: return "LazyFree:";
	case TOOL_PMU__EVENT_MEMORY_LOCKED: return "Locked:";
	case TOOL_PMU__EVENT_MEMORY_PRIVATE_CLEAN: return "Private_Clean:";
	case TOOL_PMU__EVENT_MEMORY_PRIVATE_DIRTY: return "Private_Dirty:";
	case TOOL_PMU__EVENT_MEMORY_PRIVATE_HUGETLB: return "Private_Hugetlb:";
	case TOOL_PMU__EVENT_MEMORY_PSS: return "Pss:";
	case TOOL_PMU__EVENT_MEMORY_PSS_ANON: return "Pss_Anon:";
	case TOOL_PMU__EVENT_MEMORY_PSS_DIRTY: return "Pss_Dirty:";
	case TOOL_PMU__EVENT_MEMORY_PSS_FILE: return "Pss_File:";
	case TOOL_PMU__EVENT_MEMORY_PSS_SHMEM: return "Pss_Shmem:";
	case TOOL_PMU__EVENT_MEMORY_REFERENCED: return "Referenced:";
	case TOOL_PMU__EVENT_MEMORY_RSS: return "Rss:";
	case TOOL_PMU__EVENT_MEMORY_SHARED_CLEAN: return "Shared_Clean:";
	case TOOL_PMU__EVENT_MEMORY_SHARED_DIRTY: return "Shared_Dirty:";
	case TOOL_PMU__EVENT_MEMORY_SHARED_HUGETLB: return "Shared_Hugetlb:";
	case TOOL_PMU__EVENT_MEMORY_SHMEM_PMD_MAPPED: return "ShmemPmdMapped:";
	case TOOL_PMU__EVENT_MEMORY_SWAP: return "Swap:";
	case TOOL_PMU__EVENT_MEMORY_SWAP_PSS: return "SwapPss:";
	case TOOL_PMU__EVENT_MEMORY_DATA:
	case TOOL_PMU__EVENT_MEMORY_SIZE:
	case TOOL_PMU__EVENT_MEMORY_TEXT:
	case TOOL_PMU__EVENT_MEMORY_USS:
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
	case TOOL_PMU__EVENT_DURATION_TIME:
	case TOOL_PMU__EVENT_USER_TIME:
	case TOOL_PMU__EVENT_SYSTEM_TIME:
	case TOOL_PMU__EVENT_HAS_PMEM:
	case TOOL_PMU__EVENT_NUM_CORES:
	case TOOL_PMU__EVENT_NUM_CPUS:
	case TOOL_PMU__EVENT_NUM_CPUS_ONLINE:
	case TOOL_PMU__EVENT_NUM_DIES:
	case TOOL_PMU__EVENT_NUM_PACKAGES:
	case TOOL_PMU__EVENT_SLOTS:
	case TOOL_PMU__EVENT_SMT_ON:
	case TOOL_PMU__EVENT_SYSTEM_TSC_FREQ:
	case TOOL_PMU__EVENT_CORE_WIDE:
	case TOOL_PMU__EVENT_TARGET_CPU:
	case TOOL_PMU__EVENT_NONE:
	case TOOL_PMU__EVENT_MAX:
	default: return NULL;
	}
}

static int read_proc_status_u64(struct io *io, const char *key, u64 *val)
{
	int ch;

	while ((ch = io__get_char(io)) != -1) {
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
					if (ch != '\n' && ch != -1)
						read_until_char(io, '\n');
					return 0;
				}
			}
		}
		/* Skip rest of line */
		if (ch != '\n' && ch != -1)
			read_until_char(io, '\n');
	}
	return -EINVAL;
}

static int read_pid_tgid(int dir_fd, int *tgid)
{
	char buf[1024];
	struct io io;
	u64 val;
	int fd, ret;

	fd = openat(dir_fd, "status", O_RDONLY);
	if (fd < 0)
		return -errno;

	io__init(&io, fd, buf, sizeof(buf));
	ret = read_proc_status_u64(&io, "Tgid:", &val);
	close(fd);
	if (!ret)
		*tgid = (int)val;
	return ret;
}

static int read_smaps_rollup_field(struct io *io, const char *key, u64 *val)
{
	int ret = read_proc_status_u64(io, key, val);

	if (!ret)
		*val *= 1024; /* Convert kB to bytes */
	return ret;
}

static int read_smaps_rollup(int fd, enum tool_pmu_event ev, u64 *val)
{
	char buf[4096];
	struct io io;

	lseek(fd, 0, SEEK_SET);
	io__init(&io, fd, buf, sizeof(buf));

	if (ev == TOOL_PMU__EVENT_MEMORY_USS) {
		u64 pc, pd;
		int ret;

		ret = read_smaps_rollup_field(&io, "Private_Clean:", &pc);
		if (ret)
			return ret;
		ret = read_smaps_rollup_field(&io, "Private_Dirty:", &pd);
		if (ret) {
			lseek(fd, 0, SEEK_SET);
			io__init(&io, fd, buf, sizeof(buf));
			ret = read_smaps_rollup_field(&io, "Private_Dirty:", &pd);
			if (ret)
				return ret;
		}
		*val = pc + pd;
		return 0;
	}

	return read_smaps_rollup_field(&io, tool_pmu__memory_event_to_key(ev), val);
}

static int read_statm(int fd, enum tool_pmu_event ev, u64 *val)
{
	long page_sz = sysconf(_SC_PAGE_SIZE);
	char buf[128];
	struct io io;
	__u64 v;

	if (page_sz <= 0)
		return -EINVAL;

	io__init(&io, fd, buf, sizeof(buf));
	lseek(fd, 0, SEEK_SET);

	/* Size */
	if (io__get_dec(&io, &v) != ' ')
		return -EINVAL;
	if (ev == TOOL_PMU__EVENT_MEMORY_SIZE) {
		*val = v * page_sz;
		return 0;
	}

	/* Resident */
	if (io__get_dec(&io, &v) != ' ') /* Skip */
		return -EINVAL;

	/* Shared */
	if (io__get_dec(&io, &v) != ' ') /* Skip */
		return -EINVAL;

	/* Text */
	if (io__get_dec(&io, &v) != ' ')
		return -EINVAL;
	if (ev == TOOL_PMU__EVENT_MEMORY_TEXT) {
		*val = v * page_sz;
		return 0;
	}

	/* Lib */
	if (io__get_dec(&io, &v) != ' ') /* Skip */
		return -EINVAL;

	/* Data */
	if (io__get_dec(&io, &v) < 0)
		return -EINVAL;
	if (ev == TOOL_PMU__EVENT_MEMORY_DATA) {
		*val = v * page_sz;
		return 0;
	}

	return -EINVAL;
}

static bool tool_pmu__is_net_event(enum tool_pmu_event ev)
{
	return ev >= TOOL_PMU__EVENT_NET_RX_BYTES &&
	       ev <= TOOL_PMU__EVENT_NET_TX_COMPRESSED;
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
		if (ch == -1 || ch == '\n') {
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

static int read_net_dev(int fd, enum tool_pmu_event ev, __u64 *val)
{
	struct io io;
	char buf[4096];
	int index = ev - TOOL_PMU__EVENT_NET_RX_BYTES;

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

	*val = 0;
	while (true) {
		int ch = io__get_char(&io);
		int i, term = 0;
		__u64 v;

		if (ch == -1)
			break;
		while (ch == ' ' || ch == '\t')
			ch = io__get_char(&io);
		if (ch == -1)
			break;
		while (ch != ':' && ch != -1 && ch != '\n')
			ch = io__get_char(&io);
		if (ch != ':') {
			if (ch == '\n')
				continue;
			if (ch == -1)
				break;
			read_until_char(&io, '\n');
			continue;
		}
		for (i = 0; i < index; i++) {
			if (read_net_dev_col(&io, &v, &term))
				break;
		}
		if (i == index && !read_net_dev_col(&io, &v, &term))
			*val += v;
		if (term != '\n' && term != -1)
			read_until_char(&io, '\n');
		if (term == -1)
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
		if (!evsel->process_time.start_times) {
			evsel->process_time.start_times =
				xyarray__new(perf_cpu_map__nr(cpus), nthreads, sizeof(__u64));
			if (!evsel->process_time.start_times)
				return -ENOMEM;
		}
		if (!evsel->process_time.accumulated_times) {
			evsel->process_time.accumulated_times =
				xyarray__new(perf_cpu_map__nr(cpus), nthreads, sizeof(__u64));
			if (!evsel->process_time.accumulated_times)
				return -ENOMEM;
		}
	}
	return 0;
}

#define FD(e, x, y) (*(int *)xyarray__entry(e->core.fd, x, y))

static int tool_pmu__read_stat(struct evsel *evsel, int cpu_map_idx, int thread, __u64 *val)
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
		if (cpu_map_idx == 0 && thread == 0)
			return read_net_dev(fd, ev, val);
		*val = 0;
		return 0;
	}

	if (tool_pmu__is_sched_stat_event(ev)) {
		if (thread == 0) {
			struct perf_cpu cpu = perf_cpu_map__cpu(evsel->core.cpus, cpu_map_idx);

			return read_sched_stat(fd, cpu, ev, val);
		}
		*val = 0;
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

static int open_memory_pid_dir(enum tool_pmu_event ev, int pid,
			       int *seen_tgids, int *nr_seen_tgids, int *out_fd)
{
	const char *file = "smaps_rollup";
	int dir_fd, test_fd, tgid = -1;
	char buf[PATH_MAX];

	*out_fd = -1;
	snprintf(buf, sizeof(buf), "%s/%d", procfs__mountpoint(), pid);
	dir_fd = open(buf, O_RDONLY | O_DIRECTORY);
	if (dir_fd < 0)
		return -errno;

	if (seen_tgids) {
		int err = read_pid_tgid(dir_fd, &tgid);

		if (err) {
			close(dir_fd);
			return err;
		}
		for (int i = 0; i < *nr_seen_tgids; i++) {
			if (seen_tgids[i] == tgid) {
				close(dir_fd);
				return 0;
			}
		}
	}

	if (ev == TOOL_PMU__EVENT_MEMORY_SIZE ||
	    ev == TOOL_PMU__EVENT_MEMORY_DATA ||
	    ev == TOOL_PMU__EVENT_MEMORY_TEXT)
		file = "statm";

	test_fd = openat(dir_fd, file, O_RDONLY);
	if (test_fd < 0) {
		int err = -errno;

		close(dir_fd);
		return err;
	}
	close(test_fd);

	if (seen_tgids)
		seen_tgids[(*nr_seen_tgids)++] = tgid;

	*out_fd = dir_fd;
	return 0;
}

static bool tool_pmu__is_initially_disabled(const struct evsel *evsel)
{
	const struct evsel *leader = evsel__leader(evsel);

	return evsel->core.attr.disabled || (leader && leader->core.attr.disabled);
}

static int evsel__tool_pmu_open_one(struct evsel *evsel, enum tool_pmu_event ev,
				    int pid, int idx, int thread,
				    int *seen_tgids, int *nr_seen_tgids)
{
	if (tool_pmu__has_start_times(ev)) {
		__u64 *start_time = NULL;
		__u64 *accumulated_time = NULL;
		char buf[PATH_MAX];
		int fd = -1, err;

		if (tool_pmu__is_net_event(ev)) {
			if (pid > -1 || evsel->cgrp)
				return -EINVAL;
			if (idx == 0 && thread == 0) {
				snprintf(buf, sizeof(buf), "%s/net/dev", procfs__mountpoint());
				fd = open(buf, O_RDONLY);
				if (fd < 0)
					return -errno;
			}
		} else if (tool_pmu__is_sched_stat_event(ev)) {
			if (pid > -1 || evsel->cgrp)
				return -EINVAL;
			if (thread == 0) {
				snprintf(buf, sizeof(buf), "%s/schedstat", procfs__mountpoint());
				fd = open(buf, O_RDONLY);
				if (fd < 0)
					return -errno;
			}
		} else {
			if (pid > -1) {
				snprintf(buf, sizeof(buf), "%s/%d/stat", procfs__mountpoint(), pid);
				evsel->pid_stat = true;
			} else {
				snprintf(buf, sizeof(buf), "%s/stat", procfs__mountpoint());
			}
			fd = open(buf, O_RDONLY);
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
			*start_time = INVALID_START_TIME;
		} else {
			evsel->disabled = false;
			err = tool_pmu__read_stat(evsel, idx, thread, start_time);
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
		if (pid > -1) {
			evsel->pid_stat = true;
			if (idx == 0) {
				int err = open_memory_pid_dir(ev, pid, seen_tgids,
							      nr_seen_tgids, &fd);

				if (err)
					return err;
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
	int pid = -1, idx = 0, thread = 0, nthreads, err = 0;
	int *seen_tgids = NULL, nr_seen_tgids = 0;

	if (evsel->core.attr.sample_period) { /* no sampling */
		errno = EINVAL;
		return -EINVAL;
	}

	if (ev == TOOL_PMU__EVENT_NUM_CPUS)
		return 0;

	if (ev == TOOL_PMU__EVENT_DURATION_TIME) {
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
		seen_tgids = calloc(nthreads, sizeof(*seen_tgids));
		if (!seen_tgids) {
			errno = ENOMEM;
			return -ENOMEM;
		}
	}

	for (idx = start_cpu_map_idx; idx < end_cpu_map_idx; idx++) {
		for (thread = 0; thread < nthreads; thread++) {
			if (!evsel->cgrp && !evsel->core.system_wide)
				pid = perf_thread_map__pid(threads, thread);

			err = evsel__tool_pmu_open_one(evsel, ev, pid, idx, thread,
						       seen_tgids, &nr_seen_tgids);
			if (err)
				goto out_close;
		}
	}
	free(seen_tgids);
	return 0;
out_close:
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

static int tool_pmu__aggregate_memory_event(enum tool_pmu_event ev, u64 *val)
{
	struct io_dir iod;
	struct io_dirent64 *ent;
	char buf[PATH_MAX];
	int fd, proc_fd;
	u64 pid_val;

	*val = 0;
	proc_fd = open(procfs__mountpoint(), O_DIRECTORY | O_RDONLY);
	if (proc_fd < 0)
		return -errno;

	io_dir__init(&iod, proc_fd);

	while ((ent = io_dir__readdir(&iod)) != NULL) {
		if (!isdigit((unsigned char)ent->d_name[0]))
			continue;

		if (!io_dir__is_dir(&iod, ent))
			continue;

		if (ev == TOOL_PMU__EVENT_MEMORY_SIZE ||
		    ev == TOOL_PMU__EVENT_MEMORY_DATA ||
		    ev == TOOL_PMU__EVENT_MEMORY_TEXT)
			snprintf(buf, sizeof(buf), "%s/statm", ent->d_name);
		else
			snprintf(buf, sizeof(buf), "%s/smaps_rollup", ent->d_name);

		fd = openat(proc_fd, buf, O_RDONLY);
		if (fd < 0)
			continue;

		if (ev == TOOL_PMU__EVENT_MEMORY_SIZE ||
		    ev == TOOL_PMU__EVENT_MEMORY_DATA ||
		    ev == TOOL_PMU__EVENT_MEMORY_TEXT) {
			if (!read_statm(fd, ev, &pid_val))
				*val += pid_val;
		} else {
			if (!read_smaps_rollup(fd, ev, &pid_val))
				*val += pid_val;
		}
		close(fd);
	}
	close(proc_fd);
	return 0;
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
	case TOOL_PMU__EVENT_SYSTEM_TIME:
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
	case TOOL_PMU__EVENT_SCHEDSTAT_TIMESLICES: {
		__u64 *accumulated_ptr = evsel->process_time.accumulated_times ?
			xyarray__entry(evsel->process_time.accumulated_times, cpu_map_idx, thread) :
			NULL;
		__u64 accumulated = accumulated_ptr ? *accumulated_ptr : 0;

		if (!accumulated_ptr || evsel->disabled) {
			delta_start = accumulated;
		} else {
			__u64 *start_time = xyarray__entry(evsel->process_time.start_times,
							   cpu_map_idx, thread);
			__u64 cur_time;

			err = tool_pmu__read_stat(evsel, cpu_map_idx, thread, &cur_time);
			if (!err) {
				if (start_time && *start_time != INVALID_START_TIME &&
				    cur_time >= *start_time)
					delta_start = accumulated + (cur_time - *start_time);
				else
					delta_start = accumulated;
			}
		}
		adjust = (ev == TOOL_PMU__EVENT_USER_TIME || ev == TOOL_PMU__EVENT_SYSTEM_TIME);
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
		u64 val = 0;

		if (evsel->pid_stat) {
			if (cpu_map_idx == 0) {
				int dir_fd = FD(evsel, 0, thread);

				if (dir_fd >= 0) {
					bool is_statm = ev == TOOL_PMU__EVENT_MEMORY_SIZE ||
							ev == TOOL_PMU__EVENT_MEMORY_DATA ||
							ev == TOOL_PMU__EVENT_MEMORY_TEXT;
					int fd = openat(dir_fd,
							is_statm ? "statm" : "smaps_rollup",
							O_RDONLY);
					int ret;

					if (fd < 0)
						return -errno;
					ret = is_statm ? read_statm(fd, ev, &val)
						       : read_smaps_rollup(fd, ev, &val);
					close(fd);
					if (ret)
						return ret;
				}
			}
		} else if (cpu_map_idx == 0 && thread == 0) {
			int ret = tool_pmu__aggregate_memory_event(ev, &val);

			if (ret)
				return ret;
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
