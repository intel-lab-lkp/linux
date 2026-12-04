// SPDX-License-Identifier: GPL-2.0
#include "builtin.h"
#include "config.h"
#include "evlist.h"
#include "evsel.h"
#include "metricgroup.h"
#include "parse-events.h"
#include "pmu.h"
#include "pmus.h"
#include "pmu-events/pmu-events.h"
#include "tests.h"
#include "debug.h"
#include "fncache.h"
#include <api/fs/fs.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>

/* Cleanup test PMU directory. */
static int test_pmu_put(const char *dir, struct perf_pmu *pmu)
{
	char buf[PATH_MAX + 20];
	int ret;

	if (scnprintf(buf, sizeof(buf), "rm -fr %s", dir) < 0) {
		pr_err("Failure to set up buffer for \"%s\"\n", dir);
		return -EINVAL;
	}
	ret = system(buf);
	if (ret)
		pr_err("Failure to \"%s\"\n", buf);

	list_del(&pmu->list);
	perf_pmu__delete(pmu);
	return ret;
}

/*
 * Prepare test PMU directory data, normally exported by kernel at
 * /sys/bus/event_source/devices/<pmu>/. Give as input a buffer to hold the file
 * path, the result is PMU loaded using that directory.
 */
static struct perf_pmu *test_pmu_get(char *dir, size_t sz)
{
	/* Simulated format definitions. */
	const struct test_format {
		const char *name;
		const char *value;
	} test_formats[] = {
		{ "krava01", "config:0-1,62-63\n", },
		{ "krava02", "config:10-17\n", },
		{ "krava03", "config:5\n", },
		{ "krava11", "config1:0,2,4,6,8,20-28\n", },
		{ "krava12", "config1:63\n", },
		{ "krava13", "config1:45-47\n", },
		{ "krava21", "config2:0-3,10-13,20-23,30-33,40-43,50-53,60-63\n", },
		{ "krava22", "config2:8,18,48,58\n", },
		{ "krava23", "config2:28-29,38\n", },
	};
	const char *test_event = "krava01=15,krava02=170,krava03=1,krava11=27,krava12=1,"
		"krava13=2,krava21=119,krava22=11,krava23=2\n";

	char name[PATH_MAX];
	int dirfd, file;
	struct perf_pmu *pmu = NULL;
	ssize_t len;

	/* Create equivalent of sysfs mount point. */
	scnprintf(dir, sz, "/tmp/perf-pmu-test-XXXXXX");
	if (!mkdtemp(dir)) {
		pr_err("mkdtemp failed\n");
		dir[0] = '\0';
		return NULL;
	}
	dirfd = open(dir, O_DIRECTORY);
	if (dirfd < 0) {
		pr_err("Failed to open test directory \"%s\"\n", dir);
		goto err_out;
	}

	/* Create the test PMU directory and give it a perf_event_attr type number. */
	if (mkdirat(dirfd, "perf-pmu-test", 0755) < 0) {
		pr_err("Failed to mkdir PMU directory\n");
		goto err_out;
	}
	file = openat(dirfd, "perf-pmu-test/type", O_WRONLY | O_CREAT, 0600);
	if (!file) {
		pr_err("Failed to open for writing file \"type\"\n");
		goto err_out;
	}
	len = strlen("9999");
	if (write(file, "9999\n", len) < len) {
		close(file);
		pr_err("Failed to write to 'type' file\n");
		goto err_out;
	}
	close(file);

	/* Create format directory and files. */
	if (mkdirat(dirfd, "perf-pmu-test/format", 0755) < 0) {
		pr_err("Failed to mkdir PMU format directory\n)");
		goto err_out;
	}
	for (size_t i = 0; i < ARRAY_SIZE(test_formats); i++) {
		const struct test_format *format = &test_formats[i];

		if (scnprintf(name, PATH_MAX, "perf-pmu-test/format/%s", format->name) < 0) {
			pr_err("Failure to set up path for \"%s\"\n", format->name);
			goto err_out;
		}
		file = openat(dirfd, name, O_WRONLY | O_CREAT, 0600);
		if (!file) {
			pr_err("Failed to open for writing file \"%s\"\n", name);
			goto err_out;
		}

		if (write(file, format->value, strlen(format->value)) < 0) {
			pr_err("Failed to write to file \"%s\"\n", name);
			close(file);
			goto err_out;
		}
		close(file);
	}

	/* Create test event. */
	if (mkdirat(dirfd, "perf-pmu-test/events", 0755) < 0) {
		pr_err("Failed to mkdir PMU events directory\n");
		goto err_out;
	}
	file = openat(dirfd, "perf-pmu-test/events/test-event", O_WRONLY | O_CREAT, 0600);
	if (!file) {
		pr_err("Failed to open for writing file \"type\"\n");
		goto err_out;
	}
	len = strlen(test_event);
	if (write(file, test_event, len) < len) {
		close(file);
		pr_err("Failed to write to 'test-event' file\n");
		goto err_out;
	}
	close(file);

	/* Make the PMU reading the files created above. */
	pmu = perf_pmus__add_test_pmu(dirfd, "perf-pmu-test");
	if (!pmu)
		pr_err("Test PMU creation failed\n");

err_out:
	if (!pmu)
		test_pmu_put(dir, pmu);
	if (dirfd >= 0)
		close(dirfd);
	return pmu;
}

static int test__pmu_format(struct test_suite *test __maybe_unused, int subtest __maybe_unused)
{
	char dir[PATH_MAX];
	struct perf_event_attr attr;
	struct parse_events_terms terms;
	int ret = TEST_FAIL;
	struct perf_pmu *pmu = test_pmu_get(dir, sizeof(dir));

	if (!pmu)
		return TEST_FAIL;

	parse_events_terms__init(&terms);
	if (parse_events_terms(&terms,
				"krava01=15,krava02=170,krava03=1,krava11=27,krava12=1,"
				"krava13=2,krava21=119,krava22=11,krava23=2")) {
		pr_err("Term parsing failed\n");
		goto err_out;
	}

	memset(&attr, 0, sizeof(attr));
	ret = perf_pmu__config_terms(pmu, &attr, &terms, /*zero=*/false,
				     /*apply_hardcoded=*/false, /*err=*/NULL);
	if (ret) {
		pr_err("perf_pmu__config_terms failed");
		goto err_out;
	}

	if (attr.config  != 0xc00000000002a823) {
		pr_err("Unexpected config value %llx\n", attr.config);
		goto err_out;
	}
	if (attr.config1 != 0x8000400000000145) {
		pr_err("Unexpected config1 value %llx\n", attr.config1);
		goto err_out;
	}
	if (attr.config2 != 0x0400000020041d07) {
		pr_err("Unexpected config2 value %llx\n", attr.config2);
	}

	ret = TEST_OK;
err_out:
	parse_events_terms__exit(&terms);
	test_pmu_put(dir, pmu);
	return ret;
}

static int test__pmu_config_helpers(struct test_suite *test __maybe_unused,
				    int subtest __maybe_unused)
{
	const char *event = "perf-pmu-test/config=15,config1=4,krava02=170,"
			    "krava03=1,krava11=27,krava12=1/";
	struct parse_events_error err;
	struct evlist *evlist;
	struct perf_pmu *pmu;
	struct evsel *evsel;
	int ret = TEST_FAIL;
	char dir[PATH_MAX];
	u64 val;

	pmu = test_pmu_get(dir, sizeof(dir));
	if (!pmu)
		return TEST_FAIL;

	evlist = evlist__new();
	if (evlist == NULL) {
		pr_err("Failed allocation");
		goto err_out;
	}

	parse_events_error__init(&err);
	ret = parse_events(evlist, event, &err);
	if (ret) {
		pr_debug("failed to parse event '%s', err %d\n", event, ret);
		parse_events_error__print(&err, event);
		if (parse_events_error__contains(&err, "can't access trace events"))
			ret = TEST_SKIP;
		goto err_out_errlist;
	}
	evsel = evlist__first(evlist);

	/* Test evsel__config_exists() */
	TEST_ASSERT_EQUAL("krava01 should exist",
			  evsel__config_exists(evsel, "krava01"), true);
	TEST_ASSERT_EQUAL("krava99 should not exist",
			  evsel__config_exists(evsel, "krava99"), false);

	/*
	 * Set via config=15, krava01 bits 0-1
	 * Set via config1=4, krava11 bit 1
	 * Set values: krava02=170, krava03=1, krava11=27, krava12=1
	 *
	 * Test that already set values aren't overwritten.
	 */
	evsel__set_config_if_unset(evsel, "krava01", 16);
	evsel__get_config_val(evsel, "krava01", &val);
	TEST_ASSERT_EQUAL("krava01 overwritten", (int) val, (15 & 0b11));

	evsel__set_config_if_unset(evsel, "krava11", 45);
	evsel__get_config_val(evsel, "krava11", &val);
	TEST_ASSERT_EQUAL("krava11 overwritten", (int) val, (27 | (4 << 1)));

	evsel__set_config_if_unset(evsel, "krava02", 32);
	evsel__get_config_val(evsel, "krava02", &val);
	TEST_ASSERT_EQUAL("krava02 overwritten", (int) val, 170);

	evsel__set_config_if_unset(evsel, "krava03", 0);
	evsel__get_config_val(evsel, "krava03", &val);
	TEST_ASSERT_EQUAL("krava03 overwritten", (int) val, 1);

	/*
	 * krava13 doesn't have any bits set by either krava13= or config1=
	 * but setting _any_ raw value for config1 implies that krava13
	 * shouldn't be overwritten. So it's value should remain as 0.
	 */
	evsel__set_config_if_unset(evsel, "krava13", 5);
	evsel__get_config_val(evsel, "krava13", &val);
	TEST_ASSERT_EQUAL("krava13 overwritten", (int) val, 0);

	/*
	 * Unset values: krava21, krava22, krava23
	 *
	 * Test that unset values are overwritten.
	 */
	evsel__set_config_if_unset(evsel, "krava21", 13905);
	evsel__get_config_val(evsel, "krava21", &val);
	TEST_ASSERT_EQUAL("krava21 not overwritten", (int) val, 13905);

	evsel__set_config_if_unset(evsel, "krava22", 11);
	evsel__get_config_val(evsel, "krava22", &val);
	TEST_ASSERT_EQUAL("krava22 not overwritten", (int) val, 11);

	evsel__set_config_if_unset(evsel, "krava23", 0);
	evsel__get_config_val(evsel, "krava23", &val);
	TEST_ASSERT_EQUAL("krava23 not overwritten", (int) val, 0);
	ret = TEST_OK;
err_out_errlist:
	parse_events_error__exit(&err);
err_out:
	evlist__put(evlist);
	test_pmu_put(dir, pmu);
	return ret;
}

