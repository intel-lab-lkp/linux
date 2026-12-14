// SPDX-License-Identifier: (LGPL-2.1 OR BSD-2-Clause)
#include "counts.h"
#include "debug.h"
#include "evsel.h"
#include "nvme_pmu.h"
#include "pmu.h"
#include "rlimit.h"
#include "string2.h"
#include <internal/xyarray.h>
#include <internal/threadmap.h>
#include <perf/threadmap.h>
#include <sys/types.h>
#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <linux/build_bug.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/time64.h>
#include <linux/unaligned.h>
#include <linux/zalloc.h>

#ifdef HAVE_LIBNVME_SUPPORT
#include <libnvme.h>

/* Valid NVMe Endurance Group Identifiers start at 1 (0 is reserved). */
#define NVME_DEFAULT_ENDGID 1

/* Max window for sharing a log page snapshot across sibling events in one pass. */
#define NVME_LOG_CACHE_TTL_NS NSEC_PER_MSEC

#define NVME_SMART(size, field) \
	NVME_CONFIG(NVME_LOG_SMART, size, offsetof(struct nvme_smart_log, field))

#define NVME_ENDURANCE(size, field) \
	NVME_CONFIG(NVME_LOG_ENDURANCE, size, offsetof(struct nvme_endurance_group_log, field))

#define NVME_FDP(size, field) \
	NVME_CONFIG(NVME_LOG_FDP, size, offsetof(struct nvme_fdp_stats_log, field))

#define NVME_ERROR(size, field) \
	NVME_CONFIG(NVME_LOG_ERROR, size, offsetof(struct nvme_error_log_page, field))

#define NVME_ZNS(size, field) \
	NVME_CONFIG(NVME_LOG_ZNS, size, offsetof(struct nvme_zns_changed_zone_log, field))

struct nvme_event {
	const char *name;
	const char *desc;
	const char *scale_unit;
	uint64_t config;
};

static const struct nvme_event nvme_events[] = {
	{ "smart_data_units_read",
	  "Data units read (in 1000s of 512-byte units)",
	  "512000B", NVME_SMART(16, data_units_read) },
	{ "smart_data_units_written",
	  "Data units written (in 1000s of 512-byte units)",
	  "512000B", NVME_SMART(16, data_units_written) },
	{ "smart_host_read_commands", "Host read commands", NULL, NVME_SMART(16, host_reads) },
	{ "smart_host_write_commands", "Host write commands", NULL, NVME_SMART(16, host_writes) },
	{ "smart_ctrl_busy_time", "Controller busy time", "60s", NVME_SMART(16, ctrl_busy_time) },
	{ "smart_power_cycles", "Power cycles", NULL, NVME_SMART(16, power_cycles) },
	{ "smart_power_on_hours", "Power on hours", "1h", NVME_SMART(16, power_on_hours) },
	{ "smart_unsafe_shutdowns", "Unsafe shutdowns", NULL, NVME_SMART(16, unsafe_shutdowns) },
	{ "smart_media_errors", "Media errors", NULL, NVME_SMART(16, media_errors) },
	{ "smart_num_err_log_entries",
	  "Number of error log entries",
	  NULL, NVME_SMART(16, num_err_log_entries) },
	{ "smart_warning_temp_time",
	  "Warning temperature time",
	  "60s", NVME_SMART(4, warning_temp_time) },
	{ "smart_crit_comp_time",
	  "Critical composite temperature time",
	  "60s", NVME_SMART(4, critical_comp_time) },
	{ "smart_temperature", "Temperature", "1K", NVME_SMART(2, temperature) },

	{ "endurance_percent_used",
	  "Endurance group percentage used",
	  NULL, NVME_ENDURANCE(1, percent_used) },
	{ "endurance_data_units_read",
	  "Endurance group data units read (in 1000s of 512-byte units)",
	  "512000B", NVME_ENDURANCE(16, data_units_read) },
	{ "endurance_data_units_written",
	  "Endurance group data units written (in 1000s of 512-byte units)",
	  "512000B", NVME_ENDURANCE(16, data_units_written) },
	{ "endurance_media_units_written",
	  "Endurance group media units written (in 1000s of 512-byte units)",
	  "512000B", NVME_ENDURANCE(16, media_units_written) },
	{ "endurance_host_read_cmds",
	  "Endurance group host read commands",
	  NULL, NVME_ENDURANCE(16, host_read_cmds) },
	{ "endurance_host_write_cmds",
	  "Endurance group host write commands",
	  NULL, NVME_ENDURANCE(16, host_write_cmds) },
	{ "endurance_num_err_info_log_entries",
	  "Endurance group number of error information log entries",
	  NULL, NVME_ENDURANCE(16, num_err_info_log_entries) },

	{ "fdp_hbmw", "FDP host bytes with metadata written", "1B", NVME_FDP(16, hbmw) },
	{ "fdp_mbmw", "FDP media bytes with metadata written", "1B", NVME_FDP(16, mbmw) },
	{ "fdp_mbe", "FDP media bytes erased", "1B", NVME_FDP(16, mbe) },

	{ "error_count", "Error info log error count", NULL, NVME_ERROR(8, error_count) },

	{ "zns_nrzid", "ZNS changed zone nrzid", NULL, NVME_ZNS(2, nrzid) },
};

