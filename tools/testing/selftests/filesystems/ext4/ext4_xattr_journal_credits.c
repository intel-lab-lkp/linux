// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/xattr.h>
#include <unistd.h>

#include "../../kselftest.h"

#define LARGE_VALUE_SIZE 65296
#define OVERSIZED_VALUE_SIZE 65537

int main(int argc, char **argv)
{
	char path[4096];
	char *value = NULL;
	char *readback = NULL;
	int fd = -1;
	int path_len;
	int saved_errno = 0;
	const char *failed_test = NULL;
	static const char large_name[] = "user.ext4-credit-test";
	static const char small_name[] = "user.ext4-credit-small";
	static const char small_value[] = "small-xattr";
	char small_readback[sizeof(small_value)];

	ksft_print_header();
	ksft_set_plan(8);
	if (argc != 2)
		ksft_exit_fail_msg("Usage: %s MOUNTPOINT\n", argv[0]);

	path_len = snprintf(path, sizeof(path), "%s/credit-test", argv[1]);
	if (path_len < 0 || (size_t)path_len >= sizeof(path))
		ksft_exit_fail_msg("Mount path is too long\n");

	fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
	if (fd < 0) {
		failed_test = "create test file";
		saved_errno = errno;
		goto out;
	}
	if (close(fd) < 0) {
		fd = -1;
		failed_test = "close test file";
		saved_errno = errno;
		goto out;
	}
	fd = -1;

	value = malloc(OVERSIZED_VALUE_SIZE);
	readback = malloc(LARGE_VALUE_SIZE);
	if (!value || !readback) {
		failed_test = "allocate xattr buffers";
		saved_errno = errno;
		goto out;
	}
	memset(value, 0x5a, LARGE_VALUE_SIZE);
	value[0] = 1;

	if (setxattr(path, large_name, value, LARGE_VALUE_SIZE, 0) < 0) {
		failed_test = "create large ea_inode xattr";
		saved_errno = errno;
		goto out;
	}
	ksft_test_result_pass("large xattr creation\n");

	if (getxattr(path, large_name, readback, LARGE_VALUE_SIZE) !=
	    LARGE_VALUE_SIZE || memcmp(value, readback, LARGE_VALUE_SIZE)) {
		failed_test = "verify newly created xattr";
		saved_errno = errno;
		goto out;
	}
	ksft_test_result_pass("large xattr readback\n");

	memset(value, 0xa5, LARGE_VALUE_SIZE);
	value[0] = 2;
	if (setxattr(path, large_name, value, LARGE_VALUE_SIZE, XATTR_REPLACE) < 0) {
		failed_test = "replace large ea_inode xattr";
		saved_errno = errno;
		goto out;
	}
	ksft_test_result_pass("large xattr replacement\n");

	if (getxattr(path, large_name, readback, LARGE_VALUE_SIZE) !=
	    LARGE_VALUE_SIZE || memcmp(value, readback, LARGE_VALUE_SIZE)) {
		failed_test = "verify replaced xattr";
		saved_errno = errno;
		goto out;
	}
	ksft_test_result_pass("replacement readback\n");

	errno = 0;
	if (setxattr(path, large_name, value, LARGE_VALUE_SIZE, XATTR_CREATE) !=
	    -1 || errno != EEXIST) {
		failed_test = "XATTR_CREATE on an existing name should return EEXIST";
		saved_errno = errno;
		goto out;
	}
	ksft_test_result_pass("XATTR_CREATE semantics\n");

	errno = 0;
	if (setxattr(path, large_name, value, OVERSIZED_VALUE_SIZE,
		     XATTR_REPLACE) != -1 || errno != E2BIG) {
		failed_test = "oversized replacement should return E2BIG";
		saved_errno = errno;
		goto out;
	}
	if (getxattr(path, large_name, readback, LARGE_VALUE_SIZE) !=
	    LARGE_VALUE_SIZE || memcmp(value, readback, LARGE_VALUE_SIZE)) {
		failed_test = "oversized replacement changed the old value";
		saved_errno = errno;
		goto out;
	}
	ksft_test_result_pass("oversized replacement rejected without changing value\n");

	if (removexattr(path, large_name) < 0) {
		failed_test = "remove large xattr";
		saved_errno = errno;
		goto out;
	}
	ksft_test_result_pass("large xattr removal\n");

	if (setxattr(path, small_name, small_value, sizeof(small_value), 0) < 0 ||
	    getxattr(path, small_name, small_readback, sizeof(small_readback)) !=
		    sizeof(small_value) ||
	    memcmp(small_value, small_readback, sizeof(small_value)) ||
	    removexattr(path, small_name) < 0) {
		failed_test = "small user xattr round trip";
		saved_errno = errno;
		goto out;
	}
	ksft_test_result_pass("small user xattr round trip\n");

out:
	if (fd >= 0)
		close(fd);
	free(readback);
	free(value);
	if (failed_test)
		ksft_exit_fail_msg("%s: %s\n", failed_test,
				   strerror(saved_errno));
	ksft_finished();
}