static int test__pmu_events(struct test_suite *test __maybe_unused, int subtest __maybe_unused)
{
	char dir[PATH_MAX];
	struct parse_events_error err;
	struct evlist *evlist;
	struct evsel *evsel;
	struct perf_event_attr *attr;
	int ret = TEST_FAIL;
	struct perf_pmu *pmu = test_pmu_get(dir, sizeof(dir));
	const char *event = "perf-pmu-test/test-event/";


	if (!pmu)
		return TEST_FAIL;

	evlist = evlist__new();
	if (evlist == NULL) {
		pr_err("Failed allocation");
		goto err_out;
	}
	parse_events_error__init(&err);
	ret = parse_events(evlist, event, &err);
	if (ret) {
		pr_debug("failed to parse event '%s', err %d\n", event, ret);
		parse_events_error__print(&err, event);
		if (parse_events_error__contains(&err, "can't access trace events"))
			ret = TEST_SKIP;
		goto err_out;
	}
	evsel = evlist__first(evlist);
	attr = &evsel->core.attr;
	if (attr->config  != 0xc00000000002a823) {
		pr_err("Unexpected config value %llx\n", attr->config);
		goto err_out;
	}
	if (attr->config1 != 0x8000400000000145) {
		pr_err("Unexpected config1 value %llx\n", attr->config1);
		goto err_out;
	}
	if (attr->config2 != 0x0400000020041d07) {
		pr_err("Unexpected config2 value %llx\n", attr->config2);
		goto err_out;
	}

	ret = TEST_OK;
err_out:
	parse_events_error__exit(&err);
	evlist__put(evlist);
	test_pmu_put(dir, pmu);
	return ret;
}

static bool permitted_event_name(const char *name)
{
	bool has_lower = false, has_upper = false;
	__u64 config;

	for (size_t i = 0; i < strlen(name); i++) {
		char c = name[i];

		if (islower(c)) {
			if (has_upper)
				goto check_legacy;
			has_lower = true;
			continue;
		}
		if (isupper(c)) {
			if (has_lower)
				goto check_legacy;
			has_upper = true;
			continue;
		}
		if (!isdigit(c) && c != '.' && c != '_' && c != '-')
			goto check_legacy;
	}
	return true;
check_legacy:
	/*
	 * If the event name matches a legacy cache name the legacy encoding
	 * will still be used. This isn't quite WAI as sysfs events should take
	 * priority, but this case happens on PowerPC and matches the behavior
	 * in older perf tools where legacy events were the priority. Be
	 * permissive and assume later PMU drivers will use all lower or upper
	 * case names.
	 */
	if (parse_events__decode_legacy_cache(name, /*extended_pmu_type=*/0, &config) == 0) {
		pr_warning("sysfs event '%s' should be all lower/upper case, it will be matched using legacy encoding.",
			   name);
		return true;
	}
	return false;
}

static int test__pmu_event_names(struct test_suite *test __maybe_unused,
				 int subtest __maybe_unused)
{
	char path[PATH_MAX];
	DIR *pmu_dir, *event_dir;
	struct dirent *pmu_dent, *event_dent;
	const char *sysfs = sysfs__mountpoint();
	int ret = TEST_OK;

	if (!sysfs) {
		pr_err("Sysfs not mounted\n");
		return TEST_FAIL;
	}

	snprintf(path, sizeof(path), "%s/bus/event_source/devices/", sysfs);
	pmu_dir = opendir(path);
	if (!pmu_dir) {
		pr_err("Error opening \"%s\"\n", path);
		return TEST_FAIL;
	}
	while ((pmu_dent = readdir(pmu_dir))) {
		if (!strcmp(pmu_dent->d_name, ".") ||
		    !strcmp(pmu_dent->d_name, ".."))
			continue;

		snprintf(path, sizeof(path), "%s/bus/event_source/devices/%s/type",
			 sysfs, pmu_dent->d_name);

		/* Does it look like a PMU? */
		if (!file_available(path))
			continue;

		/* Process events. */
		snprintf(path, sizeof(path), "%s/bus/event_source/devices/%s/events",
			 sysfs, pmu_dent->d_name);

		event_dir = opendir(path);
		if (!event_dir) {
			pr_debug("Skipping as no event directory \"%s\"\n", path);
			continue;
		}
		while ((event_dent = readdir(event_dir))) {
			const char *event_name = event_dent->d_name;

			if (!strcmp(event_name, ".") || !strcmp(event_name, ".."))
				continue;

			if (!permitted_event_name(event_name)) {
				pr_err("Invalid sysfs event name: %s/%s\n",
					pmu_dent->d_name, event_name);
				ret = TEST_FAIL;
			}
		}
		closedir(event_dir);
	}
	closedir(pmu_dir);
	return ret;
}

static const char * const uncore_chas[] = {
	"uncore_cha_0",
	"uncore_cha_1",
	"uncore_cha_2",
	"uncore_cha_3",
	"uncore_cha_4",
	"uncore_cha_5",
	"uncore_cha_6",
	"uncore_cha_7",
	"uncore_cha_8",
	"uncore_cha_9",
	"uncore_cha_10",
	"uncore_cha_11",
	"uncore_cha_12",
	"uncore_cha_13",
	"uncore_cha_14",
	"uncore_cha_15",
	"uncore_cha_16",
	"uncore_cha_17",
	"uncore_cha_18",
	"uncore_cha_19",
	"uncore_cha_20",
	"uncore_cha_21",
	"uncore_cha_22",
	"uncore_cha_23",
	"uncore_cha_24",
	"uncore_cha_25",
	"uncore_cha_26",
	"uncore_cha_27",
	"uncore_cha_28",
	"uncore_cha_29",
	"uncore_cha_30",
	"uncore_cha_31",
};

static const char * const mrvl_ddrs[] = {
	"mrvl_ddr_pmu_87e1b0000000",
	"mrvl_ddr_pmu_87e1b1000000",
	"mrvl_ddr_pmu_87e1b2000000",
	"mrvl_ddr_pmu_87e1b3000000",
	"mrvl_ddr_pmu_87e1b4000000",
	"mrvl_ddr_pmu_87e1b5000000",
	"mrvl_ddr_pmu_87e1b6000000",
	"mrvl_ddr_pmu_87e1b7000000",
	"mrvl_ddr_pmu_87e1b8000000",
	"mrvl_ddr_pmu_87e1b9000000",
	"mrvl_ddr_pmu_87e1ba000000",
	"mrvl_ddr_pmu_87e1bb000000",
	"mrvl_ddr_pmu_87e1bc000000",
	"mrvl_ddr_pmu_87e1bd000000",
	"mrvl_ddr_pmu_87e1be000000",
	"mrvl_ddr_pmu_87e1bf000000",
};

