// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/xattr.h>
#include <unistd.h>

#include "../../kselftest.h"

#define LARGE_VALUE_SIZE 65296
#define FILLER_VALUE_SIZE 32
#define TEST_COUNT 10

static const char large_name[] = "user.ext4-credit-large";
static const char small_name[] = "user.ext4-credit-small";
static const char target_name[] = "user.ext4-credit-target";
static const char filler_name[] = "user.ext4-credit-filler";

static void result(bool passed, const char *name)
{
	ksft_test_result(passed, "%s\n", name);
}

static bool xattr_matches(const char *path, const char *name,
			  char *buffer, const void *expected, size_t size)
{
	ssize_t len;

	errno = 0;
	len = getxattr(path, name, buffer, size);
	if (len < 0) {
		ksft_print_msg("getxattr(%s): %s\n", name, strerror(errno));
		return false;
	}
	return len == size && !memcmp(buffer, expected, size);
}

static int create_file(const char *path)
{
	int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
	int error;

	if (fd < 0)
		return -1;
	if (!close(fd))
		return 0;
	error = errno;
	errno = error;
	return -1;
}

static bool set_xattr(const char *path, const char *name,
		      const void *value, size_t size, int flags)
{
	errno = 0;
	if (!setxattr(path, name, value, size, flags))
		return true;
	ksft_print_msg("setxattr(%s): %s\n", name, strerror(errno));
	return false;
}

static void report_setup_error(const char *what, unsigned int skip_count)
{
	int saved_errno = errno;
	unsigned int i;

	ksft_test_result_error("setup %s: %s\n", what,
			       strerror(saved_errno));
	for (i = 0; i < skip_count; i++)
		ksft_test_result_skip("setup failed\n");
}

static bool prepare_shared_file(const char *path, const char *large_value,
				const char *filler, char target_value)
{
	return create_file(path) == 0 &&
	       set_xattr(path, target_name, &target_value, sizeof(target_value),
			 XATTR_CREATE) &&
	       set_xattr(path, filler_name, filler, FILLER_VALUE_SIZE,
			 XATTR_CREATE) &&
	       set_xattr(path, large_name, large_value, LARGE_VALUE_SIZE,
			 XATTR_CREATE);
}

static bool prepare_shared_block(const char *path_a, const char *path_b,
				 char *large_value, char *readback)
{
	char target_value = 0x11;
	char filler[FILLER_VALUE_SIZE];
	char target_readback;

	memset(filler, 0x6c, sizeof(filler));
	memset(large_value, 0x7e, LARGE_VALUE_SIZE);
	large_value[0] = 0x42;

	if (!prepare_shared_file(path_a, large_value, filler, target_value) ||
	    !prepare_shared_file(path_b, large_value, filler, target_value))
		return false;

	return xattr_matches(path_a, large_name, readback, large_value,
			     LARGE_VALUE_SIZE) &&
	       xattr_matches(path_b, large_name, readback, large_value,
			     LARGE_VALUE_SIZE) &&
	       xattr_matches(path_a, target_name, &target_readback,
			     &target_value, sizeof(target_value)) &&
	       xattr_matches(path_b, target_name, &target_readback,
			     &target_value, sizeof(target_value));
}

