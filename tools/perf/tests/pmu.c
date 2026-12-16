// SPDX-License-Identifier: GPL-2.0
#include "cpumap.h"
#include "evlist.h"
#include "evsel.h"
#include "parse-events.h"
#include "pmu.h"
#include "pmus.h"
#include "tests.h"
#include "debug.h"
#include "fncache.h"
#include <api/fs/fs.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>

/**
 * test_pmu_put() - Remove a synthetic test PMU directory and optional PMU.
 * @dir: Temporary sysfs root directory created for the test PMU.
 * @pmu: Registered &struct perf_pmu to unlink and free, or %NULL if setup
 *       failed before registration.
 *
 * Return: %0 on success, or non-zero if cleanup failed.
 */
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

	if (pmu) {
		list_del(&pmu->list);
		perf_pmu__delete(pmu);
	}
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

/**
 * write_test_file() - Create and write a text file relative to a directory fd.
 * @dirfd: Open file descriptor for the parent directory.
 * @path: Relative path of the file to create under @dirfd.
 * @content: NUL-terminated string written to the file.
 *
 * Return: %0 on success, or %-1 on open/write failure.
 */
static int write_test_file(int dirfd, const char *path, const char *content)
{
	ssize_t len = strlen(content);
	int fd = openat(dirfd, path, O_WRONLY | O_CREAT, 0600);

	if (fd < 0)
		return -1;
	if (write(fd, content, len) < len) {
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

/**
 * test__pmu_topology_precedence() - Verify PMU formats/events override topology terms.
 * @test: Test suite descriptor (unused).
 * @subtest: Subtest index (unused).
 *
 * Creates two synthetic sysfs PMUs to verify that PMU sysfs format attributes
 * and event aliases named socket/core/node/die/cluster take precedence over
 * the built-in topology modifiers, and that topology filtering intersects with
 * an uncore PMU's cpumask.
 *
 * Return: %TEST_OK on success, %TEST_SKIP if no online CPUs exist, or
 *         %TEST_FAIL on failure.
 */
static int test__pmu_topology_precedence(struct test_suite *test __maybe_unused,
					 int subtest __maybe_unused)
{
	static const struct {
		const char *name;
		const char *value;
	} formats[] = {
		{ "socket", "config:0-3\n" },
		{ "core", "config:4-7\n" },
		{ "node", "config:8-11\n" },
		{ "die", "config:12-15\n" },
		{ "cluster", "config:16-19\n" },
		{ "event", "config:20-27\n" },
	};
	char dir1[PATH_MAX] = "", dir2[PATH_MAX] = "";
	char path[PATH_MAX], cpumask_buf[64], event_buf[256];
	struct perf_pmu *pmu1 = NULL, *pmu2 = NULL;
	struct perf_cpu_map *online = NULL;
	struct perf_cpu cpu0, cpu1 = { .cpu = -1 };
	struct evlist *evlist = NULL;
	struct evsel *evsel;
	struct parse_events_error err;
	struct parse_events_terms terms;
	struct perf_event_attr attr;
	int dirfd1 = -1, dirfd2 = -1;
	int socket0;
	int ret = TEST_FAIL;

	online = cpu_map__online();
	if (perf_cpu_map__is_empty(online)) {
		ret = TEST_SKIP;
		goto out;
	}
	cpu0 = perf_cpu_map__cpu(online, 0);
	if (perf_cpu_map__nr(online) >= 2)
		cpu1 = perf_cpu_map__cpu(online, 1);

	if (cpu1.cpu >= 0)
		snprintf(cpumask_buf, sizeof(cpumask_buf), "%d,%d\n", cpu0.cpu, cpu1.cpu);
	else
		snprintf(cpumask_buf, sizeof(cpumask_buf), "%d\n", cpu0.cpu);

	/*
	 * PMU 1: defines its own sysfs format terms named socket, core, node,
	 * die, cluster, plus parameterized events referencing core=? and node=?.
	 */
	scnprintf(dir1, sizeof(dir1), "/tmp/perf-pmu-topo1-XXXXXX");
	if (!mkdtemp(dir1)) {
		dir1[0] = '\0';
		goto out;
	}
	dirfd1 = open(dir1, O_DIRECTORY);
	if (dirfd1 < 0)
		goto out;
	if (mkdirat(dirfd1, "perf-topo-fmt", 0755) < 0 ||
	    mkdirat(dirfd1, "perf-topo-fmt/format", 0755) < 0 ||
	    mkdirat(dirfd1, "perf-topo-fmt/events", 0755) < 0 ||
	    write_test_file(dirfd1, "perf-topo-fmt/type", "9997\n") < 0 ||
	    write_test_file(dirfd1, "perf-topo-fmt/cpumask", cpumask_buf) < 0 ||
	    write_test_file(dirfd1, "perf-topo-fmt/events/param-core", "event=0x5,core=?\n") < 0 ||
	    write_test_file(dirfd1, "perf-topo-fmt/events/param-node", "event=0x6,node=?\n") < 0)
		goto out;

	for (size_t i = 0; i < ARRAY_SIZE(formats); i++) {
		scnprintf(path, sizeof(path), "perf-topo-fmt/format/%s", formats[i].name);
		if (write_test_file(dirfd1, path, formats[i].value) < 0)
			goto out;
	}

	pmu1 = perf_pmus__add_test_pmu(dirfd1, "perf-topo-fmt");
	if (!pmu1)
		goto out;

	/* Existing PMU format modifiers must not be shadowed by topology terms. */
	evlist = evlist__new();
	if (!evlist)
		goto out;
	parse_events_error__init(&err);
	if (parse_events(evlist, "perf-topo-fmt/socket=3,core=5,node=7,die=2,cluster=4/", &err)) {
		parse_events_error__print(&err, "perf-topo-fmt");
		parse_events_error__exit(&err);
		goto out;
	}
	parse_events_error__exit(&err);
	evsel = evlist__first(evlist);
	if (evsel->core.attr.config !=
	    (3ULL | (5ULL << 4) | (7ULL << 8) | (2ULL << 12) | (4ULL << 16))) {
		pr_debug("wrong format config %llx\n", evsel->core.attr.config);
		goto out;
	}
	if (!perf_cpu_map__equal(evsel->core.cpus, pmu1->cpus)) {
		pr_debug("pmu format terms should not filter cpumask\n");
		goto out;
	}
	evlist__put(evlist);
	evlist = NULL;

	/* Parameterized alias with core=? (like hv_24x7) and node=? (like arm-ccn). */
	evlist = evlist__new();
	if (!evlist)
		goto out;
	parse_events_error__init(&err);
	if (parse_events(evlist,
			 "perf-topo-fmt/param-core,core=9/,perf-topo-fmt/param-node,node=6/",
			 &err)) {
		parse_events_error__print(&err, "perf-topo-fmt param");
		parse_events_error__exit(&err);
		goto out;
	}
	parse_events_error__exit(&err);
	evsel = evlist__first(evlist);
	if (evsel->core.attr.config != ((0x5ULL << 20) | (9ULL << 4))) {
		pr_debug("wrong config %llx for param-core\n", evsel->core.attr.config);
		goto out;
	}
	if (!perf_cpu_map__equal(evsel->core.cpus, pmu1->cpus)) {
		pr_debug("param-core should not filter cpumask\n");
		goto out;
	}
	evsel = evsel__next(evsel);
	if (evsel->core.attr.config != ((0x6ULL << 20) | (6ULL << 8))) {
		pr_debug("wrong config %llx for param-node\n", evsel->core.attr.config);
		goto out;
	}
	if (!perf_cpu_map__equal(evsel->core.cpus, pmu1->cpus)) {
		pr_debug("param-node should not filter cpumask\n");
		goto out;
	}
	evlist__put(evlist);
	evlist = NULL;

	/* Direct perf_pmu__config_terms() also respects PMU formats over topology terms. */
	parse_events_terms__init(&terms);
	if (parse_events_terms(&terms, "socket=3,core=5,node=7")) {
		parse_events_terms__exit(&terms);
		goto out;
	}
	memset(&attr, 0, sizeof(attr));
	if (perf_pmu__config_terms(pmu1, &attr, &terms, /*zero=*/false,
				   /*apply_hardcoded=*/false, /*err=*/NULL)) {
		parse_events_terms__exit(&terms);
		goto out;
	}
	parse_events_terms__exit(&terms);
	if (attr.config != (3ULL | (5ULL << 4) | (7ULL << 8))) {
		pr_debug("wrong direct config_terms result %llx\n", attr.config);
		goto out;
	}

	/*
	 * PMU 2: does NOT have format/socket, HAS event named 'socket', and has
	 * a cpumask. Verify event alias 'socket' works alongside socket=<N>
	 * topology filtering (intersected with pmu->cpus).
	 */
	scnprintf(dir2, sizeof(dir2), "/tmp/perf-pmu-topo2-XXXXXX");
	if (!mkdtemp(dir2)) {
		dir2[0] = '\0';
		goto out;
	}
	dirfd2 = open(dir2, O_DIRECTORY);
	if (dirfd2 < 0)
		goto out;
	if (mkdirat(dirfd2, "perf-topo-uncore", 0755) < 0 ||
	    mkdirat(dirfd2, "perf-topo-uncore/format", 0755) < 0 ||
	    mkdirat(dirfd2, "perf-topo-uncore/events", 0755) < 0 ||
	    write_test_file(dirfd2, "perf-topo-uncore/type", "9996\n") < 0 ||
	    write_test_file(dirfd2, "perf-topo-uncore/cpumask", cpumask_buf) < 0 ||
	    write_test_file(dirfd2, "perf-topo-uncore/format/event", "config:0-7\n") < 0 ||
	    write_test_file(dirfd2, "perf-topo-uncore/events/socket", "event=0x42\n") < 0)
		goto out;

	pmu2 = perf_pmus__add_test_pmu(dirfd2, "perf-topo-uncore");
	if (!pmu2)
		goto out;

	/* Event alias named 'socket' works both bare and via event=socket. */
	evlist = evlist__new();
	if (!evlist)
		goto out;
	parse_events_error__init(&err);
	if (parse_events(evlist, "perf-topo-uncore/socket/,perf-topo-uncore/event=socket/", &err)) {
		parse_events_error__print(&err, "perf-topo-uncore/socket/");
		parse_events_error__exit(&err);
		goto out;
	}
	parse_events_error__exit(&err);
	evsel = evlist__first(evlist);
	if (evsel->core.attr.config != 0x42ULL) {
		pr_debug("wrong config %llx for bare socket event\n", evsel->core.attr.config);
		goto out;
	}
	evsel = evsel__next(evsel);
	if (evsel->core.attr.config != 0x42ULL) {
		pr_debug("wrong config %llx for event=socket\n", evsel->core.attr.config);
		goto out;
	}
	evlist__put(evlist);
	evlist = NULL;

	/* socket=<N> intersects pmu->cpus (does not expand to all socket CPUs). */
	socket0 = cpu__get_socket_id(cpu0);
	if (socket0 >= 0) {
		struct perf_cpu c;
		unsigned int idx;

		evlist = evlist__new();
		if (!evlist)
			goto out;
		snprintf(event_buf, sizeof(event_buf),
			 "perf-topo-uncore/socket,socket=%d/", socket0);
		parse_events_error__init(&err);
		if (parse_events(evlist, event_buf, &err)) {
			parse_events_error__print(&err, event_buf);
			parse_events_error__exit(&err);
			goto out;
		}
		parse_events_error__exit(&err);
		evsel = evlist__first(evlist);
		if (evsel->core.attr.config != 0x42ULL) {
			pr_debug("wrong config %llx for socket,socket=<N>\n",
				 evsel->core.attr.config);
			goto out;
		}
		if (!perf_cpu_map__has(evsel->core.cpus, cpu0)) {
			pr_debug("cpu0 should be in filtered cpumask\n");
			goto out;
		}
		perf_cpu_map__for_each_cpu_skip_any(c, idx, evsel->core.cpus) {
			if (!perf_cpu_map__has(pmu2->cpus, c) ||
			    cpu__get_socket_id(c) != socket0) {
				pr_debug("filtered cpu %d invalid for pmu2/socket %d\n",
					 c.cpu, socket0);
				goto out;
			}
		}
		evlist__put(evlist);
		evlist = NULL;
	}

	ret = TEST_OK;
out:
	evlist__put(evlist);
	if (dirfd2 >= 0)
		close(dirfd2);
	if (dirfd1 >= 0)
		close(dirfd1);
	if (dir2[0])
		test_pmu_put(dir2, pmu2);
	if (dir1[0])
		test_pmu_put(dir1, pmu1);
	perf_cpu_map__put(online);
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
	TEST_CASE("PMU topology modifier precedence", pmu_topology_precedence),
	{	.name = NULL, }
};

struct test_suite suite__pmu = {
	.desc = "Sysfs PMU tests",
	.test_cases = tests__pmu,
};