union nvme_log_buf {
	struct nvme_smart_log smart;
	struct nvme_endurance_group_log endurance;
	struct nvme_fdp_stats_log fdp;
	struct nvme_error_log_page error;
	struct nvme_zns_changed_zone_log zns;
};

struct nvme_pmu_log_cache {
	union nvme_log_buf buf;
	uint64_t ts_ns;
	uint64_t consumed_mask;
	bool valid;
};

struct nvme_pmu_count_state {
	uint64_t last_val;
	uint64_t accumulated;
	int disable_err;
	bool active;
	bool has_data;
};

struct nvme_pmu {
	struct perf_pmu pmu;
	char *dev_name;
	uint32_t zns_nsid;
	bool support_checked;
	bool log_supported[NVME_LOG_MAX];
	struct nvme_pmu_log_cache log_cache[NVME_LOG_MAX];
};

bool perf_pmu__is_nvme(const struct perf_pmu *pmu)
{
	return pmu && pmu->type >= PERF_PMU_TYPE_NVME_START &&
		pmu->type <= PERF_PMU_TYPE_NVME_END;
}

bool evsel__is_nvme(const struct evsel *evsel)
{
	return perf_pmu__is_nvme(evsel->pmu);
}

struct perf_pmu *nvme_pmu__new(struct list_head *pmus, const char *sysfs_name, const char *name)
{
	struct perf_pmu *existing;
	struct nvme_pmu *nvm;
	char buf[64];
	unsigned long idx = 0;
	__u32 type;

	if (!sysfs_name || !name)
		return NULL;

	/*
	 * Usually sysfs_name is something like "nvme0".
	 * Extract the controller index; if parsing fails, use 0.
	 */
	if (!strncmp(sysfs_name, "nvme", 4) && isdigit((unsigned char)sysfs_name[4]))
		idx = strtoul(sysfs_name + 4, NULL, 10);

	if (idx > PERF_PMU_TYPE_NVME_END - PERF_PMU_TYPE_NVME_START) {
		pr_err("Unable to encode NVMe type from %s in valid PMU type\n", sysfs_name);
		return NULL;
	}
	type = PERF_PMU_TYPE_NVME_START + idx;

	snprintf(buf, sizeof(buf), "nvme_%s", name);

	list_for_each_entry(existing, pmus, list) {
		if (!strcmp(existing->name, buf) || existing->type == type)
			return NULL;
	}

	nvm = zalloc(sizeof(*nvm));
	if (!nvm)
		return NULL;

	if (perf_pmu__init(&nvm->pmu, type, buf) != 0) {
		perf_pmu__delete(&nvm->pmu);
		return NULL;
	}

	nvm->dev_name = strdup(sysfs_name);
	if (!nvm->dev_name) {
		perf_pmu__delete(&nvm->pmu);
		return NULL;
	}
	nvm->pmu.alias_name = strdup(sysfs_name);
	if (!nvm->pmu.alias_name) {
		perf_pmu__delete(&nvm->pmu);
		return NULL;
	}
	nvm->pmu.cpus = perf_cpu_map__new_int(0);
	if (!nvm->pmu.cpus) {
		perf_pmu__delete(&nvm->pmu);
		return NULL;
	}
	nvm->pmu.is_uncore = true;

	list_add_tail(&nvm->pmu.list, pmus);
	return &nvm->pmu;
}

void nvme_pmu__exit(struct perf_pmu *pmu)
{
	struct nvme_pmu *nvm = container_of(pmu, struct nvme_pmu, pmu);

	zfree(&nvm->dev_name);
}

static bool nvme_pmu__probe_denied(int ret, int saved_errno)
{
	return ret < 0 && (saved_errno == EACCES || saved_errno == EPERM);
}