static int test__name_len(struct test_suite *test __maybe_unused, int subtest __maybe_unused)
{
	TEST_ASSERT_VAL("cpu", pmu_name_len_no_suffix("cpu") == strlen("cpu"));
	TEST_ASSERT_VAL("i915", pmu_name_len_no_suffix("i915") == strlen("i915"));
	TEST_ASSERT_VAL("cpum_cf", pmu_name_len_no_suffix("cpum_cf") == strlen("cpum_cf"));
	for (size_t i = 0; i < ARRAY_SIZE(uncore_chas); i++) {
		TEST_ASSERT_VAL("Strips uncore_cha suffix",
				pmu_name_len_no_suffix(uncore_chas[i]) ==
				strlen("uncore_cha"));
	}
	for (size_t i = 0; i < ARRAY_SIZE(mrvl_ddrs); i++) {
		TEST_ASSERT_VAL("Strips mrvl_ddr_pmu suffix",
				pmu_name_len_no_suffix(mrvl_ddrs[i]) ==
				strlen("mrvl_ddr_pmu"));
	}
	return TEST_OK;
}

static int test__name_cmp(struct test_suite *test __maybe_unused, int subtest __maybe_unused)
{
	TEST_ASSERT_EQUAL("cpu", pmu_name_cmp("cpu", "cpu"), 0);
	TEST_ASSERT_EQUAL("i915", pmu_name_cmp("i915", "i915"), 0);
	TEST_ASSERT_EQUAL("cpum_cf", pmu_name_cmp("cpum_cf", "cpum_cf"), 0);
	TEST_ASSERT_VAL("i915", pmu_name_cmp("cpu", "i915") < 0);
	TEST_ASSERT_VAL("i915", pmu_name_cmp("i915", "cpu") > 0);
	TEST_ASSERT_VAL("cpum_cf", pmu_name_cmp("cpum_cf", "cpum_ce") > 0);
	TEST_ASSERT_VAL("cpum_cf", pmu_name_cmp("cpum_cf", "cpum_d0") < 0);
	for (size_t i = 1; i < ARRAY_SIZE(uncore_chas); i++) {
		TEST_ASSERT_VAL("uncore_cha suffixes ordered lt",
				pmu_name_cmp(uncore_chas[i-1], uncore_chas[i]) < 0);
		TEST_ASSERT_VAL("uncore_cha suffixes ordered gt",
				pmu_name_cmp(uncore_chas[i], uncore_chas[i-1]) > 0);
	}
	for (size_t i = 1; i < ARRAY_SIZE(mrvl_ddrs); i++) {
		TEST_ASSERT_VAL("mrvl_ddr_pmu suffixes ordered lt",
				pmu_name_cmp(mrvl_ddrs[i-1], mrvl_ddrs[i]) < 0);
		TEST_ASSERT_VAL("mrvl_ddr_pmu suffixes ordered gt",
				pmu_name_cmp(mrvl_ddrs[i], mrvl_ddrs[i-1]) > 0);
	}
	return TEST_OK;
}

/**
 * Test perf_pmu__wildcard_match() that's used to search for a PMU given a name passed
 * on the command line. The name that's passed may also be a filename type glob
 * match. If the name does not match, perf_pmu__wildcard_match() attempts to match the
 * alias of the PMU, if provided.
 */
static int test__pmu_match(struct test_suite *test __maybe_unused, int subtest __maybe_unused)
{
	struct perf_pmu test_pmu = {
		.name = "pmuname",
	};

#define TEST_PMU_MATCH(msg, to_match, expect)				\
	TEST_ASSERT_EQUAL(msg, perf_pmu__wildcard_match(&test_pmu, to_match), expect)

	TEST_PMU_MATCH("Exact match", "pmuname", true);
	TEST_PMU_MATCH("Longer token", "longertoken", false);
	TEST_PMU_MATCH("Shorter token", "pmu", false);

	test_pmu.name = "pmuname_10";
	TEST_PMU_MATCH("Diff suffix_", "pmuname_2", false);
	TEST_PMU_MATCH("Sub suffix_", "pmuname_1", true);
	TEST_PMU_MATCH("Same suffix_", "pmuname_10", true);
	TEST_PMU_MATCH("No suffix_", "pmuname", true);
	TEST_PMU_MATCH("Underscore_", "pmuname_", true);
	TEST_PMU_MATCH("Substring_", "pmuna", false);

	test_pmu.name = "pmuname_ab23";
	TEST_PMU_MATCH("Diff suffix hex_", "pmuname_2", false);
	TEST_PMU_MATCH("Sub suffix hex_", "pmuname_ab", true);
	TEST_PMU_MATCH("Same suffix hex_", "pmuname_ab23", true);
	TEST_PMU_MATCH("No suffix hex_", "pmuname", true);
	TEST_PMU_MATCH("Underscore hex_", "pmuname_", true);
	TEST_PMU_MATCH("Substring hex_", "pmuna", false);

	test_pmu.name = "pmuname10";
	TEST_PMU_MATCH("Diff suffix", "pmuname2", false);
	TEST_PMU_MATCH("Sub suffix", "pmuname1", true);
	TEST_PMU_MATCH("Same suffix", "pmuname10", true);
	TEST_PMU_MATCH("No suffix", "pmuname", true);
	TEST_PMU_MATCH("Underscore", "pmuname_", false);
	TEST_PMU_MATCH("Substring", "pmuna", false);

	test_pmu.name = "pmunameab23";
	TEST_PMU_MATCH("Diff suffix hex", "pmuname2", false);
	TEST_PMU_MATCH("Sub suffix hex", "pmunameab", true);
	TEST_PMU_MATCH("Same suffix hex", "pmunameab23", true);
	TEST_PMU_MATCH("No suffix hex", "pmuname", true);
	TEST_PMU_MATCH("Underscore hex", "pmuname_", false);
	TEST_PMU_MATCH("Substring hex",   "pmuna", false);

	/*
	 * 2 hex chars or less are not considered suffixes so it shouldn't be
	 * possible to wildcard by skipping the suffix. Therefore there are more
	 * false results here than above.
	 */
	test_pmu.name = "pmuname_a3";
	TEST_PMU_MATCH("Diff suffix 2 hex_", "pmuname_2", false);
	/*
	 * This one should be false, but because pmuname_a3 ends in 3 which is
	 * decimal, it's not possible to determine if it's a short hex suffix or
	 * a normal decimal suffix following text. And we want to match on any
	 * length of decimal suffix. Run the test anyway and expect the wrong
	 * result. And slightly fuzzy matching shouldn't do too much harm.
	 */
	TEST_PMU_MATCH("Sub suffix 2 hex_", "pmuname_a", true);
	TEST_PMU_MATCH("Same suffix 2 hex_", "pmuname_a3", true);
	TEST_PMU_MATCH("No suffix 2 hex_", "pmuname", false);
	TEST_PMU_MATCH("Underscore 2 hex_", "pmuname_", false);
	TEST_PMU_MATCH("Substring 2 hex_", "pmuna", false);

	test_pmu.name = "pmuname_5";
	TEST_PMU_MATCH("Glob 1", "pmu*", true);
	TEST_PMU_MATCH("Glob 2", "nomatch*", false);
	TEST_PMU_MATCH("Seq 1", "pmuname_[12345]", true);
	TEST_PMU_MATCH("Seq 2", "pmuname_[67890]", false);
	TEST_PMU_MATCH("? 1", "pmuname_?", true);
	TEST_PMU_MATCH("? 2", "pmuname_1?", false);

	return TEST_OK;
}

static int overlay_mkdir_p(const char *path)
{
	char tmp[PATH_MAX];
	size_t len = strlen(path);

	if (len == 0 || len >= sizeof(tmp))
		return -ENAMETOOLONG;

	memcpy(tmp, path, len + 1);
	for (char *p = tmp + 1; *p; p++) {
		if (*p != '/')
			continue;
		*p = '\0';
		if (mkdir(tmp, 0755) < 0 && errno != EEXIST)
			return -errno;
		*p = '/';
	}
	if (mkdir(tmp, 0755) < 0 && errno != EEXIST)
		return -errno;
	return 0;
}

