// SPDX-License-Identifier: GPL-2.0
#include <limits.h>

#include "resctrl.h"

#define POLICY_CACHE	RESCTRL_PATH "/policies/cache"
#define POLICY_SECOND	RESCTRL_PATH "/policies/secondary"
#define POLICY_OVERLAP	RESCTRL_PATH "/policies/overlap"
#define POLICY_TEMP	RESCTRL_PATH "/policies/temp"
#define GROUP_A		RESCTRL_PATH "/policy_groups/a"
#define GROUP_B		RESCTRL_PATH "/policy_groups/b"
#define LEGACY_GROUP	RESCTRL_PATH "/legacy"

struct policy_setting {
	char resource[3];
	unsigned int domain;
	unsigned long value;
};

static int read_settings(const char *group, struct policy_setting **settings,
			 size_t *count)
{
	char path[PATH_MAX], *line = NULL;
	size_t len = 0;
	FILE *fp;
	int ret = 0;

	snprintf(path, sizeof(path), "%s/schemata", group);
	fp = fopen(path, "r");
	if (!fp)
		return -errno;

	while (getline(&line, &len, fp) > 0) {
		char *fields = line, *resource, *field;
		bool bandwidth;

		resource = strsep(&fields, ":");
		while (isspace((unsigned char)*resource))
			resource++;
		bandwidth = !strcmp(resource, "MB");
		if (!bandwidth && strcmp(resource, "L2") && strcmp(resource, "L3"))
			continue;

		while ((field = strsep(&fields, ";\n"))) {
			struct policy_setting setting;
			struct policy_setting *next;
			const char *fmt = bandwidth ? "%u=%lu" : "%u=%lx";

			if (sscanf(field, fmt, &setting.domain, &setting.value) != 2)
				continue;
			snprintf(setting.resource, sizeof(setting.resource), "%s", resource);
			next = realloc(*settings, (*count + 1) * sizeof(*next));
			if (!next) {
				ret = -ENOMEM;
				goto out;
			}
			*settings = next;
			(*settings)[(*count)++] = setting;
		}
	}
	if (ferror(fp))
		ret = -EIO;
out:
	free(line);
	fclose(fp);
	return ret;
}

static int write_setting(const char *group, const struct policy_setting *setting,
			 unsigned long value)
{
	char path[PATH_MAX], buf[64];
	const char *fmt = !strcmp(setting->resource, "MB") ?
			  "%s:%u=%lu\n" : "%s:%u=%lx\n";

	snprintf(path, sizeof(path), "%s/schemata", group);
	snprintf(buf, sizeof(buf), fmt, setting->resource, setting->domain, value);
	return resctrl_write_file(path, buf);
}

static bool same_setting(const struct policy_setting *a, const struct policy_setting *b)
{
	return a->domain == b->domain && !strcmp(a->resource, b->resource);
}

static bool expect_setting(const char *group, const struct policy_setting *setting,
			   unsigned long expected)
{
	struct policy_setting *actual = NULL;
	size_t count = 0, i;
	bool match = false;

	if (!read_settings(group, &actual, &count)) {
		for (i = 0; i < count; i++) {
			if (!same_setting(setting, &actual[i]))
				continue;
			match = actual[i].value == expected;
			break;
		}
	}
	free(actual);
	if (!match)
		ksft_print_msg("%s: unexpected value for %s:%u\n",
			       group, setting->resource, setting->domain);
	return match;
}

static int pick_setting(const char *policy, const struct policy_setting *settings,
			size_t count, const struct policy_setting *exclude,
			bool bandwidth, struct policy_setting *selected,
			unsigned long *value)
{
	size_t i;

	for (i = 0; i < count; i++) {
		const struct policy_setting *s = &settings[i];
		unsigned long candidate;
		unsigned int step;
		int ret;

		if (bandwidth != !strcmp(s->resource, "MB") ||
		    (exclude && same_setting(exclude, s)))
			continue;

		if (bandwidth) {
			unsigned int min_bw;

			if (resource_info_unsigned_get("MB", "bandwidth_gran", &step))
				return -EIO;
			if (!step || s->value < step)
				continue;
			candidate = s->value - step;
			if (resource_info_unsigned_get("MB", "min_bandwidth", &min_bw))
				return -EIO;
			if (candidate < min_bw)
				continue;
		} else {
			if (resource_info_unsigned_get(s->resource, "min_cbm_bits", &step))
				return -EIO;
			/* Keep the test allocation nonempty when zero bits are allowed. */
			if (!step)
				step = 1;
			if (step >= sizeof(candidate) * CHAR_BIT || !s->value)
				continue;
			candidate = create_bit_mask(__builtin_ctzl(s->value), step);
			if (candidate == s->value || (candidate & s->value) != candidate)
				continue;
		}
		ret = write_setting(policy, s, candidate);
		if (ret == -EOPNOTSUPP || ret == -EINVAL)
			continue;
		if (ret)
			return ret;
		*selected = *s;
		*value = candidate;
		return 0;
	}
	return -EOPNOTSUPP;
}

static bool expect_text(const char *path, const char *expected)
{
	char line[128];
	FILE *fp = fopen(path, "r");
	bool match;

	if (!fp)
		return false;
	match = fgets(line, sizeof(line), fp) && !strcmp(line, expected);
	fclose(fp);
	if (!match)
		ksft_print_msg("%s: expected %s", path, expected);
	return match;
}

