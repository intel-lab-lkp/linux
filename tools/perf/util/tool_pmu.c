// SPDX-License-Identifier: GPL-2.0-only
#include "cgroup.h"
#include "counts.h"
#include "cputopo.h"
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
#include <linux/time64.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define INVALID_START_TIME ~0ULL
#define TOOL_PMU_CACHE_TTL_NS (10ULL * NSEC_PER_MSEC)
#define NR_MEMORY_EVENTS \
	(TOOL_PMU__EVENT_MEMORY_USS - TOOL_PMU__EVENT_MEMORY_ANON_HUGE_PAGES + 1)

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

enum schedstat_read_phase {
	SCHEDSTAT_PHASE_NONE = 0,
	SCHEDSTAT_PHASE_OPEN,
	SCHEDSTAT_PHASE_ENABLE,
	SCHEDSTAT_PHASE_DISABLE,
	SCHEDSTAT_PHASE_READ,
};

struct schedstat_cpu_entry {
	__u64 vals[NR_SCHEDSTAT_EVENTS];
	bool present;
};

struct schedstat_cache {
	pthread_mutex_t lock;
	enum schedstat_read_phase phase;
	dev_t dev;
	ino_t ino;
	off_t size;
	struct timespec mtim;
	u64 time_ns;
	const struct evsel *first_evsel;
	int first_cpu;
	const struct evsel *last_evsel;
	int last_cpu;
	size_t nr_cpus;
	size_t cap;
	struct schedstat_cpu_entry *cpus;
};

static struct schedstat_cache schedstat_cache = {
	.lock = PTHREAD_MUTEX_INITIALIZER,
	.first_cpu = -1,
	.last_cpu = -1,
};

static void __attribute__((destructor)) schedstat_cache__exit(void)
{
	free(schedstat_cache.cpus);
	schedstat_cache.cpus = NULL;
	schedstat_cache.nr_cpus = 0;
	schedstat_cache.cap = 0;
}