static bool nvme_pmu__probe_unsupported(int ret, int saved_errno)
{
	return ret > 0 ||
	       (ret < 0 && (saved_errno == ENOTTY || saved_errno == EOPNOTSUPP));
}

static void nvme_pmu__check_support(struct nvme_pmu *nvm)
{
	int fd, ret;
	char path[PATH_MAX];
	union nvme_log_buf log;

	if (nvm->support_checked)
		return;

	nvm->support_checked = true;

	/* Assume all supported if we can't test. */
	memset(nvm->log_supported, 1, sizeof(nvm->log_supported));

	snprintf(path, sizeof(path), "/dev/%s", nvm->dev_name);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;

	errno = 0;
	ret = nvme_get_log_smart(fd, NVME_NSID_ALL, true, &log.smart);
	if (nvme_pmu__probe_denied(ret, errno))
		goto out;
	if (nvme_pmu__probe_unsupported(ret, errno))
		nvm->log_supported[NVME_LOG_SMART] = false;

	errno = 0;
	ret = nvme_get_log_endurance_group(fd, NVME_DEFAULT_ENDGID, &log.endurance);
	if (nvme_pmu__probe_denied(ret, errno))
		goto out;
	if (nvme_pmu__probe_unsupported(ret, errno))
		nvm->log_supported[NVME_LOG_ENDURANCE] = false;

	errno = 0;
	ret = nvme_get_log_fdp_stats(fd, NVME_DEFAULT_ENDGID, 0, sizeof(log.fdp), &log.fdp);
	if (nvme_pmu__probe_denied(ret, errno))
		goto out;
	if (nvme_pmu__probe_unsupported(ret, errno))
		nvm->log_supported[NVME_LOG_FDP] = false;

	errno = 0;
	ret = nvme_get_log_error(fd, 1, true, &log.error);
	if (nvme_pmu__probe_denied(ret, errno))
		goto out;
	if (nvme_pmu__probe_unsupported(ret, errno))
		nvm->log_supported[NVME_LOG_ERROR] = false;

	if (!nvm->zns_nsid) {
		nvm->log_supported[NVME_LOG_ZNS] = false;
	} else {
		errno = 0;
		ret = nvme_get_log_zns_changed_zones(fd, nvm->zns_nsid, true, &log.zns);
		if (nvme_pmu__probe_denied(ret, errno))
			goto out;
		if (nvme_pmu__probe_unsupported(ret, errno))
			nvm->log_supported[NVME_LOG_ZNS] = false;
	}

out:
	close(fd);
}

int nvme_pmu__for_each_event(struct perf_pmu *pmu, void *state, pmu_event_callback cb)
{
	struct nvme_pmu *nvm = container_of(pmu, struct nvme_pmu, pmu);
	size_t i;

	nvme_pmu__check_support(nvm);
	for (i = 0; i < ARRAY_SIZE(nvme_events); i++) {
		const struct nvme_event *e = &nvme_events[i];
		unsigned int log_type = (e->config >> 24) & 0xFF;
		char encoding_buf[128];
		struct pmu_event_info info = {
			.pmu = pmu,
			.name = e->name,
			.alias = NULL,
			.scale_unit = e->scale_unit,
			.desc = e->desc,
			.long_desc = NULL,
			.encoding_desc = encoding_buf,
			.topic = "nvme",
			.pmu_name = pmu->name,
			.event_type_desc = "NVMe event",
			.deprecated = log_type >= NVME_LOG_MAX ||
				      !nvm->log_supported[log_type],
		};
		int ret;

		snprintf(encoding_buf, sizeof(encoding_buf),
			 "%s/config=0x%" PRIx64 "/", pmu->name, e->config);

		ret = cb(state, &info);
		if (ret)
			return ret;
	}
	return 0;
}

size_t nvme_pmu__num_events(struct perf_pmu *pmu __maybe_unused)
{
	return ARRAY_SIZE(nvme_events);
}

bool nvme_pmu__have_event(struct perf_pmu *pmu __maybe_unused, const char *name)
{
	size_t i;

	for (i = 0; i < ARRAY_SIZE(nvme_events); i++) {
		if (!strcasecmp(name, nvme_events[i].name))
			return true;
	}
	return false;
}

bool nvme_pmu__has_matching_event(const struct perf_pmu *pmu __maybe_unused, const char *glob)
{
	size_t i;

	if (!glob)
		return true;

	for (i = 0; i < ARRAY_SIZE(nvme_events); i++) {
		if (strglobmatch(nvme_events[i].name, glob))
			return true;
	}
	return false;
}