int main(int argc, char **argv)
{
	char path[4096], shared_a[4096], shared_b[4096];
	char *value = NULL, *expected = NULL, *readback = NULL;
	char target_new[64];
	static const char small_value[] = "small-xattr";
	char small_value_readback[sizeof(small_value)];
	char target_old = 0x11;
	int fd, path_len, shared_len;
	bool created = false, replaced = false, shared_ready = false;
	bool shared_replaced = false;
	int ret;

	ksft_print_header();
	ksft_set_plan(TEST_COUNT);
	if (argc != 2)
		ksft_exit_fail_msg("Usage: %s MOUNTPOINT\n", argv[0]);

	path_len = snprintf(path, sizeof(path), "%s/credit-test", argv[1]);
	shared_len = snprintf(shared_a, sizeof(shared_a), "%s/shared-a", argv[1]);
	if (path_len < 0 || (size_t)path_len >= sizeof(path) ||
	    shared_len < 0 || (size_t)shared_len >= sizeof(shared_a))
		ksft_exit_fail_msg("Mount path is too long\n");
	shared_len = snprintf(shared_b, sizeof(shared_b), "%s/shared-b", argv[1]);
	if (shared_len < 0 || (size_t)shared_len >= sizeof(shared_b))
		ksft_exit_fail_msg("Mount path is too long\n");

	fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
	if (fd < 0) {
		report_setup_error("create test file", TEST_COUNT - 1);
		ksft_finished();
	}
	if (close(fd) < 0) {
		report_setup_error("close test file", TEST_COUNT - 1);
		ksft_finished();
	}

	value = malloc(LARGE_VALUE_SIZE);
	expected = malloc(LARGE_VALUE_SIZE);
	readback = malloc(LARGE_VALUE_SIZE);
	if (!value || !expected || !readback) {
		report_setup_error("allocate xattr buffers", TEST_COUNT - 1);
		ksft_finished();
	}

	memset(value, 0x5a, LARGE_VALUE_SIZE);
	value[0] = 1;
	/* Exercise the original no-XATTR_CREATE credit-estimation path. */
	created = set_xattr(path, large_name, value, LARGE_VALUE_SIZE, 0);
	result(created, "large xattr creation");
	if (created) {
		result(xattr_matches(path, large_name, readback, value,
				     LARGE_VALUE_SIZE), "large xattr readback");

		memset(value, 0xa5, LARGE_VALUE_SIZE);
		value[0] = 2;
		replaced = set_xattr(path, large_name, value,
				     LARGE_VALUE_SIZE, XATTR_REPLACE);
		result(replaced, "large xattr replacement");
	} else {
		ksft_test_result_skip("readback needs the created xattr\n");
		ksft_test_result_skip("replacement needs the created xattr\n");
	}

	if (replaced) {
		result(xattr_matches(path, large_name, readback, value,
				     LARGE_VALUE_SIZE), "replacement readback");

		memcpy(expected, value, LARGE_VALUE_SIZE);
		memset(value, 0x3c, LARGE_VALUE_SIZE);
		value[0] = 3;
		errno = 0;
		ret = setxattr(path, large_name, value, LARGE_VALUE_SIZE,
			       XATTR_CREATE);
		result(ret < 0 && errno == EEXIST &&
		       xattr_matches(path, large_name, readback, expected,
				     LARGE_VALUE_SIZE),
		       "XATTR_CREATE rejection preserves the old value");
	} else {
		ksft_test_result_skip("replacement readback needs a successful replacement\n");
		ksft_test_result_skip("XATTR_CREATE check needs a successful replacement\n");
	}

	if (prepare_shared_block(shared_a, shared_b, value, readback)) {
		shared_ready = true;
		ksft_test_result_pass("shared external xattr block fixture\n");
	} else {
		report_setup_error("prepare shared xattr block", 2);
	}

	if (shared_ready) {
		memset(target_new, 0x22, sizeof(target_new));
		shared_replaced = set_xattr(shared_a, target_name, target_new,
					    sizeof(target_new), XATTR_REPLACE);
		result(shared_replaced,
		       "replace inode-body xattr with shared external block present");

		result(xattr_matches(shared_a, target_name, readback,
				     shared_replaced ? target_new : &target_old,
				     shared_replaced ? sizeof(target_new) :
				     sizeof(target_old)) &&
		       xattr_matches(shared_b, target_name, readback,
				     &target_old, sizeof(target_old)) &&
		       xattr_matches(shared_b, large_name, readback, value,
				     LARGE_VALUE_SIZE),
		       "xattr block clone preserves both files' values");
	} else {
		ksft_test_result_skip("shared-block replacement needs its fixture\n");
		ksft_test_result_skip("shared-block readback needs its fixture\n");
	}

	if (created) {
		ret = removexattr(path, large_name);
		result(ret == 0, "large xattr removal");
	} else {
		ksft_test_result_skip("removal needs the created xattr\n");
	}

	ret = setxattr(path, small_name, small_value, sizeof(small_value), 0);
	result(ret == 0 &&
	       getxattr(path, small_name, small_value_readback,
			sizeof(small_value_readback)) == sizeof(small_value) &&
	       !memcmp(small_value, small_value_readback, sizeof(small_value)) &&
	       removexattr(path, small_name) == 0,
	       "small user xattr round trip");

	free(readback);
	free(expected);
	free(value);
	ksft_finished();
}