static bool root_has_test_task(void)
{
	FILE *fp = fopen(RESCTRL_PATH "/tasks", "r");
	int pid;
	bool found = false;

	if (!fp)
		return false;
	while (fscanf(fp, "%d", &pid) == 1) {
		if (pid == getpid()) {
			found = true;
			break;
		}
	}
	fclose(fp);
	return found;
}

static bool policy_feature_check(const struct resctrl_test *test)
{
	return !access(RESCTRL_PATH "/policies", F_OK);
}

static int run_policy_test(const struct resctrl_test *test,
			   const struct user_params *uparams)
{
	struct policy_setting *settings = NULL, cache, second;
	unsigned long cache_val, second_val, wanted;
	size_t count = 0;
	int ret;

	if (mkdir(POLICY_CACHE, 0755) || mkdir(POLICY_SECOND, 0755) ||
	    mkdir(POLICY_OVERLAP, 0755))
		return -errno;

	ret = read_settings(RESCTRL_PATH, &settings, &count);
	if (!ret)
		ret = pick_setting(POLICY_CACHE, settings, count, NULL, false,
				   &cache, &cache_val);
	if (!ret) {
		ret = pick_setting(POLICY_SECOND, settings, count, &cache, true,
				   &second, &second_val);
		if (ret == -EOPNOTSUPP)
			ret = pick_setting(POLICY_SECOND, settings, count, &cache, false,
					   &second, &second_val);
	}
	free(settings);
	if (ret == -EOPNOTSUPP)
		return KSFT_SKIP;
	if (ret)
		return ret;

	if (resctrl_write_file(POLICY_CACHE "/schemata", "bad\n") != -EINVAL ||
	    mkdir(POLICY_TEMP, 0755) || !expect_text(INFO_PATH "/last_cmd_status", "ok\n") ||
	    resctrl_write_file(POLICY_CACHE "/schemata", "bad\n") != -EINVAL ||
	    rmdir(POLICY_TEMP) || !expect_text(INFO_PATH "/last_cmd_status", "ok\n"))
		return -EIO;

	if (mkdir(GROUP_A, 0755) || mkdir(GROUP_B, 0755))
		return errno == ENOSPC ? KSFT_SKIP : -errno;
	if (!expect_text(GROUP_A "/policy", "default\n") ||
	    !expect_text(GROUP_B "/policy", "default\n"))
		return -EIO;

	ret = resctrl_write_file(GROUP_A "/policy", "cache secondary\n");
	if (!ret)
		ret = resctrl_write_file(GROUP_B "/policy", "cache\n");
	if (ret)
		return ret == -ENOSPC ? KSFT_SKIP : ret;

	if (!expect_setting(GROUP_A, &cache, cache_val) ||
	    !expect_setting(GROUP_B, &cache, cache_val) ||
	    !expect_setting(GROUP_A, &second, second_val) ||
	    !expect_setting(GROUP_B, &second, second.value))
		return -EIO;

	if (write_setting(POLICY_OVERLAP, &cache, cache.value) ||
	    resctrl_write_file(GROUP_A "/policy", "cache overlap\n") != -EINVAL ||
	    !expect_text(GROUP_A "/policy", "cache secondary\n"))
		return -EIO;
	if (rmdir(POLICY_CACHE) != -1 || errno != EBUSY)
		return -EIO;

	wanted = cache.value;
	ret = write_setting(POLICY_CACHE, &cache, cache.value);
	if (ret == -ENOSPC) {
		if (!expect_text(INFO_PATH "/last_cmd_status",
				 "No free hardware policy entries\n"))
			return -EIO;
		wanted = cache_val;
	} else if (ret) {
		return ret;
	}
	if (!expect_setting(GROUP_A, &cache, wanted) ||
	    !expect_setting(GROUP_B, &cache, wanted))
		return -EIO;

	if (resctrl_write_file(GROUP_A "/policy", "default\n") ||
	    !expect_text(GROUP_A "/policy", "default\n") ||
	    !expect_setting(GROUP_A, &cache, cache.value) ||
	    !expect_setting(GROUP_A, &second, second.value))
		return -EIO;

	if (!mkdir(LEGACY_GROUP, 0755)) {
		if (write_setting(LEGACY_GROUP, &cache, cache_val) ||
		    !expect_setting(LEGACY_GROUP, &cache, cache_val) ||
		    !expect_setting(GROUP_A, &cache, cache.value) ||
		    rmdir(LEGACY_GROUP))
			return -EIO;
	} else if (errno != ENOSPC) {
		return -errno;
	}

	if (resctrl_write_file(GROUP_A "/tasks", "0\n") ||
	    rmdir(GROUP_A) || !root_has_test_task() || rmdir(GROUP_B) ||
	    rmdir(POLICY_CACHE) || rmdir(POLICY_SECOND) || rmdir(POLICY_OVERLAP))
		return -EIO;
	return 0;
}

struct resctrl_test policy_test = {
	.name = "policy",
	.mount_options = "policy",
	.feature_check = policy_feature_check,
	.run_test = run_policy_test,
};