static int overlay_write_file(const char *root, const char *relpath,
			      const char *content)
{
	char full[PATH_MAX];
	char *slash;
	size_t len = strlen(content);
	int fd;

	if (snprintf(full, sizeof(full), "%s/%s", root, relpath) >= (int)sizeof(full))
		return -ENAMETOOLONG;

	slash = strrchr(full, '/');
	if (slash) {
		*slash = '\0';
		if (overlay_mkdir_p(full) < 0)
			return -errno;
		*slash = '/';
	}

	fd = open(full, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return -errno;

	if (len > 0 && write(fd, content, len) != (ssize_t)len) {
		int err = errno ? -errno : -EIO;

		close(fd);
		return err;
	}
	close(fd);
	return 0;
}

static int overlay_symlink(const char *root, const char *relpath,
			   const char *target)
{
	char full[PATH_MAX];
	char *slash;

	if (snprintf(full, sizeof(full), "%s/%s", root, relpath) >= (int)sizeof(full))
		return -ENAMETOOLONG;

	slash = strrchr(full, '/');
	if (slash) {
		*slash = '\0';
		if (overlay_mkdir_p(full) < 0)
			return -errno;
		*slash = '/';
	}
	if (symlink(target, full) < 0)
		return -errno;
	return 0;
}

static void overlay_rm_rf_at(int parent_fd, const char *name)
{
	struct stat st;

	if (fstatat(parent_fd, name, &st, AT_SYMLINK_NOFOLLOW) < 0)
		return;

	if (S_ISDIR(st.st_mode)) {
		int fd = openat(parent_fd, name,
				O_RDONLY | O_DIRECTORY | O_NOFOLLOW);

		if (fd >= 0) {
			DIR *dir = fdopendir(fd);

			if (dir) {
				struct dirent *dent;

				while ((dent = readdir(dir)) != NULL) {
					if (!strcmp(dent->d_name, ".") ||
					    !strcmp(dent->d_name, ".."))
						continue;
					overlay_rm_rf_at(fd, dent->d_name);
				}
				closedir(dir);
			} else {
				close(fd);
			}
		}
		unlinkat(parent_fd, name, AT_REMOVEDIR);
		return;
	}

	unlinkat(parent_fd, name, 0);
}

static bool overlay_expect_file(const char *root, const char *relpath,
				const char *expected)
{
	char full[PATH_MAX];
	char buf[256];
	ssize_t n;
	int fd;

	if (snprintf(full, sizeof(full), "%s/%s", root, relpath) >= (int)sizeof(full))
		return false;

	fd = open(full, O_RDONLY);
	if (fd < 0)
		return false;

	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n < 0)
		return false;

	buf[n] = '\0';
	return strcmp(buf, expected) == 0;
}

struct overlay_event_snapshot {
	const char *target;
	bool found;
	char str[128];
	char desc[128];
	char topic[64];
	char pmu_name[64];
};

static int snapshot_event_cb(void *state, struct pmu_event_info *info)
{
	struct overlay_event_snapshot *snap = state;
	bool match = info->name && !strcmp(info->name, snap->target);

	if (!match && info->name) {
		const char *slash = strchr(info->name, '/');
		const char *end = slash ? strrchr(slash + 1, '/') : NULL;
		size_t tlen = strlen(snap->target);

		if (slash && end && (size_t)(end - (slash + 1)) == tlen &&
		    !strncmp(slash + 1, snap->target, tlen))
			match = true;
	}
	if (!match)
		return 0;

	snap->found = true;
	snprintf(snap->str, sizeof(snap->str), "%s", info->str ?: "");
	snprintf(snap->desc, sizeof(snap->desc), "%s", info->desc ?: "");
	snprintf(snap->topic, sizeof(snap->topic), "%s", info->topic ?: "");
	snprintf(snap->pmu_name, sizeof(snap->pmu_name), "%s", info->pmu_name ?: "");
	return 0;
}

static bool overlay_find_event(struct perf_pmu *pmu, const char *event,
			       struct overlay_event_snapshot *snap)
{
	memset(snap, 0, sizeof(*snap));
	snap->target = event;
	if (perf_pmu__for_each_event(pmu, /*skip_duplicate_pmus=*/false,
				     snap, snapshot_event_cb))
		return false;
	return snap->found;
}

static int count_metrics_cb(const struct pmu_metric *pm __maybe_unused,
			    const struct pmu_metrics_table *table __maybe_unused,
			    void *data)
{
	int *cnt = data;

	(*cnt)++;
	return 0;
}

static int run_pmu_layer_overlay_checks(const char *overlay_root,
					char *config_path, size_t config_path_sz,
					char *sysfs_dir, size_t sysfs_dir_sz,
					struct perf_pmu **pmu_out)
{
	char config_body[PATH_MAX * 2];
	struct perf_pmu *pmu;
	struct overlay_event_snapshot ev_snap;
	struct pmu_metric metric;
	struct evlist *evlist;
	struct evsel *first_ev;
	struct parse_events_error err;
	const char *mg_desc;
	double parsed_scale = 0.0, parsed_retire_lat = 0.0;
	char parsed_unit[32] = "";
	int parse_ret, metric_cnt = 0;
	u64 parsed_config;

	/*
	 * Populate dir2 (lower-priority overlay) using a canonical model tree
	 * linked via a base-CPUID POSIX symlink (no mapfile.csv or regexes).
	 */
	TEST_ASSERT_VAL("write base-cpuid-event",
		overlay_write_file(overlay_root,
			"dir2/models/testmodel/perf-pmu-test/events/base-cpuid-event",
			"krava01=1\n") == 0);
	TEST_ASSERT_VAL("write base-cpuid-event.desc",
		overlay_write_file(overlay_root,
			"dir2/models/testmodel/perf-pmu-test/events/base-cpuid-event.desc",
			"From base CPUID model\n") == 0);
	TEST_ASSERT_VAL("write base-cpuid-event.topic",
		overlay_write_file(overlay_root,
			"dir2/models/testmodel/perf-pmu-test/events/base-cpuid-event.topic",
			"custom\n") == 0);
	TEST_ASSERT_VAL("write base-cpuid-event.scale-unit",
		overlay_write_file(overlay_root,
			"dir2/models/testmodel/perf-pmu-test/events/base-cpuid-event.scale-unit",
			"64Bytes\n") == 0);
	TEST_ASSERT_VAL("write base-cpuid-event.retire-lat-mean",
		overlay_write_file(overlay_root,
			"dir2/models/testmodel/perf-pmu-test/events/base-cpuid-event.retire-lat-mean",
			"12.5\n") == 0);
	TEST_ASSERT_VAL("write dir2 overridden-event",
		overlay_write_file(overlay_root,
			"dir2/models/testmodel/perf-pmu-test/events/overridden-event",
			"krava01=2\n") == 0);
	TEST_ASSERT_VAL("write slash%2Fevent",
		overlay_write_file(overlay_root,
			"dir2/models/testmodel/perf-pmu-test/events/slash%2Fevent",
			"krava01=3\n") == 0);
	TEST_ASSERT_VAL("write slash%2Fevent.desc",
		overlay_write_file(overlay_root,
			"dir2/models/testmodel/perf-pmu-test/events/slash%2Fevent.desc",
			"Encoded slash event\n") == 0);

	TEST_ASSERT_VAL("write base_metric",
		overlay_write_file(overlay_root,
			"dir2/models/testmodel/perf-pmu-test/metrics/base_metric",
			"test-event * 2\n") == 0);
	TEST_ASSERT_VAL("write base_metric.scale-unit",
		overlay_write_file(overlay_root,
			"dir2/models/testmodel/perf-pmu-test/metrics/base_metric.scale-unit",
			"100%\n") == 0);
	TEST_ASSERT_VAL("write base_metric.desc",
		overlay_write_file(overlay_root,
			"dir2/models/testmodel/perf-pmu-test/metrics/base_metric.desc",
			"Base metric desc\n") == 0);
	TEST_ASSERT_VAL("write base_metric.group",
		overlay_write_file(overlay_root,
			"dir2/models/testmodel/perf-pmu-test/metrics/base_metric.group",
			"TestOverlayGroup\n") == 0);
	TEST_ASSERT_VAL("write base_metric.aggr-mode",
		overlay_write_file(overlay_root,
			"dir2/models/testmodel/perf-pmu-test/metrics/base_metric.aggr-mode",
			"PerCore\n") == 0);
	TEST_ASSERT_VAL("write base_metric.constraint",
		overlay_write_file(overlay_root,
			"dir2/models/testmodel/perf-pmu-test/metrics/base_metric.constraint",
			"NO_GROUP_EVENTS\n") == 0);
	TEST_ASSERT_VAL("write dir2 overridden_metric",
		overlay_write_file(overlay_root,
			"dir2/models/testmodel/perf-pmu-test/metrics/overridden_metric",
			"test-event + 1\n") == 0);

	TEST_ASSERT_VAL("write dir2 TestOverlayGroup.desc",
		overlay_write_file(overlay_root,
			"dir2/models/testmodel/metricgroups/TestOverlayGroup.desc",
			"Dir2 group description\n") == 0);

	TEST_ASSERT_VAL("symlink base CPUID",
		overlay_symlink(overlay_root,
			"dir2/cpus/GenuineTest-6-AA",
			"../models/testmodel") == 0);

