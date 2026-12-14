// SPDX-License-Identifier: (LGPL-2.1 OR BSD-2-Clause)
#include "counts.h"
#include "debug.h"
#include "evsel.h"
#include "nvme_pmu.h"
#include "pmu.h"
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
#include <unistd.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <linux/zalloc.h>

#ifdef HAVE_LIBNVME_SUPPORT
#include <libnvme.h>

/* Valid NVMe Endurance Group Identifiers start at 1 (0 is reserved). */
#define NVME_DEFAULT_ENDGID 1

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
	  "Endurance group data units read (in billions of bytes)",
	  "1000000000B", NVME_ENDURANCE(16, data_units_read) },
	{ "endurance_data_units_written",
	  "Endurance group data units written (in billions of bytes)",
	  "1000000000B", NVME_ENDURANCE(16, data_units_written) },
	{ "endurance_media_units_written",
	  "Endurance group media units written (in billions of bytes)",
	  "1000000000B", NVME_ENDURANCE(16, media_units_written) },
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

struct nvme_pmu {
	struct perf_pmu pmu;
	char *dev_name;
	bool support_checked;
	bool log_supported[256];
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

	list_add_tail(&nvm->pmu.list, pmus);
	return &nvm->pmu;
}

void nvme_pmu__exit(struct perf_pmu *pmu)
{
	struct nvme_pmu *nvm = container_of(pmu, struct nvme_pmu, pmu);

	zfree(&nvm->dev_name);
}

static void nvme_pmu__check_support(struct nvme_pmu *nvm)
{
	int fd;
	char path[PATH_MAX];
	struct nvme_smart_log smart_log;
	struct nvme_endurance_group_log endurance_log;
	struct nvme_fdp_stats_log fdp_log;
	struct nvme_error_log_page error_log;
	struct nvme_zns_changed_zone_log zns_log;

	if (nvm->support_checked)
		return;

	nvm->support_checked = true;

	/* Assume all supported if we can't test. */
	memset(nvm->log_supported, 1, sizeof(nvm->log_supported));

	snprintf(path, sizeof(path), "/dev/%s", nvm->dev_name);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;

	if (nvme_get_log_smart(fd, NVME_NSID_ALL, true, &smart_log) != 0)
		nvm->log_supported[NVME_LOG_SMART] = false;

	if (nvme_get_log_endurance_group(fd, NVME_DEFAULT_ENDGID, &endurance_log) != 0)
		nvm->log_supported[NVME_LOG_ENDURANCE] = false;

	if (nvme_get_log_fdp_stats(fd, NVME_DEFAULT_ENDGID, 0, sizeof(fdp_log), &fdp_log) != 0)
		nvm->log_supported[NVME_LOG_FDP] = false;

	if (nvme_get_log_error(fd, 1, true, &error_log) != 0)
		nvm->log_supported[NVME_LOG_ERROR] = false;

	if (nvme_get_log_zns_changed_zones(fd, NVME_NSID_ALL, true, &zns_log) != 0)
		nvm->log_supported[NVME_LOG_ZNS] = false;

	close(fd);
}

int nvme_pmu__for_each_event(struct perf_pmu *pmu, void *state, pmu_event_callback cb)
{
	struct nvme_pmu *nvm = container_of(pmu, struct nvme_pmu, pmu);
	size_t i;

	nvme_pmu__check_support(nvm);
	for (i = 0; i < ARRAY_SIZE(nvme_events); i++) {
		const struct nvme_event *e = &nvme_events[i];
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
			.deprecated = !nvm->log_supported[(e->config >> 24) & 0xFF],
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

static const struct nvme_event *nvme_pmu__find_config_event(uint64_t config)
{
	for (size_t i = 0; i < ARRAY_SIZE(nvme_events); i++) {
		if (nvme_events[i].config == config)
			return &nvme_events[i];
	}
	return NULL;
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

				if (ctrl_name)
					nvme_pmu__new(pmus, ctrl_name, ctrl_name);
			}
		}
	}
	nvme_free_tree(r);
	return 0;
}