static bool nvme_pmu__valid_config(uint64_t config)
{
	unsigned int log_type = (config >> 24) & 0xFF;
	unsigned int size = (config >> 16) & 0xFF;
	unsigned int offset = config & 0xFFFF;
	size_t log_size;

	if (config >> 32)
		return false;

	if (size != 1 && size != 2 && size != 4 && size != 8 && size != 16)
		return false;

	switch (log_type) {
	case NVME_LOG_SMART:
		log_size = sizeof(struct nvme_smart_log);
		break;
	case NVME_LOG_ENDURANCE:
		log_size = sizeof(struct nvme_endurance_group_log);
		break;
	case NVME_LOG_FDP:
		log_size = sizeof(struct nvme_fdp_stats_log);
		break;
	case NVME_LOG_ERROR:
		log_size = sizeof(struct nvme_error_log_page);
		break;
	case NVME_LOG_ZNS:
		log_size = sizeof(struct nvme_zns_changed_zone_log);
		break;
	default:
		return false;
	}

	return offset + size <= log_size;
}

static const struct nvme_event *nvme_pmu__find_user_event(const struct parse_events_term *term)
{
	const char *event_name = NULL;

	if (term->type_term != PARSE_EVENTS__TERM_TYPE_USER)
		return NULL;

	if (term->type_val == PARSE_EVENTS__TERM_TYPE_NUM && term->no_value)
		event_name = term->config;
	else if (term->type_val == PARSE_EVENTS__TERM_TYPE_STR &&
		 term->config && !strcasecmp(term->config, "event"))
		event_name = term->val.str;

	if (!event_name)
		return NULL;

	for (size_t i = 0; i < ARRAY_SIZE(nvme_events); i++) {
		if (!strcasecmp(event_name, nvme_events[i].name))
			return &nvme_events[i];
	}
	return NULL;
}

static int nvme_pmu__find_config_index(uint64_t config)
{
	for (size_t i = 0; i < ARRAY_SIZE(nvme_events); i++) {
		if (nvme_events[i].config == config)
			return (int)i;
	}
	return -1;
}

static const struct nvme_event *nvme_pmu__find_config_event(uint64_t config)
{
	int idx = nvme_pmu__find_config_index(config);

	return idx >= 0 ? &nvme_events[idx] : NULL;
}

static int nvme_pmu__err_term(struct parse_events_error *err,
			      const struct parse_events_term *term)
{
	if (err) {
		char *err_str;
		int idx = term->err_term ?: term->err_val;

		if (term->config) {
			if (asprintf(&err_str,
				     "unexpected nvme event term (%s) %s",
				     parse_events__term_type_str(term->type_term),
				     term->config) < 0)
				err_str = strdup("unexpected nvme event term");
		} else {
			if (asprintf(&err_str,
				     "unexpected nvme event term (%s)",
				     parse_events__term_type_str(term->type_term)) < 0)
				err_str = strdup("unexpected nvme event term");
		}
		parse_events_error__handle(err, idx, err_str, NULL);
	}
	return -EINVAL;
}

static bool nvme_pmu__is_passthrough_term(const struct parse_events_term *term)
{
	return term->type_term == PARSE_EVENTS__TERM_TYPE_NAME ||
	       term->type_term == PARSE_EVENTS__TERM_TYPE_METRIC_ID ||
	       term->type_term == PARSE_EVENTS__TERM_TYPE_CPU;
}

int nvme_pmu__config_terms(const struct perf_pmu *pmu __maybe_unused,
			   struct perf_event_attr *attr,
			   struct parse_events_terms *terms,
			   struct parse_events_error *err)
{
	struct parse_events_term *term;
	bool have_event = false;

	list_for_each_entry(term, &terms->terms, list) {
		const struct nvme_event *e = nvme_pmu__find_user_event(term);

		if (e) {
			if (have_event)
				return nvme_pmu__err_term(err, term);
			attr->config = e->config;
			have_event = true;
			continue;
		}
		if (term->type_term == PARSE_EVENTS__TERM_TYPE_CONFIG &&
		    !term->no_value && nvme_pmu__valid_config(term->val.num)) {
			if (have_event)
				return nvme_pmu__err_term(err, term);
			attr->config = term->val.num;
			have_event = true;
			continue;
		}
		if (nvme_pmu__is_passthrough_term(term))
			continue;

		return nvme_pmu__err_term(err, term);
	}

	if (!have_event) {
		if (err)
			parse_events_error__handle(err, 0,
						   strdup("missing nvme event or config term"),
						   NULL);
		return -EINVAL;
	}
	return 0;
}