	/*
	 * Populate dir1 (higher-priority overlay) with base and single-attribute
	 * overrides.
	 */
	TEST_ASSERT_VAL("write dir1 test-event.desc override",
		overlay_write_file(overlay_root,
			"dir1/perf-pmu-test/events/test-event.desc",
			"Overridden sysfs description\n") == 0);
	TEST_ASSERT_VAL("write dir1 test-event.legacy-terms fallback",
		overlay_write_file(overlay_root,
			"dir1/perf-pmu-test/events/test-event.legacy-terms",
			"krava01=9\n") == 0);
	TEST_ASSERT_VAL("write dir1 legacy-only-event.legacy-terms",
		overlay_write_file(overlay_root,
			"dir1/perf-pmu-test/events/legacy-only-event.legacy-terms",
			"krava01=7\n") == 0);
	TEST_ASSERT_VAL("write dir1 malformed per-pkg boolean sidecar",
		overlay_write_file(overlay_root,
			"dir1/perf-pmu-test/events/base-cpuid-event.per-pkg",
			"garbage\n") == 0);
	TEST_ASSERT_VAL("write dir1 default_core bpu-refs.legacy-terms override",
		overlay_write_file(overlay_root,
			"dir1/default_core/events/bpu-refs.legacy-terms",
			"legacy-cache-config=1\n") == 0);
	TEST_ASSERT_VAL("write dir1 .hidden dotfile",
		overlay_write_file(overlay_root,
			"dir1/perf-pmu-test/events/.hidden",
			"krava01=6\n") == 0);
	TEST_ASSERT_VAL("write dir1 overridden-event over dir2",
		overlay_write_file(overlay_root,
			"dir1/perf-pmu-test/events/overridden-event",
			"krava01=5\n") == 0);
	TEST_ASSERT_VAL("write dir1 base_metric.threshold override",
		overlay_write_file(overlay_root,
			"dir1/perf-pmu-test/metrics/base_metric.threshold",
			"base_metric > 10\n") == 0);
	TEST_ASSERT_VAL("write dir1 malformed show-events boolean sidecar",
		overlay_write_file(overlay_root,
			"dir1/perf-pmu-test/metrics/base_metric.show-events",
			"garbage\n") == 0);
	TEST_ASSERT_VAL("write dir1 overridden_metric over dir2",
		overlay_write_file(overlay_root,
			"dir1/perf-pmu-test/metrics/overridden_metric",
			"test-event * 4\n") == 0);
	TEST_ASSERT_VAL("write dir1 TestOverlayGroup.desc override",
		overlay_write_file(overlay_root,
			"dir1/metricgroups/TestOverlayGroup.desc",
			"Dir1 winning group description\n") == 0);
	TEST_ASSERT_VAL("write dir1 tool TopdownL1.desc override",
		overlay_write_file(overlay_root,
			"dir1/tool/metricgroups/TopdownL1.desc",
			"Overridden TopdownL1 on tool PMU\n") == 0);
	TEST_ASSERT_VAL("write dir1 soc_v1 het_sub",
		overlay_write_file(overlay_root,
			"dir1/sys/soc_v1/het_pmu/metrics/het_sub",
			"duration_time\n") == 0);
	TEST_ASSERT_VAL("write dir1 soc_v1 het_parent",
		overlay_write_file(overlay_root,
			"dir1/sys/soc_v1/het_pmu/metrics/het_parent",
			"het_sub + 1\n") == 0);
	TEST_ASSERT_VAL("write dir1 soc_v2 het_sub",
		overlay_write_file(overlay_root,
			"dir1/sys/soc_v2/het_pmu/metrics/het_sub",
			"user_time\n") == 0);
	TEST_ASSERT_VAL("write dir1 soc_v2 het_parent",
		overlay_write_file(overlay_root,
			"dir1/sys/soc_v2/het_pmu/metrics/het_parent",
			"het_sub + 1\n") == 0);
	TEST_ASSERT_VAL("write dir1 soc_v2 het_soc2_only",
		overlay_write_file(overlay_root,
			"dir1/sys/soc_v2/het_pmu/metrics/het_soc2_only",
			"user_time + 2\n") == 0);
	TEST_ASSERT_VAL("write dir1 soc_v1 het_filt_m",
		overlay_write_file(overlay_root,
			"dir1/sys/soc_v1/het_pmu/metrics/het_filt_m",
			"het_pmu@het_ev_0@ + 1\n") == 0);
	TEST_ASSERT_VAL("write dir1 soc_v2 het_filt_m",
		overlay_write_file(overlay_root,
			"dir1/sys/soc_v2/het_pmu/metrics/het_filt_m",
			"het_pmu@het_ev_1@ + 1\n") == 0);
	TEST_ASSERT_VAL("write dir1 het_pmu_0 het_coexist_m",
		overlay_write_file(overlay_root,
			"dir1/het_pmu_0/metrics/het_coexist_m",
			"duration_time + 10\n") == 0);
	TEST_ASSERT_VAL("write dir2 het_pmu het_coexist_m",
		overlay_write_file(overlay_root,
			"dir2/het_pmu/metrics/het_coexist_m",
			"duration_time + 20\n") == 0);
	TEST_ASSERT_VAL("write dir1 het_pmu_0 het_coexist_ev",
		overlay_write_file(overlay_root,
			"dir1/het_pmu_0/events/het_coexist_ev",
			"config=0x31\n") == 0);
	TEST_ASSERT_VAL("write dir2 het_pmu het_coexist_ev",
		overlay_write_file(overlay_root,
			"dir2/het_pmu/events/het_coexist_ev",
			"config=0x32\n") == 0);
	TEST_ASSERT_VAL("write het_pmu_0 type",
		overlay_write_file(overlay_root,
			"het_sysfs/het_pmu_0/type", "9997\n") == 0);
	TEST_ASSERT_VAL("write het_pmu_0 cpumask",
		overlay_write_file(overlay_root,
			"het_sysfs/het_pmu_0/cpumask", "0\n") == 0);
	TEST_ASSERT_VAL("write het_pmu_0 format config",
		overlay_write_file(overlay_root,
			"het_sysfs/het_pmu_0/format/config", "config:0-63\n") == 0);
	TEST_ASSERT_VAL("write het_pmu_0 het_ev_0",
		overlay_write_file(overlay_root,
			"het_sysfs/het_pmu_0/events/het_ev_0", "config=0x1\n") == 0);
	TEST_ASSERT_VAL("write het_pmu_1 type",
		overlay_write_file(overlay_root,
			"het_sysfs/het_pmu_1/type", "9998\n") == 0);
	TEST_ASSERT_VAL("write het_pmu_1 cpumask",
		overlay_write_file(overlay_root,
			"het_sysfs/het_pmu_1/cpumask", "0\n") == 0);
	TEST_ASSERT_VAL("write het_pmu_1 format config",
		overlay_write_file(overlay_root,
			"het_sysfs/het_pmu_1/format/config", "config:0-63\n") == 0);
	TEST_ASSERT_VAL("write het_pmu_1 het_ev_1",
		overlay_write_file(overlay_root,
			"het_sysfs/het_pmu_1/events/het_ev_1", "config=0x2\n") == 0);
	TEST_ASSERT_VAL("write dir1 aa_het_core_0 het_coexist_m",
		overlay_write_file(overlay_root,
			"dir1/aa_het_core_0/metrics/het_coexist_m",
			"duration_time + 30\n") == 0);
	TEST_ASSERT_VAL("write dir2 default_core het_coexist_m",
		overlay_write_file(overlay_root,
			"dir2/default_core/metrics/het_coexist_m",
			"duration_time + 40\n") == 0);
	TEST_ASSERT_VAL("write aa_het_core_0 type",
		overlay_write_file(overlay_root,
			"het_sysfs/aa_het_core_0/type", "9994\n") == 0);
	TEST_ASSERT_VAL("write aa_het_core_0 cpus",
		overlay_write_file(overlay_root,
			"het_sysfs/aa_het_core_0/cpus", "0\n") == 0);
	TEST_ASSERT_VAL("write dir1 default_core het_core_m.desc",
		overlay_write_file(overlay_root,
			"dir1/default_core/metrics/het_core_m.desc",
			"Heterogeneous core metric\n") == 0);
	TEST_ASSERT_VAL("write dir2 het_core_0 het_core_m",
		overlay_write_file(overlay_root,
			"dir2/het_core_0/metrics/het_core_m",
			"het_core_ev + 1\n") == 0);
	TEST_ASSERT_VAL("write dir2 het_core_1 het_core_m",
		overlay_write_file(overlay_root,
			"dir2/het_core_1/metrics/het_core_m",
			"het_core_ev + 2\n") == 0);
	TEST_ASSERT_VAL("write dir1 default_core het_core0_only_m.desc",
		overlay_write_file(overlay_root,
			"dir1/default_core/metrics/het_core0_only_m.desc",
			"Single core PMU metric\n") == 0);
	TEST_ASSERT_VAL("write dir2 het_core_0 het_core0_only_m",
		overlay_write_file(overlay_root,
			"dir2/het_core_0/metrics/het_core0_only_m",
			"het_core_ev + 3\n") == 0);
	TEST_ASSERT_VAL("write het_core_0 type",
		overlay_write_file(overlay_root,
			"het_sysfs/het_core_0/type", "9995\n") == 0);
	TEST_ASSERT_VAL("write het_core_0 cpus",
		overlay_write_file(overlay_root,
			"het_sysfs/het_core_0/cpus", "0\n") == 0);
	TEST_ASSERT_VAL("write het_core_0 het_core_ev",
		overlay_write_file(overlay_root,
			"het_sysfs/het_core_0/events/het_core_ev", "config=0x11\n") == 0);
	TEST_ASSERT_VAL("write het_core_1 type",
		overlay_write_file(overlay_root,
			"het_sysfs/het_core_1/type", "9996\n") == 0);
	TEST_ASSERT_VAL("write het_core_1 cpus",
		overlay_write_file(overlay_root,
			"het_sysfs/het_core_1/cpus", "0\n") == 0);
	TEST_ASSERT_VAL("write het_core_1 het_core_ev",
		overlay_write_file(overlay_root,
			"het_sysfs/het_core_1/events/het_core_ev", "config=0x22\n") == 0);