static int nvme_pmu__read_val(int fd, uint64_t config, uint64_t *val)
{
	unsigned int log_type = (config >> 24) & 0xFF;
	unsigned int size = (config >> 16) & 0xFF;
	unsigned int offset = config & 0xFFFF;
	union {
		struct nvme_smart_log smart;
		struct nvme_endurance_group_log endurance;
		struct nvme_fdp_stats_log fdp;
		struct nvme_error_log_page error;
		struct nvme_zns_changed_zone_log zns;
	} log;
	const uint8_t *p;
	int ret;

	if (!nvme_pmu__valid_config(config))
		return -EINVAL;

	memset(&log, 0, sizeof(log));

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
		ret = nvme_get_log_zns_changed_zones(fd, NVME_NSID_ALL, true, &log.zns);
		break;
	default:
		return -EINVAL;
	}

	if (ret < 0)
		return -errno ?: -EIO;
	if (ret > 0)
		return -EOPNOTSUPP;

	/*
	 * 16-byte NVMe log counters are 128-bit little-endian integers;
	 * reading the first 8 bytes extracts the lower 64 bits.
	 */
	p = (const uint8_t *)&log + offset;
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
	int idx = start_cpu_map_idx, thread = 0, nthreads, err = 0;
	int max_cpus, max_threads;
	char path[PATH_MAX];

	if (evsel->core.attr.sample_period || !evsel->core.fd) {
		errno = EINVAL;
		return -EINVAL;
	}

	snprintf(path, sizeof(path), "/dev/%s", nvm->dev_name);

	nthreads = perf_thread_map__nr(threads);
	max_cpus = max(xyarray__max_x(evsel->core.fd), end_cpu_map_idx);
	max_threads = max(xyarray__max_y(evsel->core.fd), nthreads);

	if (evsel->nvme.initial_values &&
	    (xyarray__max_x(evsel->nvme.initial_values) < max_cpus ||
	     xyarray__max_y(evsel->nvme.initial_values) < max_threads)) {
		xyarray__delete(evsel->nvme.initial_values);
		evsel->nvme.initial_values = NULL;
	}

	if (!evsel->nvme.initial_values) {
		evsel->nvme.initial_values = xyarray__new(max_cpus, max_threads,
							  sizeof(uint64_t));
		if (!evsel->nvme.initial_values) {
			errno = ENOMEM;
			return -ENOMEM;
		}
	}

	for (idx = start_cpu_map_idx; idx < end_cpu_map_idx; idx++) {
		for (thread = 0; thread < nthreads; thread++) {
			uint64_t *initial_val;
			int fd = open(path, O_RDONLY | O_CLOEXEC);

			FD(evsel, idx, thread) = fd;
			if (fd < 0) {
				err = -errno ?: -EIO;
				goto out_close;
			}
			initial_val = xyarray__entry(evsel->nvme.initial_values, idx, thread);
			err = nvme_pmu__read_val(fd, evsel->core.attr.config, initial_val);
			if (err) {
				close(fd);
				FD(evsel, idx, thread) = -1;
				goto out_close;
			}
		}
	}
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

int evsel__nvme_pmu_read(struct evsel *evsel, int cpu_map_idx, int thread)
{
	int fd, err;
	struct perf_counts_values *count, *old_count = NULL;
	uint64_t val = 0, base = 0, delta;
	uint64_t *initial_val;

	if (evsel->prev_raw_counts)
		old_count = perf_counts(evsel->prev_raw_counts, cpu_map_idx, thread);

	count = perf_counts(evsel->counts, cpu_map_idx, thread);
	fd = FD(evsel, cpu_map_idx, thread);
	if (fd < 0) {
		count->lost = (old_count ? old_count->lost : count->lost) + 1;
		return -EINVAL;
	}

	err = nvme_pmu__read_val(fd, evsel->core.attr.config, &val);
	if (err) {
		count->lost = (old_count ? old_count->lost : count->lost) + 1;
		return err;
	}

	if (evsel->nvme.initial_values) {
		initial_val = xyarray__entry(evsel->nvme.initial_values, cpu_map_idx, thread);
		if (initial_val)
			base = *initial_val;
	}
	delta = val >= base ? val - base : val;

	if (old_count) {
		if (nvme_pmu__is_gauge(evsel->core.attr.config))
			count->val = old_count->val + val;
		else
			count->val = delta;
		count->run = old_count->run + 1;
		count->ena = old_count->ena + 1;
		count->lost = old_count->lost;
	} else {
		if (nvme_pmu__is_gauge(evsel->core.attr.config))
			count->val = val;
		else
			count->val = delta;
		count->run++;
		count->ena++;
		count->lost = 0;
	}
	return 0;
}

#endif