static int nvme_pmu__set_info_scale(const struct nvme_event *e, struct perf_pmu_info *info)
{
	char *unit = NULL;

	if (!e || !e->scale_unit)
		return 0;

	if (perf_pmu__convert_scale(e->scale_unit, &unit, &info->scale) < 0)
		return -ENOMEM;

	info->unit = unit;
	return 0;
}

int nvme_pmu__check_alias(struct parse_events_terms *terms, struct perf_pmu_info *info,
			  struct parse_events_error *err)
{
	struct parse_events_term *term;
	bool have_event = false;

	list_for_each_entry(term, &terms->terms, list) {
		const struct nvme_event *e = nvme_pmu__find_user_event(term);
		int ret;

		if (!e && term->type_term == PARSE_EVENTS__TERM_TYPE_CONFIG &&
		    !term->no_value && nvme_pmu__valid_config(term->val.num)) {
			if (have_event)
				return nvme_pmu__err_term(err, term);
			have_event = true;
			e = nvme_pmu__find_config_event(term->val.num);
			ret = nvme_pmu__set_info_scale(e, info);
			if (ret)
				return ret;
			continue;
		}
		if (e) {
			if (have_event)
				return nvme_pmu__err_term(err, term);
			have_event = true;
			ret = nvme_pmu__set_info_scale(e, info);
			if (ret)
				return ret;
			continue;
		}
		if (nvme_pmu__is_passthrough_term(term))
			continue;

		return nvme_pmu__err_term(err, term);
	}

	if (!have_event) {
		if (err)
			parse_events_error__handle(err, 0,
						   strdup("missing nvme event or config term"),
						   NULL);
		return -EINVAL;
	}
	return 0;
}

static uint32_t nvme_ctrl__find_zns_nsid(nvme_ctrl_t c)
{
	nvme_ns_t n;

	nvme_ctrl_for_each_ns(c, n) {
		if (nvme_ns_get_csi(n) == NVME_CSI_ZNS) {
			int nsid = nvme_ns_get_nsid(n);

			if (nsid > 0)
				return (uint32_t)nsid;
		}
	}
	return 0;
}

int perf_pmus__read_nvme_pmus(struct list_head *pmus)
{
	nvme_root_t r = nvme_scan(NULL);
	nvme_host_t h;
	nvme_subsystem_t s;
	nvme_ctrl_t c;

	if (!r)
		return 0;

	nvme_for_each_host(r, h) {
		nvme_for_each_subsystem(h, s) {
			nvme_subsystem_for_each_ctrl(s, c) {
				const char *ctrl_name = nvme_ctrl_get_name(c);
				struct perf_pmu *pmu;

				if (!ctrl_name)
					continue;
				pmu = nvme_pmu__new(pmus, ctrl_name, ctrl_name);
				if (pmu) {
					struct nvme_pmu *nvm =
						container_of(pmu, struct nvme_pmu, pmu);

					nvm->zns_nsid = nvme_ctrl__find_zns_nsid(c);
				}
			}
		}
	}
	nvme_free_tree(r);
	return 0;
}

static uint64_t nvme_pmu__now_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0;
	return (uint64_t)ts.tv_sec * NSEC_PER_SEC + (uint64_t)ts.tv_nsec;
}

static int nvme_pmu__extract_val(const union nvme_log_buf *log, uint64_t config, uint64_t *val)
{
	unsigned int size = (config >> 16) & 0xFF;
	unsigned int offset = config & 0xFFFF;
	const uint8_t *p = (const uint8_t *)log + offset;

	/*
	 * 16-byte NVMe log counters are 128-bit little-endian integers;
	 * reading the first 8 bytes extracts the lower 64 bits.
	 */
	if (size == 16 || size == 8)
		*val = get_unaligned_le64(p);
	else if (size == 4)
		*val = get_unaligned_le32(p);
	else if (size == 2)
		*val = get_unaligned_le16(p);
	else if (size == 1)
		*val = *p;
	else
		return -EINVAL;

	return 0;
}

static void nvme_pmu__invalidate_cache(struct nvme_pmu *nvm, uint64_t config)
{
	unsigned int log_type = (config >> 24) & 0xFF;

	if (nvm && log_type < NVME_LOG_MAX)
		nvm->log_cache[log_type].valid = false;
}