	TEST_ASSERT_VAL("format perfconfig",
		snprintf(config_body, sizeof(config_body),
			 "[pmu-events]\n\tdir = %s/dir1:%s/dir2\n",
			 overlay_root, overlay_root) < (int)sizeof(config_body));
	TEST_ASSERT_VAL("write perfconfig",
		overlay_write_file(overlay_root, "perfconfig", config_body) == 0);
	TEST_ASSERT_VAL("format config_path",
		snprintf(config_path, config_path_sz, "%s/perfconfig",
			 overlay_root) < (int)config_path_sz);

	config_exclusive_filename = config_path;
	TEST_ASSERT_VAL("setenv PERF_CONFIG",
		setenv("PERF_CONFIG", config_path, 1) == 0);
	TEST_ASSERT_VAL("setenv PERF_CPUID",
		setenv("PERF_CPUID", "GenuineTest-6-AA-1", 1) == 0);
	perf_config__exit();
	perf_pmus__destroy();

	pmu = test_pmu_get(sysfs_dir, sysfs_dir_sz);
	*pmu_out = pmu;
	TEST_ASSERT_VAL("test_pmu_get", pmu != NULL);

	/*
	 * 1-3. Exercise lazy single-event lookup (before perf_pmu__for_each_event()
	 * enumerates all events), then verify full enumeration metadata.
	 */
	TEST_ASSERT_VAL("reject lowercase event sidecar lookup",
		!perf_pmu__have_event(pmu, "test-event.desc"));
	TEST_ASSERT_VAL("reject uppercase event sidecar lookup",
		!perf_pmu__have_event(pmu, "TEST-EVENT.DESC"));
	TEST_ASSERT_VAL("reject dotfile event lookup",
		!perf_pmu__have_event(pmu, ".hidden"));
	TEST_ASSERT_VAL("have test-event lazily",
		perf_pmu__have_event(pmu, "test-event"));

	evlist = evlist__new();
	TEST_ASSERT_VAL("evlist__new", evlist != NULL);
	parse_events_error__init(&err);
	parse_ret = parse_events(evlist, "perf-pmu-test/test-event/", &err);
	parse_events_error__exit(&err);
	parsed_config = parse_ret == 0 ? evlist__first(evlist)->core.attr.config : 0;
	evlist__put(evlist);
	TEST_ASSERT_EQUAL("parse test-event", parse_ret, 0);
	TEST_ASSERT_VAL("test-event sysfs config preserved",
		parsed_config == 0xc00000000002a823);

	/* 2. Base CPUID symlink + extended sidecars + %2F decoding. */
	evlist = evlist__new();
	TEST_ASSERT_VAL("evlist__new base-cpuid-event", evlist != NULL);
	parse_events_error__init(&err);
	parse_ret = parse_events(evlist, "perf-pmu-test/base-cpuid-event/", &err);
	parse_events_error__exit(&err);
	if (parse_ret == 0) {
		first_ev = evlist__first(evlist);
		parsed_config = first_ev->core.attr.config;
		parsed_scale = first_ev->scale;
		snprintf(parsed_unit, sizeof(parsed_unit), "%s", first_ev->unit ?: "");
		parsed_retire_lat = first_ev->retirement_latency.mean;
	}
	evlist__put(evlist);
	TEST_ASSERT_EQUAL("parse base-cpuid-event via base CPUID symlink", parse_ret, 0);
	TEST_ASSERT_VAL("base-cpuid-event config", parsed_config == 1);
	TEST_ASSERT_VAL("base-cpuid-event scale", parsed_scale == 64.0);
	TEST_ASSERT_VAL("base-cpuid-event unit", !strcmp(parsed_unit, "Bytes"));
	TEST_ASSERT_VAL("base-cpuid-event retire_lat_mean", parsed_retire_lat == 12.5);

	TEST_ASSERT_VAL("have %2F-encoded slash/event lazily",
		perf_pmu__have_event(pmu, "slash/event"));

	/* 3. Multi-directory priority overrides, legacy promotion, and full scan. */
	evlist = evlist__new();
	TEST_ASSERT_VAL("evlist__new overridden-event", evlist != NULL);
	parse_events_error__init(&err);
	parse_ret = parse_events(evlist, "perf-pmu-test/overridden-event/", &err);
	parse_events_error__exit(&err);
	parsed_config = parse_ret == 0 ? evlist__first(evlist)->core.attr.config : 0;
	evlist__put(evlist);
	TEST_ASSERT_EQUAL("parse overridden-event", parse_ret, 0);
	TEST_ASSERT_VAL("dir1 event beats dir2 event",
		parsed_config == ((1ULL << 62) | 1ULL));

	evlist = evlist__new();
	TEST_ASSERT_VAL("evlist__new legacy-only-event", evlist != NULL);
	parse_events_error__init(&err);
	parse_ret = parse_events(evlist, "perf-pmu-test/legacy-only-event/", &err);
	parse_events_error__exit(&err);
	parsed_config = parse_ret == 0 ? evlist__first(evlist)->core.attr.config : 0;
	evlist__put(evlist);
	TEST_ASSERT_EQUAL("parse legacy-only-event", parse_ret, 0);
	TEST_ASSERT_VAL("legacy-terms promoted when no base event exists",
		parsed_config == ((1ULL << 62) | 3ULL));

	TEST_ASSERT_VAL("full event scan succeeds despite malformed boolean sidecar",
		perf_pmu__num_events(pmu) >= 4);

	TEST_ASSERT_VAL("find test-event info",
		overlay_find_event(pmu, "test-event", &ev_snap) &&
		!strcmp(ev_snap.desc, "Overridden sysfs description"));
	TEST_ASSERT_VAL("find base-cpuid-event info",
		overlay_find_event(pmu, "base-cpuid-event", &ev_snap) &&
		!strcmp(ev_snap.str, "krava01=1") &&
		!strcmp(ev_snap.desc, "From base CPUID model") &&
		!strcmp(ev_snap.topic, "custom"));
	TEST_ASSERT_VAL("find slash/event info",
		overlay_find_event(pmu, "slash/event", &ev_snap) &&
		!strcmp(ev_snap.str, "krava01=3") &&
		!strcmp(ev_snap.desc, "Encoded slash event"));
	TEST_ASSERT_VAL("find overridden-event info",
		overlay_find_event(pmu, "overridden-event", &ev_snap) &&
		!strcmp(ev_snap.str, "krava01=5"));
	TEST_ASSERT_VAL("legacy-only-event str preserved after load_events",
		overlay_find_event(pmu, "legacy-only-event", &ev_snap) &&
		!strcmp(ev_snap.str, "krava01=7"));

	if (perf_pmus__scan_core(NULL) != NULL) {
		struct perf_pmu *core_pmu = perf_pmus__scan_core(NULL);
		u32 bpu_type = 0;

		TEST_ASSERT_VAL("have core bpu-refs lazily",
			perf_pmu__have_event(core_pmu, "bpu-refs"));
		(void)perf_pmu__num_events(core_pmu);
		evlist = evlist__new();
		TEST_ASSERT_VAL("evlist__new bpu-refs", evlist != NULL);
		parse_events_error__init(&err);
		parse_ret = parse_events(evlist, "bpu-refs", &err);
		parse_events_error__exit(&err);
		if (parse_ret == 0) {
			first_ev = evlist__first(evlist);
			bpu_type = first_ev->core.attr.type;
			parsed_config = first_ev->core.attr.config & 0xffffffULL;
		}
		evlist__put(evlist);
		TEST_ASSERT_EQUAL("parse overridden bpu-refs after load_events",
				  parse_ret, 0);
		TEST_ASSERT_VAL("user .legacy-terms beats builtin common table",
			bpu_type == PERF_TYPE_HW_CACHE && parsed_config == 1);
	}