bool tool_pmu__is_sched_stat_event(enum tool_pmu_event ev)
{
	return ev >= TOOL_PMU__EVENT_SCHEDSTAT_YIELD &&
	       ev <= TOOL_PMU__EVENT_SCHEDSTAT_TIMESLICES;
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

static int parse_sched_stat_cpu_line(struct io *io, __u64 vals[NR_SCHEDSTAT_EVENTS])
{
	__u64 v;
	int sep;

	for (int i = 1; i <= 9; i++) {
		sep = io__get_dec(io, &v);
		if (sep < 0 || (sep != ' ' && sep != '\n')) {
			if (!(sep == -1 && io->eof))
				read_until_char(io, '\n');
			return -EINVAL;
		}
		if (i == 1)
			vals[0] = v;
		else if (i >= 3)
			vals[i - 2] = v;
		if (sep == '\n')
			return i == 9 ? 0 : -EINVAL;
	}
	read_until_char(io, '\n');
	return 0;
}

static int read_sched_stat_all(int fd, struct schedstat_cache *cache)
{
	size_t max_cpu = 0;
	char buf[8192];
	struct io io;
	int ch;

	for (size_t i = 0; i < cache->cap; i++)
		cache->cpus[i].present = false;

	io__init(&io, fd, buf, sizeof(buf));
	lseek(fd, 0, SEEK_SET);

	while (!((ch = io__get_char(&io)) == -1 && io.eof)) {
		__u64 cpu_num, vals[NR_SCHEDSTAT_EVENTS];
		int c;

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
		c = io__get_dec(&io, &cpu_num);
		if (c != ' ' || cpu_num >= SCHEDSTAT_MAX_CPU) {
			if (c != '\n' && !(c == -1 && io.eof))
				read_until_char(&io, '\n');
			continue;
		}
		if (parse_sched_stat_cpu_line(&io, vals))
			continue;

		if (cpu_num >= cache->cap) {
			size_t new_cap = cache->cap ? cache->cap : 64;
			struct schedstat_cpu_entry *tmp;

			while (new_cap <= cpu_num)
				new_cap *= 2;
			if (new_cap > SCHEDSTAT_MAX_CPU)
				new_cap = SCHEDSTAT_MAX_CPU;
			tmp = realloc(cache->cpus, new_cap * sizeof(*tmp));
			if (!tmp) {
				cache->nr_cpus = 0;
				return -ENOMEM;
			}
			memset(tmp + cache->cap, 0,
			       (new_cap - cache->cap) * sizeof(*tmp));
			cache->cpus = tmp;
			cache->cap = new_cap;
		}
		memcpy(cache->cpus[cpu_num].vals, vals, sizeof(vals));
		cache->cpus[cpu_num].present = true;
		if (cpu_num + 1 > max_cpu)
			max_cpu = cpu_num + 1;
	}

	if (!max_cpu) {
		cache->nr_cpus = 0;
		return -EINVAL;
	}
	cache->nr_cpus = max_cpu;
	return 0;
}

static int read_sched_stat(const struct evsel *evsel, int fd,
			   struct perf_cpu cpu, enum tool_pmu_event ev,
			   enum schedstat_read_phase phase, __u64 *val)
{
	int ev_idx = ev - TOOL_PMU__EVENT_SCHEDSTAT_YIELD;
	u64 now, read_start;
	struct stat st;
	int ret;

	if (!tool_pmu__is_sched_stat_event(ev) || cpu.cpu < 0)
		return -EINVAL;

	if (fstat(fd, &st) < 0)
		return -errno;

	pthread_mutex_lock(&schedstat_cache.lock);
	now = rdclock();
	if (schedstat_cache.nr_cpus &&
	    schedstat_cache.phase == phase &&
	    schedstat_cache.dev == st.st_dev &&
	    schedstat_cache.ino == st.st_ino &&
	    schedstat_cache.size == st.st_size &&
	    (st.st_size == 0 ||
	     (schedstat_cache.mtim.tv_sec == st.st_mtim.tv_sec &&
	      schedstat_cache.mtim.tv_nsec == st.st_mtim.tv_nsec)) &&
	    now >= schedstat_cache.time_ns &&
	    now - schedstat_cache.time_ns <= TOOL_PMU_CACHE_TTL_NS &&
	    !(schedstat_cache.first_evsel == evsel &&
	      schedstat_cache.first_cpu == cpu.cpu) &&
	    !(schedstat_cache.last_evsel == evsel &&
	      schedstat_cache.last_cpu == cpu.cpu)) {
		schedstat_cache.last_evsel = evsel;
		schedstat_cache.last_cpu = cpu.cpu;
		if ((size_t)cpu.cpu >= schedstat_cache.nr_cpus ||
		    !schedstat_cache.cpus[cpu.cpu].present) {
			pthread_mutex_unlock(&schedstat_cache.lock);
			return -EINVAL;
		}
		*val = schedstat_cache.cpus[cpu.cpu].vals[ev_idx];
		pthread_mutex_unlock(&schedstat_cache.lock);
		return 0;
	}

	read_start = rdclock();
	ret = read_sched_stat_all(fd, &schedstat_cache);
	if (ret) {
		pthread_mutex_unlock(&schedstat_cache.lock);
		return ret;
	}

	schedstat_cache.phase = phase;
	schedstat_cache.dev = st.st_dev;
	schedstat_cache.ino = st.st_ino;
	schedstat_cache.size = st.st_size;
	schedstat_cache.mtim = st.st_mtim;
	schedstat_cache.time_ns = read_start;
	schedstat_cache.first_evsel = evsel;
	schedstat_cache.first_cpu = cpu.cpu;
	schedstat_cache.last_evsel = evsel;
	schedstat_cache.last_cpu = cpu.cpu;

	if ((size_t)cpu.cpu >= schedstat_cache.nr_cpus ||
	    !schedstat_cache.cpus[cpu.cpu].present) {
		pthread_mutex_unlock(&schedstat_cache.lock);
		return -EINVAL;
	}

	*val = schedstat_cache.cpus[cpu.cpu].vals[ev_idx];
	pthread_mutex_unlock(&schedstat_cache.lock);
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

static bool tool_pmu__is_memory_event(enum tool_pmu_event ev)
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

	fd = openat(dir_fd, "status", O_RDONLY);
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
	lseek(fd, 0, SEEK_SET);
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
	lseek(fd, 0, SEEK_SET);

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

struct pid_smaps_cache_entry {
	dev_t dev;
	ino_t ino;
	u64 time_ns;
	u64 vals[NR_MEMORY_EVENTS];
	u32 present_mask;
	u32 seen_mask;
	bool occupied;
};

struct pid_smaps_cache {
	pthread_mutex_t lock;
	u64 gen;
	unsigned int batch_depth;
	size_t cap;
	size_t count;
	struct pid_smaps_cache_entry *entries;
};

struct memory_event_cache {
	pthread_mutex_t lock;
	u64 gen;
	unsigned int batch_depth;
	u64 time_ns;
	u64 vals[NR_MEMORY_EVENTS];
	u32 present_mask;
	u32 seen_mask;
	bool valid;
};

static struct pid_smaps_cache pid_smaps_cache = {
	.lock = PTHREAD_MUTEX_INITIALIZER,
};
static struct memory_event_cache sys_smaps_cache = {
	.lock = PTHREAD_MUTEX_INITIALIZER,
};
static struct memory_event_cache sys_statm_cache = {
	.lock = PTHREAD_MUTEX_INITIALIZER,
};

static void __attribute__((destructor)) pid_smaps_cache__exit(void)
{
	free(pid_smaps_cache.entries);
	pid_smaps_cache.entries = NULL;
	pid_smaps_cache.cap = 0;
	pid_smaps_cache.count = 0;
}

static size_t pid_smaps_cache__slot(size_t cap, dev_t dev, ino_t ino)
{
	return (((size_t)ino ^ ((size_t)dev * 2654435761U)) * 2654435761U) & (cap - 1);
}

static struct pid_smaps_cache_entry *
pid_smaps_cache__find(struct pid_smaps_cache *c, dev_t dev, ino_t ino)
{
	size_t mask, slot;

	if (!c->cap)
		return NULL;
	mask = c->cap - 1;
	slot = pid_smaps_cache__slot(c->cap, dev, ino);
	while (c->entries[slot].occupied) {
		if (c->entries[slot].dev == dev && c->entries[slot].ino == ino)
			return &c->entries[slot];
		slot = (slot + 1) & mask;
	}
	return NULL;
}

static int pid_smaps_cache__ensure_cap(struct pid_smaps_cache *c)
{
	struct pid_smaps_cache_entry *new_entries;
	size_t new_cap, new_count = 0;

	if (c->cap && (c->count + 1) * 2 <= c->cap)
		return 0;

	if (!c->batch_depth && c->cap >= 256) {
		memset(c->entries, 0, c->cap * sizeof(*c->entries));
		c->count = 0;
		return 0;
	}

	new_cap = c->cap ? c->cap * 2 : 64;
	if (new_cap > (1U << 20))
		return -ENOMEM;

	new_entries = calloc(new_cap, sizeof(*new_entries));
	if (!new_entries)
		return -ENOMEM;

	for (size_t i = 0; i < c->cap; i++) {
		struct pid_smaps_cache_entry *old = &c->entries[i];
		size_t slot;

		if (!old->occupied || !old->present_mask)
			continue;
		slot = pid_smaps_cache__slot(new_cap, old->dev, old->ino);
		while (new_entries[slot].occupied)
			slot = (slot + 1) & (new_cap - 1);
		new_entries[slot] = *old;
		new_count++;
	}
	free(c->entries);
	c->entries = new_entries;
	c->cap = new_cap;
	c->count = new_count;
	return 0;
}

static struct pid_smaps_cache_entry *
pid_smaps_cache__insert_slot(struct pid_smaps_cache *c, dev_t dev, ino_t ino)
{
	size_t mask = c->cap - 1;
	size_t slot = pid_smaps_cache__slot(c->cap, dev, ino);

	while (c->entries[slot].occupied)
		slot = (slot + 1) & mask;
	c->count++;
	return &c->entries[slot];
}

void tool_pmu__memory_cache_begin(void)
{
	pthread_mutex_lock(&pid_smaps_cache.lock);
	if (pid_smaps_cache.batch_depth++ == 0) {
		pid_smaps_cache.gen++;
		if (pid_smaps_cache.entries) {
			memset(pid_smaps_cache.entries, 0,
			       pid_smaps_cache.cap * sizeof(*pid_smaps_cache.entries));
			pid_smaps_cache.count = 0;
		}
	}
	pthread_mutex_unlock(&pid_smaps_cache.lock);

	pthread_mutex_lock(&sys_smaps_cache.lock);
	if (sys_smaps_cache.batch_depth++ == 0) {
		sys_smaps_cache.gen++;
		sys_smaps_cache.valid = false;
	}
	pthread_mutex_unlock(&sys_smaps_cache.lock);

	pthread_mutex_lock(&sys_statm_cache.lock);
	if (sys_statm_cache.batch_depth++ == 0) {
		sys_statm_cache.gen++;
		sys_statm_cache.valid = false;
	}
	pthread_mutex_unlock(&sys_statm_cache.lock);
}

void tool_pmu__memory_cache_end(void)
{
	pthread_mutex_lock(&pid_smaps_cache.lock);
	if (pid_smaps_cache.batch_depth > 0 && --pid_smaps_cache.batch_depth == 0) {
		pid_smaps_cache.gen++;
		free(pid_smaps_cache.entries);
		pid_smaps_cache.entries = NULL;
		pid_smaps_cache.cap = 0;
		pid_smaps_cache.count = 0;
	}
	pthread_mutex_unlock(&pid_smaps_cache.lock);

	pthread_mutex_lock(&sys_smaps_cache.lock);
	if (sys_smaps_cache.batch_depth > 0 && --sys_smaps_cache.batch_depth == 0) {
		sys_smaps_cache.gen++;
		sys_smaps_cache.valid = false;
	}
	pthread_mutex_unlock(&sys_smaps_cache.lock);

	pthread_mutex_lock(&sys_statm_cache.lock);
	if (sys_statm_cache.batch_depth > 0 && --sys_statm_cache.batch_depth == 0) {
		sys_statm_cache.gen++;
		sys_statm_cache.valid = false;
	}
	pthread_mutex_unlock(&sys_statm_cache.lock);
}

static int read_pid_memory_event(int dir_fd, enum tool_pmu_event ev, u64 *val)
{
	int idx = tool_pmu__memory_event_idx(ev);
	u32 ev_bit = 1U << idx;
	u64 vals[NR_MEMORY_EVENTS], now, read_start, gen_before;
	u32 present_mask;
	struct pid_smaps_cache_entry *e;
	struct stat st;
	int fd, ret;

	if (tool_pmu__is_statm_event(ev)) {
		fd = openat(dir_fd, "statm", O_RDONLY);
		if (fd < 0)
			return -errno;
		ret = read_statm_all(fd, vals, &present_mask);
		close(fd);
		if (ret)
			return ret;
		*val = vals[idx];
		return 0;
	}

	if (fstat(dir_fd, &st) < 0)
		return -errno;

	pthread_mutex_lock(&pid_smaps_cache.lock);
	gen_before = pid_smaps_cache.gen;
	now = rdclock();
	e = pid_smaps_cache__find(&pid_smaps_cache, st.st_dev, st.st_ino);
	if (e && e->present_mask &&
	    (pid_smaps_cache.batch_depth > 0 ||
	     (!(e->seen_mask & ev_bit) &&
	      now >= e->time_ns &&
	      now - e->time_ns <= TOOL_PMU_CACHE_TTL_NS))) {
		e->seen_mask |= ev_bit;
		if (e->present_mask & ev_bit) {
			*val = e->vals[idx];
			ret = 0;
		} else {
			ret = -EINVAL;
		}
		pthread_mutex_unlock(&pid_smaps_cache.lock);
		return ret;
	}
	pthread_mutex_unlock(&pid_smaps_cache.lock);

	read_start = rdclock();
	fd = openat(dir_fd, "smaps_rollup", O_RDONLY);
	if (fd < 0) {
		ret = -errno;
		goto err_invalidate;
	}
	ret = read_smaps_rollup_all(fd, vals, &present_mask);
	close(fd);
	if (ret)
		goto err_invalidate;

	pthread_mutex_lock(&pid_smaps_cache.lock);
	if (pid_smaps_cache.gen == gen_before) {
		e = pid_smaps_cache__find(&pid_smaps_cache, st.st_dev, st.st_ino);
		if (!e && pid_smaps_cache__ensure_cap(&pid_smaps_cache) == 0)
			e = pid_smaps_cache__insert_slot(&pid_smaps_cache,
							 st.st_dev, st.st_ino);
		if (e && (!e->present_mask || read_start >= e->time_ns)) {
			e->dev = st.st_dev;
			e->ino = st.st_ino;
			e->time_ns = read_start;
			memcpy(e->vals, vals, sizeof(vals));
			e->present_mask = present_mask;
			e->seen_mask = ev_bit;
			e->occupied = true;
		}
	}
	pthread_mutex_unlock(&pid_smaps_cache.lock);

	if (!(present_mask & ev_bit))
		return -EINVAL;
	*val = vals[idx];
	return 0;

err_invalidate:
	pthread_mutex_lock(&pid_smaps_cache.lock);
	if (pid_smaps_cache.gen == gen_before) {
		e = pid_smaps_cache__find(&pid_smaps_cache, st.st_dev, st.st_ino);
		if (e && e->present_mask && read_start >= e->time_ns)
			e->present_mask = 0;
	}
	pthread_mutex_unlock(&pid_smaps_cache.lock);
	return ret;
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
		for (i = 0; i < index; i++) {
			if (read_net_dev_col(&io, &v, &term))
				break;
		}
		if (i == index && !read_net_dev_col(&io, &v, &term))
			*val += v;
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

static int tool_pmu__read_stat(struct evsel *evsel, int cpu_map_idx, int thread,
			       enum schedstat_read_phase phase, __u64 *val)
{
	enum tool_pmu_event ev = evsel__tool_event(evsel);
	bool system = ev == TOOL_PMU__EVENT_SYSTEM_TIME;
	int *fd_ptr, fd, err = 0;

	if (tool_pmu__is_sched_stat_event(ev)) {
		fd_ptr = evsel->core.fd ? xyarray__entry(evsel->core.fd, 0, 0) : NULL;
		fd = fd_ptr ? *fd_ptr : -1;
		if (fd < 0 || thread != 0 || cpu_map_idx < 0 ||
		    (unsigned int)cpu_map_idx >= perf_cpu_map__nr(evsel->core.cpus)) {
			*val = 0;
			return 0;
		}
		return read_sched_stat(evsel, fd,
				       perf_cpu_map__cpu(evsel->core.cpus, cpu_map_idx),
				       ev, phase, val);
	}

	fd_ptr = evsel->core.fd ? xyarray__entry(evsel->core.fd, cpu_map_idx, thread) : NULL;
	fd = fd_ptr ? *fd_ptr : -1;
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
			       int *seen_tgids, size_t seen_tgids_cap, int *out_fd)
{
	const char *file = "smaps_rollup";
	int dir_fd, test_fd, tgid = -1;
	char buf[PATH_MAX];

	*out_fd = -1;
	snprintf(buf, sizeof(buf), "%s/%d", procfs__mountpoint(), pid);
	dir_fd = open(buf, O_RDONLY | O_DIRECTORY);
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

			snprintf(buf, sizeof(buf), "%s/%d", procfs__mountpoint(), tgid);
			tgid_fd = open(buf, O_RDONLY | O_DIRECTORY);
			if (tgid_fd >= 0) {
				close(dir_fd);
				dir_fd = tgid_fd;
			}
		}
	}

	if (tool_pmu__is_statm_event(ev))
		file = "statm";

	test_fd = openat(dir_fd, file, O_RDONLY);
	if (test_fd < 0) {
		int err = -errno;

		if (err == -ENOENT && faccessat(dir_fd, "stat", F_OK, 0) < 0)
			err = -ESRCH;
		close(dir_fd);
		return err;
	}
	close(test_fd);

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

static bool tool_pmu__is_initially_disabled(const struct evsel *evsel)
{
	const struct evsel *leader = evsel__leader(evsel);

	return evsel->core.attr.disabled || (leader && leader->core.attr.disabled);
}

static int evsel__tool_pmu_open_one(struct evsel *evsel, enum tool_pmu_event ev,
				    int pid, int idx, int thread,
				    int *seen_tgids, size_t seen_tgids_cap)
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
			if (idx == 0 && thread == 0) {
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
			err = tool_pmu__read_stat(evsel, idx, thread,
						  SCHEDSTAT_PHASE_OPEN, start_time);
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
							      seen_tgids_cap, &fd);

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
	enum rlimit_action set_rlimit = NO_CHANGE;
	int pid = -1, idx = 0, thread = 0, nthreads, err = 0;
	int *seen_tgids = NULL;
	size_t seen_tgids_cap = 0;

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
						       seen_tgids, seen_tgids_cap);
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
	bool is_statm = tool_pmu__is_statm_event(ev);
	struct memory_event_cache *cache = is_statm ? &sys_statm_cache : &sys_smaps_cache;
	int idx = tool_pmu__memory_event_idx(ev);
	u32 ev_bit = 1U << idx;
	u64 totals[NR_MEMORY_EVENTS] = { 0 };
	u64 now, read_start, gen_before;
	u32 total_present = 0;
	struct io_dir iod;
	struct io_dirent64 *ent;
	char buf[PATH_MAX];
	int fd, proc_fd;

	pthread_mutex_lock(&cache->lock);
	gen_before = cache->gen;
	now = rdclock();
	if (cache->valid &&
	    (cache->batch_depth > 0 ||
	     (!(cache->seen_mask & ev_bit) &&
	      now >= cache->time_ns &&
	      now - cache->time_ns <= TOOL_PMU_CACHE_TTL_NS))) {
		int ret;

		cache->seen_mask |= ev_bit;
		if (cache->present_mask & ev_bit) {
			*val = cache->vals[idx];
			ret = 0;
		} else {
			ret = -EINVAL;
		}
		pthread_mutex_unlock(&cache->lock);
		return ret;
	}
	pthread_mutex_unlock(&cache->lock);

	*val = 0;
	read_start = rdclock();
	proc_fd = open(procfs__mountpoint(), O_DIRECTORY | O_RDONLY);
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

		fd = openat(proc_fd, buf, O_RDONLY);
		if (fd < 0)
			continue;

		ret = is_statm ? read_statm_all(fd, pid_vals, &pid_present)
			       : read_smaps_rollup_all(fd, pid_vals, &pid_present);
		close(fd);
		if (ret)
			continue;

		for (int i = 0; i < NR_MEMORY_EVENTS; i++) {
			if (pid_present & (1U << i)) {
				totals[i] += pid_vals[i];
				total_present |= 1U << i;
			}
		}
	}
	close(proc_fd);

	pthread_mutex_lock(&cache->lock);
	if (cache->gen == gen_before &&
	    (!cache->valid || read_start >= cache->time_ns)) {
		memcpy(cache->vals, totals, sizeof(totals));
		cache->present_mask = total_present;
		cache->seen_mask = ev_bit;
		cache->time_ns = read_start;
		cache->valid = true;
	}
	pthread_mutex_unlock(&cache->lock);

	if (!(total_present & ev_bit))
		return -EINVAL;
	*val = totals[idx];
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

			err = tool_pmu__read_stat(evsel, cpu_map_idx, thread,
						  SCHEDSTAT_PHASE_ENABLE, &val);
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

			err = tool_pmu__read_stat(evsel, cpu_map_idx, thread,
						  SCHEDSTAT_PHASE_DISABLE, &val);
			if (!err) {
				if (*start_time != INVALID_START_TIME)
					*accumulated_time +=
						tool_pmu__counter_delta(ev, val, *start_time);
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

			err = tool_pmu__read_stat(evsel, cpu_map_idx, thread,
						  SCHEDSTAT_PHASE_READ, &cur_time);
			if (!err) {
				if (start_time && *start_time != INVALID_START_TIME)
					delta_start = accumulated +
						tool_pmu__counter_delta(ev, cur_time, *start_time);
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
					int ret = read_pid_memory_event(dir_fd, ev, &val);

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