static int nvme_pmu__read_val(struct nvme_pmu *nvm, int fd, uint64_t config,
			      uint64_t *val, bool allow_cache)
{
	unsigned int log_type = (config >> 24) & 0xFF;
	int event_idx = nvme_pmu__find_config_index(config);
	bool can_cache;
	uint64_t now_ns = 0;
	union nvme_log_buf log;
	int ret;

	BUILD_BUG_ON(ARRAY_SIZE(nvme_events) > 64);

	if (!nvme_pmu__valid_config(config))
		return -EINVAL;

	can_cache = allow_cache && nvm && event_idx >= 0 && log_type < NVME_LOG_MAX;
	if (can_cache) {
		struct nvme_pmu_log_cache *cache = &nvm->log_cache[log_type];

		now_ns = nvme_pmu__now_ns();
		if (cache->valid &&
		    !(cache->consumed_mask & (1ULL << event_idx)) &&
		    now_ns >= cache->ts_ns &&
		    (now_ns - cache->ts_ns) < NVME_LOG_CACHE_TTL_NS) {
			cache->consumed_mask |= 1ULL << event_idx;
			return nvme_pmu__extract_val(&cache->buf, config, val);
		}
	}

	memset(&log, 0, sizeof(log));
	errno = 0;

	switch (log_type) {
	case NVME_LOG_SMART:
		ret = nvme_get_log_smart(fd, NVME_NSID_ALL, true, &log.smart);
		break;
	case NVME_LOG_ENDURANCE:
		ret = nvme_get_log_endurance_group(fd, NVME_DEFAULT_ENDGID, &log.endurance);
		break;
	case NVME_LOG_FDP:
		ret = nvme_get_log_fdp_stats(fd, NVME_DEFAULT_ENDGID, 0,
					     sizeof(log.fdp), &log.fdp);
		break;
	case NVME_LOG_ERROR:
		ret = nvme_get_log_error(fd, 1, true, &log.error);
		break;
	case NVME_LOG_ZNS:
		if (!nvm || !nvm->zns_nsid)
			return -EOPNOTSUPP;
		ret = nvme_get_log_zns_changed_zones(fd, nvm->zns_nsid, true, &log.zns);
		break;
	default:
		return -EINVAL;
	}

	if (ret < 0)
		return -errno ?: -EIO;
	if (ret > 0)
		return -EOPNOTSUPP;

	if (can_cache) {
		struct nvme_pmu_log_cache *cache = &nvm->log_cache[log_type];

		cache->buf = log;
		cache->ts_ns = nvme_pmu__now_ns();
		cache->consumed_mask = 1ULL << event_idx;
		cache->valid = true;
	}

	return nvme_pmu__extract_val(&log, config, val);
}

static bool nvme_pmu__is_gauge(uint64_t config)
{
	if (config == NVME_SMART(2, temperature) ||
	    config == NVME_ENDURANCE(1, percent_used) ||
	    config == NVME_ZNS(2, nrzid))
		return true;
	return false;
}

#define FD(e, x, y) (*(int *)xyarray__entry(e->core.fd, x, y))