	/* 4. Metric merge and priority across dir1 + dir2. */
	memset(&metric, 0, sizeof(metric));
	TEST_ASSERT_VAL("find base_metric",
		perf_pmu__find_metric(pmu, "base_metric", &metric));
	TEST_ASSERT_VAL("base_metric expr",
		metric.metric_expr && !strcmp(metric.metric_expr, "test-event * 2"));
	TEST_ASSERT_VAL("base_metric threshold from dir1",
		metric.metric_threshold &&
		!strcmp(metric.metric_threshold, "base_metric > 10"));
	TEST_ASSERT_VAL("base_metric scale-unit",
		metric.unit && !strcmp(metric.unit, "100%"));
	TEST_ASSERT_VAL("base_metric desc",
		metric.desc && !strcmp(metric.desc, "Base metric desc"));
	TEST_ASSERT_VAL("base_metric group",
		metric.metric_group && !strcmp(metric.metric_group, "TestOverlayGroup"));
	TEST_ASSERT_VAL("base_metric aggr_mode", metric.aggr_mode == PerCore);
	TEST_ASSERT_VAL("base_metric constraint",
		metric.event_grouping == MetricNoGroupEvents);
	TEST_ASSERT_VAL("perf_pmus__find_metric base_metric",
		perf_pmus__find_metric("base_metric", &metric));
	TEST_ASSERT_VAL("default_core metric lookup does not match non-core PMU",
		!perf_pmus__find_metric_pmu("default_core", "base_metric", NULL));
	TEST_ASSERT_VAL("full metric scan succeeds despite malformed boolean sidecar",
		perf_pmu__for_each_metric(pmu, count_metrics_cb, &metric_cnt) == 0 &&
		metric_cnt == 2);
	memset(&metric, 0, sizeof(metric));
	TEST_ASSERT_VAL("dir1 metric beats dir2 metric",
		perf_pmu__find_metric(pmu, "overridden_metric", &metric) &&
		metric.metric_expr && !strcmp(metric.metric_expr, "test-event * 4"));
	TEST_ASSERT_VAL("reject lowercase metric sidecar lookup",
		!perf_pmu__find_metric(pmu, "base_metric.desc", &metric));
	TEST_ASSERT_VAL("reject uppercase metric sidecar lookup",
		!perf_pmu__find_metric(pmu, "base_metric.DESC", &metric));

	/* 5. Metricgroup description precedence. */
	mg_desc = perf_pmu__describe_metricgroup(pmu, "TestOverlayGroup");
	TEST_ASSERT_VAL("TestOverlayGroup dir1 precedence",
		mg_desc && !strcmp(mg_desc, "Dir1 winning group description"));
	mg_desc = perf_pmus__describe_metricgroup("TestOverlayGroup");
	TEST_ASSERT_VAL("perf_pmus__describe_metricgroup TestOverlayGroup",
		mg_desc && !strcmp(mg_desc, "Dir1 winning group description"));
	mg_desc = perf_pmus__describe_metricgroup("TopdownL1");
	TEST_ASSERT_VAL("per-PMU user TopdownL1.desc beats compiled-in",
		mg_desc && !strcmp(mg_desc, "Overridden TopdownL1 on tool PMU"));

	/*
	 * 5b. Sub-metric resolution on heterogeneous/multi-instance PMUs sharing
	 * the same pm->pmu prefix resolves against each originating struct perf_pmu.
	 */
	{
		char het_sysfs_path[PATH_MAX];
		char export_coexist_dir[PATH_MAX];
		const char *export_argv[5];
		struct perf_pmu *het0 = NULL, *het1 = NULL;
		struct perf_pmu *aa_c0 = NULL, *het_c0 = NULL, *het_c1 = NULL;
		struct pmu_metric found_m;
		struct evsel *pos;
		bool saw_duration = false, saw_user = false;
		bool filt_ev0 = false, filt_ev1 = false;
		bool saw_core0_expr = false, saw_core1_expr = false;
		int nr_core0 = 0, nr_core1 = 0;
		int only_core0 = 0, only_core1 = 0;
		int het_fd;

		TEST_ASSERT_VAL("perf_pmu__is_core_at matches cpu name without dirfd",
			perf_pmu__is_core_at(-1, "cpu") &&
			!perf_pmu__is_core_at(-1, "het_pmu_0"));
		TEST_ASSERT_VAL("format het_sysfs_path",
			snprintf(het_sysfs_path, sizeof(het_sysfs_path),
				 "%s/het_sysfs", overlay_root) < (int)sizeof(het_sysfs_path));
		het_fd = open(het_sysfs_path, O_RDONLY | O_DIRECTORY);
		TEST_ASSERT_VAL("open het_sysfs", het_fd >= 0);
		het0 = perf_pmus__add_test_pmu(het_fd, "het_pmu_0");
		het1 = perf_pmus__add_test_pmu(het_fd, "het_pmu_1");
		aa_c0 = perf_pmus__add_test_pmu(het_fd, "aa_het_core_0");
		het_c0 = perf_pmus__add_test_pmu(het_fd, "het_core_0");
		het_c1 = perf_pmus__add_test_pmu(het_fd, "het_core_1");
		close(het_fd);
		TEST_ASSERT_VAL("add het_pmu_0 and het_pmu_1", het0 && het1);
		TEST_ASSERT_VAL("add aa_het_core_0, het_core_0 and het_core_1",
				aa_c0 && het_c0 && het_c1 &&
				aa_c0->is_core && het_c0->is_core && het_c1->is_core);
		het0->is_uncore = true;
		free((char *)het0->id);
		het0->id = strdup("soc_v1");
		het1->is_uncore = true;
		free((char *)het1->id);
		het1->id = strdup("soc_v2");
		TEST_ASSERT_VAL("set het_pmu ids", het0->id && het1->id);

		evlist = evlist__new();
		TEST_ASSERT_VAL("evlist__new het_parent", evlist != NULL);
		parse_ret = metricgroup__parse_groups(evlist, "all",
						      /*cputype_filter=*/false,
						      "het_parent",
						      /*metric_no_group=*/true,
						      /*metric_no_merge=*/false,
						      /*metric_no_threshold=*/false,
						      /*user_requested_cpu_list=*/NULL,
						      /*system_wide=*/false,
						      /*hardware_aware_grouping=*/false);
		evlist__for_each_entry(evlist, pos) {
			const char *ev_name = evsel__name(pos);

			if (ev_name && strstr(ev_name, "duration_time"))
				saw_duration = true;
			if (ev_name && strstr(ev_name, "user_time"))
				saw_user = true;
		}
		evlist__put(evlist);
		TEST_ASSERT_EQUAL("parse het_parent across het_pmu_0 and het_pmu_1",
				  parse_ret, 0);
		TEST_ASSERT_VAL("het_parent resolved sub-metrics per originating PMU",
				saw_duration && saw_user);

		TEST_ASSERT_VAL("uncore has_metric_or_groups filters by originating PMU",
			metricgroup__has_metric_or_groups("het_pmu_1",
							  "het_soc2_only") &&
			!metricgroup__has_metric_or_groups("het_pmu_0",
							   "het_soc2_only") &&
			!metricgroup__has_metric_or_groups("het_core_0",
							   "het_soc2_only"));
		evlist = evlist__new();
		TEST_ASSERT_VAL("evlist__new filtered het_filt_m", evlist != NULL);
		parse_ret = metricgroup__parse_groups(evlist, "het_pmu_0",
						      /*cputype_filter=*/false,
						      "het_filt_m",
						      /*metric_no_group=*/true,
						      /*metric_no_merge=*/false,
						      /*metric_no_threshold=*/false,
						      /*user_requested_cpu_list=*/NULL,
						      /*system_wide=*/false,
						      /*hardware_aware_grouping=*/false);
		evlist__for_each_entry(evlist, pos) {
			if (!pos->pmu)
				continue;
			if (!strcmp(pos->pmu->name, "het_pmu_0"))
				filt_ev0 = true;
			if (!strcmp(pos->pmu->name, "het_pmu_1"))
				filt_ev1 = true;
		}
		evlist__put(evlist);
		TEST_ASSERT_EQUAL("parse het_filt_m filtered to het_pmu_0",
				  parse_ret, 0);
		TEST_ASSERT_VAL("het_filt_m filter excludes het_pmu_1 metric",
				filt_ev0 && !filt_ev1);

		evlist = evlist__new();
		TEST_ASSERT_VAL("evlist__new het_core_m", evlist != NULL);
		parse_ret = metricgroup__parse_groups(evlist, "all",
						      /*cputype_filter=*/false,
						      "het_core_m",
						      /*metric_no_group=*/true,
						      /*metric_no_merge=*/false,
						      /*metric_no_threshold=*/false,
						      /*user_requested_cpu_list=*/NULL,
						      /*system_wide=*/false,
						      /*hardware_aware_grouping=*/false);
		evlist__for_each_entry(evlist, pos) {
			struct metric_event *me;
			struct metric_expr *mexp;

			if (!pos->pmu)
				continue;
			if (!strcmp(pos->pmu->name, "het_core_0"))
				nr_core0++;
			if (!strcmp(pos->pmu->name, "het_core_1"))
				nr_core1++;
			me = metricgroup__lookup(evlist__metric_events(evlist),
						 pos, /*create=*/false);
			if (!me)
				continue;
			list_for_each_entry(mexp, &me->head, nd) {
				if (!strcmp(pos->pmu->name, "het_core_0") &&
				    mexp->metric_expr &&
				    !strcmp(mexp->metric_expr, "het_core_ev + 1") &&
				    mexp->metric_events[0] == pos)
					saw_core0_expr = true;
				if (!strcmp(pos->pmu->name, "het_core_1") &&
				    mexp->metric_expr &&
				    !strcmp(mexp->metric_expr, "het_core_ev + 2") &&
				    mexp->metric_events[0] == pos)
					saw_core1_expr = true;
			}
		}
		evlist__put(evlist);
		TEST_ASSERT_EQUAL("parse het_core_m across het_core_0 and het_core_1",
				  parse_ret, 0);
		TEST_ASSERT_VAL("het_core_m bound default_core metrics per core PMU",
				saw_core0_expr && saw_core1_expr &&
				nr_core0 == 1 && nr_core1 == 1);

		TEST_ASSERT_VAL("has_metric_or_groups matches het_core_0 only",
			metricgroup__has_metric_or_groups("het_core_0",
							  "het_core0_only_m") &&
			!metricgroup__has_metric_or_groups("het_core_1",
							   "het_core0_only_m"));
		evlist = evlist__new();
		TEST_ASSERT_VAL("evlist__new het_core0_only_m", evlist != NULL);
		parse_ret = metricgroup__parse_groups(evlist, "all",
						      /*cputype_filter=*/false,
						      "het_core0_only_m",
						      /*metric_no_group=*/true,
						      /*metric_no_merge=*/false,
						      /*metric_no_threshold=*/false,
						      /*user_requested_cpu_list=*/NULL,
						      /*system_wide=*/false,
						      /*hardware_aware_grouping=*/false);
		evlist__for_each_entry(evlist, pos) {
			if (!pos->pmu)
				continue;
			if (!strcmp(pos->pmu->name, "het_core_0"))
				only_core0++;
			if (!strcmp(pos->pmu->name, "het_core_1"))
				only_core1++;
		}
		evlist__put(evlist);
		TEST_ASSERT_EQUAL("parse het_core0_only_m", parse_ret, 0);
		TEST_ASSERT_VAL("het_core0_only_m does not expand onto het_core_1",
				only_core0 == 1 && only_core1 == 0);

		TEST_ASSERT_VAL("find_metric_pmu default_core skips per-PMU override",
			perf_pmus__find_metric_pmu("default_core", "het_coexist_m", &found_m) &&
			found_m.metric_expr &&
			!strcmp(found_m.metric_expr, "duration_time + 40"));
		TEST_ASSERT_VAL("find_metric_pmu wildcard skips per-instance override",
			perf_pmus__find_metric_pmu("het_pmu", "het_coexist_m", &found_m) &&
			found_m.metric_expr &&
			!strcmp(found_m.metric_expr, "duration_time + 20"));

		TEST_ASSERT_VAL("het0 override event preserves pmu_name across layers",
			overlay_find_event(het0, "het_coexist_ev", &ev_snap) &&
			!strcmp(ev_snap.str, "config=0x31") &&
			!strcmp(ev_snap.pmu_name, "het_pmu_0"));
		TEST_ASSERT_VAL("het1 wildcard event keeps shared pmu_name",
			overlay_find_event(het1, "het_coexist_ev", &ev_snap) &&
			!strcmp(ev_snap.str, "config=0x32") &&
			!strcmp(ev_snap.pmu_name, "het_pmu"));

		TEST_ASSERT_VAL("format export_coexist_dir",
			snprintf(export_coexist_dir, sizeof(export_coexist_dir),
				 "%s/export_coexist", overlay_root) <
			(int)sizeof(export_coexist_dir));
		export_argv[0] = "list";
		export_argv[1] = "--export-dir";
		export_argv[2] = export_coexist_dir;
		export_argv[3] = "metric";
		export_argv[4] = NULL;
		TEST_ASSERT_EQUAL("cmd_list --export-dir metric",
				  cmd_list(4, export_argv), 0);
		TEST_ASSERT_VAL("exported aa_het_core_0 override metric",
			overlay_expect_file(overlay_root,
				"export_coexist/aa_het_core_0/metrics/het_coexist_m",
				"duration_time + 30\n"));
		TEST_ASSERT_VAL("exported shared default_core metric",
			overlay_expect_file(overlay_root,
				"export_coexist/default_core/metrics/het_coexist_m",
				"duration_time + 40\n"));
		TEST_ASSERT_VAL("exported het_pmu_0 override metric",
			overlay_expect_file(overlay_root,
				"export_coexist/het_pmu_0/metrics/het_coexist_m",
				"duration_time + 10\n"));
		TEST_ASSERT_VAL("exported shared het_pmu wildcard metric",
			overlay_expect_file(overlay_root,
				"export_coexist/het_pmu/metrics/het_coexist_m",
				"duration_time + 20\n"));
	}

	test_pmu_put(sysfs_dir, pmu);
	*pmu_out = NULL;
	sysfs_dir[0] = '\0';

	/*
	 * 6. Stepping-specific full CPUID symlink takes precedence over base
	 * CPUID in the same layer without merging the coarser model tree.
	 */
	TEST_ASSERT_VAL("write stepping-event",
		overlay_write_file(overlay_root,
			"dir2/models/stepping1/perf-pmu-test/events/stepping-event",
			"krava01=2\n") == 0);
	TEST_ASSERT_VAL("symlink exact stepping CPUID",
		overlay_symlink(overlay_root,
			"dir2/cpus/GenuineTest-6-AA-1",
			"../models/stepping1") == 0);

	perf_config__exit();
	perf_pmus__destroy();

	pmu = test_pmu_get(sysfs_dir, sysfs_dir_sz);
	*pmu_out = pmu;
	TEST_ASSERT_VAL("test_pmu_get stepping", pmu != NULL);
	TEST_ASSERT_VAL("stepping-event present",
		perf_pmu__have_event(pmu, "stepping-event"));
	TEST_ASSERT_VAL("base-cpuid-event not merged when exact stepping matched",
		!perf_pmu__have_event(pmu, "base-cpuid-event"));

	return TEST_OK;
}

static int test__pmu_layer_overlay(struct test_suite *test __maybe_unused,
				   int subtest __maybe_unused)
{
	char overlay_root[PATH_MAX] = "/tmp/perf-pmu-layer-XXXXXX";
	char config_path[PATH_MAX] = "";
	char sysfs_dir[PATH_MAX] = "";
	char *orig_config = NULL, *orig_cpuid = NULL;
	const char *orig_exclusive = config_exclusive_filename;
	const char *env_val;
	struct perf_pmu *pmu = NULL;
	int ret = TEST_FAIL;

	env_val = getenv("PERF_CONFIG");
	if (env_val) {
		orig_config = strdup(env_val);
		if (!orig_config)
			return TEST_FAIL;
	}
	env_val = getenv("PERF_CPUID");
	if (env_val) {
		orig_cpuid = strdup(env_val);
		if (!orig_cpuid) {
			free(orig_config);
			return TEST_FAIL;
		}
	}

	if (mkdtemp(overlay_root)) {
		ret = run_pmu_layer_overlay_checks(overlay_root,
						   config_path, sizeof(config_path),
						   sysfs_dir, sizeof(sysfs_dir),
						   &pmu);
	} else {
		overlay_root[0] = '\0';
	}

	if (pmu) {
		test_pmu_put(sysfs_dir, pmu);
		pmu = NULL;
	}
	config_exclusive_filename = orig_exclusive;
	if (orig_config)
		setenv("PERF_CONFIG", orig_config, 1);
	else
		unsetenv("PERF_CONFIG");
	if (orig_cpuid)
		setenv("PERF_CPUID", orig_cpuid, 1);
	else
		unsetenv("PERF_CPUID");
	free(orig_config);
	free(orig_cpuid);
	perf_config__exit();
	perf_pmus__destroy();
	if (overlay_root[0])
		overlay_rm_rf_at(AT_FDCWD, overlay_root);
	return ret;
}

static struct test_case tests__pmu[] = {
	TEST_CASE("Parsing with PMU format directory", pmu_format),
	TEST_CASE("Parsing with PMU event", pmu_events),
	TEST_CASE("PMU event names", pmu_event_names),
	TEST_CASE("PMU name combining", name_len),
	TEST_CASE("PMU name comparison", name_cmp),
	TEST_CASE("PMU cmdline match", pmu_match),
	TEST_CASE("PMU config helpers", pmu_config_helpers),
	TEST_CASE("Layered PMU directory overlays", pmu_layer_overlay),
	{	.name = NULL, }
};

struct test_suite suite__pmu = {
	.desc = "Sysfs PMU tests",
	.test_cases = tests__pmu,
};