int evsel__nvme_pmu_open(struct evsel *evsel,
			 struct perf_thread_map *threads,
			 int start_cpu_map_idx, int end_cpu_map_idx)
{
	struct nvme_pmu *nvm = container_of(evsel->pmu, struct nvme_pmu, pmu);
	enum rlimit_action set_rlimit = NO_CHANGE;
	bool start_disabled;
	int idx = start_cpu_map_idx, thread = 0, nthreads, err = 0;
	int max_cpus, max_threads;
	char path[PATH_MAX];

	if (evsel->core.attr.sample_period || !evsel->core.fd) {
		errno = EINVAL;
		return -EINVAL;
	}

	if (!evsel__is_group_leader(evsel) && !evsel__leader(evsel)->supported) {
		pr_debug("broken group leader for %s\n", evsel->name);
		errno = EINVAL;
		return -EINVAL;
	}

	snprintf(path, sizeof(path), "/dev/%s", nvm->dev_name);

	nthreads = perf_thread_map__nr(threads);
	max_cpus = max(xyarray__max_x(evsel->core.fd), end_cpu_map_idx);
	max_threads = max(xyarray__max_y(evsel->core.fd), nthreads);

	if (evsel->nvme.state &&
	    (xyarray__max_x(evsel->nvme.state) < max_cpus ||
	     xyarray__max_y(evsel->nvme.state) < max_threads)) {
		xyarray__delete(evsel->nvme.state);
		evsel->nvme.state = NULL;
	}

	if (!evsel->nvme.state) {
		evsel->nvme.state = xyarray__new(max_cpus, max_threads,
						 sizeof(struct nvme_pmu_count_state));
		if (!evsel->nvme.state) {
			errno = ENOMEM;
			return -ENOMEM;
		}
	}

	nvme_pmu__invalidate_cache(nvm, evsel->core.attr.config);
	start_disabled = evsel->core.attr.disabled ||
			 evsel__leader(evsel)->core.attr.disabled;

	for (idx = start_cpu_map_idx; idx < end_cpu_map_idx; idx++) {
		for (thread = 0; thread < nthreads; thread++) {
			struct nvme_pmu_count_state *state;
			uint64_t initial_val = 0;
			int fd;

retry_open:
			fd = open(path, O_RDONLY | O_CLOEXEC);
			if (fd < 0 && errno == EMFILE &&
			    rlimit__increase_nofile(&set_rlimit))
				goto retry_open;

			FD(evsel, idx, thread) = fd;
			if (fd < 0) {
				err = -errno ?: -EIO;
				goto out_close;
			}
			err = nvme_pmu__read_val(nvm, fd, evsel->core.attr.config,
						 &initial_val, /*allow_cache=*/false);
			if (err) {
				close(fd);
				FD(evsel, idx, thread) = -1;
				goto out_close;
			}
			state = xyarray__entry(evsel->nvme.state, idx, thread);
			state->accumulated = 0;
			state->last_val = initial_val;
			state->disable_err = 0;
			state->active = !start_disabled;
			state->has_data = !start_disabled;
		}
	}
	evsel->disabled = start_disabled;
	return 0;
out_close:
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

int evsel__nvme_pmu_enable_cpu(struct evsel *evsel, int cpu_map_idx)
{
	struct nvme_pmu *nvm = container_of(evsel->pmu, struct nvme_pmu, pmu);
	int thread, nthreads;

	if (!evsel->nvme.state || !evsel->core.fd)
		return 0;

	if (cpu_map_idx < 0 ||
	    cpu_map_idx >= xyarray__max_x(evsel->nvme.state) ||
	    cpu_map_idx >= xyarray__max_x(evsel->core.fd))
		return 0;

	nvme_pmu__invalidate_cache(nvm, evsel->core.attr.config);
	nthreads = min(xyarray__max_y(evsel->nvme.state), xyarray__max_y(evsel->core.fd));

	for (thread = 0; thread < nthreads; thread++) {
		struct nvme_pmu_count_state *state =
			xyarray__entry(evsel->nvme.state, cpu_map_idx, thread);
		int fd;

		if (state->active)
			continue;

		fd = FD(evsel, cpu_map_idx, thread);
		if (fd < 0)
			continue;

		if (!nvme_pmu__is_gauge(evsel->core.attr.config)) {
			uint64_t val = 0;
			int err = nvme_pmu__read_val(nvm, fd, evsel->core.attr.config,
						     &val, /*allow_cache=*/false);

			if (err) {
				errno = -err;
				return err;
			}
			state->last_val = val;
		}
		state->disable_err = 0;
		state->active = true;
		state->has_data = true;
	}
	return 0;
}

int evsel__nvme_pmu_enable(struct evsel *evsel)
{
	int idx, max_cpus, err = 0;

	if (!evsel->nvme.state || !evsel->core.fd)
		return 0;

	max_cpus = min(xyarray__max_x(evsel->nvme.state), xyarray__max_x(evsel->core.fd));
	for (idx = 0; idx < max_cpus; idx++) {
		err = evsel__nvme_pmu_enable_cpu(evsel, idx);
		if (err)
			break;
	}
	return err;
}

int evsel__nvme_pmu_disable_cpu(struct evsel *evsel, int cpu_map_idx)
{
	struct nvme_pmu *nvm = container_of(evsel->pmu, struct nvme_pmu, pmu);
	int thread, nthreads, first_err = 0;

	if (!evsel->nvme.state || !evsel->core.fd)
		return 0;

	if (cpu_map_idx < 0 ||
	    cpu_map_idx >= xyarray__max_x(evsel->nvme.state) ||
	    cpu_map_idx >= xyarray__max_x(evsel->core.fd))
		return 0;

	nvme_pmu__invalidate_cache(nvm, evsel->core.attr.config);
	nthreads = min(xyarray__max_y(evsel->nvme.state), xyarray__max_y(evsel->core.fd));

	for (thread = 0; thread < nthreads; thread++) {
		struct nvme_pmu_count_state *state =
			xyarray__entry(evsel->nvme.state, cpu_map_idx, thread);
		int fd;

		if (!state->active)
			continue;

		fd = FD(evsel, cpu_map_idx, thread);
		if (fd >= 0) {
			uint64_t val = 0;
			int err = nvme_pmu__read_val(nvm, fd, evsel->core.attr.config,
						     &val, /*allow_cache=*/false);

			if (err) {
				state->disable_err = err;
				if (!first_err)
					first_err = err;
			} else {
				if (nvme_pmu__is_gauge(evsel->core.attr.config))
					state->accumulated = val;
				else
					state->accumulated += val >= state->last_val
						? val - state->last_val : val;
				state->last_val = val;
				state->disable_err = 0;
				state->has_data = true;
			}
		}
		state->active = false;
	}
	if (first_err) {
		errno = -first_err;
		return first_err;
	}
	return 0;
}

int evsel__nvme_pmu_disable(struct evsel *evsel)
{
	int idx, max_cpus, first_err = 0;

	if (!evsel->nvme.state || !evsel->core.fd)
		return 0;

	max_cpus = min(xyarray__max_x(evsel->nvme.state), xyarray__max_x(evsel->core.fd));
	for (idx = 0; idx < max_cpus; idx++) {
		int err = evsel__nvme_pmu_disable_cpu(evsel, idx);

		if (err && !first_err)
			first_err = err;
	}
	if (first_err)
		errno = -first_err;
	return first_err;
}

int evsel__nvme_pmu_read(struct evsel *evsel, int cpu_map_idx, int thread)
{
	struct nvme_pmu *nvm = container_of(evsel->pmu, struct nvme_pmu, pmu);
	struct perf_counts_values *count, *old_count = NULL;
	struct nvme_pmu_count_state *state;
	uint64_t val = 0;
	int fd, err;

	if (evsel->prev_raw_counts)
		old_count = perf_counts(evsel->prev_raw_counts, cpu_map_idx, thread);

	count = perf_counts(evsel->counts, cpu_map_idx, thread);
	if (!evsel->core.fd || !evsel->nvme.state ||
	    cpu_map_idx < 0 || thread < 0 ||
	    cpu_map_idx >= xyarray__max_x(evsel->core.fd) ||
	    thread >= xyarray__max_y(evsel->core.fd) ||
	    cpu_map_idx >= xyarray__max_x(evsel->nvme.state) ||
	    thread >= xyarray__max_y(evsel->nvme.state)) {
		count->lost = (old_count ? old_count->lost : count->lost) + 1;
		errno = EINVAL;
		return -EINVAL;
	}

	fd = FD(evsel, cpu_map_idx, thread);
	if (fd < 0) {
		count->lost = (old_count ? old_count->lost : count->lost) + 1;
		errno = EINVAL;
		return -EINVAL;
	}

	state = xyarray__entry(evsel->nvme.state, cpu_map_idx, thread);
	if (state->disable_err) {
		err = state->disable_err;
		count->lost = (old_count ? old_count->lost : count->lost) + 1;
		errno = -err;
		return err;
	}
	if (!state->active && !state->has_data) {
		count->val = old_count ? old_count->val : 0;
		count->run = old_count ? old_count->run : 0;
		count->ena = old_count ? old_count->ena : 0;
		count->lost = old_count ? old_count->lost : 0;
		return 0;
	}

	if (nvme_pmu__is_gauge(evsel->core.attr.config)) {
		if (state->active) {
			err = nvme_pmu__read_val(nvm, fd, evsel->core.attr.config,
						 &val, /*allow_cache=*/true);
			if (err) {
				count->lost = (old_count ? old_count->lost : count->lost) + 1;
				errno = -err;
				return err;
			}
			state->accumulated = val;
			state->last_val = val;
			state->has_data = true;
		} else {
			val = state->accumulated;
		}
		count->val = old_count ? old_count->val + val : val;
	} else {
		if (state->active) {
			err = nvme_pmu__read_val(nvm, fd, evsel->core.attr.config,
						 &val, /*allow_cache=*/true);
			if (err) {
				count->lost = (old_count ? old_count->lost : count->lost) + 1;
				errno = -err;
				return err;
			}
			state->accumulated += val >= state->last_val
				? val - state->last_val : val;
			state->last_val = val;
			state->has_data = true;
		}
		count->val = state->accumulated;
	}

	if (old_count) {
		count->run = old_count->run + 1;
		count->ena = old_count->ena + 1;
		count->lost = old_count->lost;
	} else {
		count->run++;
		count->ena++;
		count->lost = 0;
	}
	return 0;
}

#endif
