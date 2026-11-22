// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/xattr.h>
#include <unistd.h>

#define LARGE_VALUE_SIZE 65296

static int fail(const char *what)
{
	fprintf(stderr, "FAIL: %s: %s\n", what, strerror(errno));
	return 1;
}

int main(int argc, char **argv)
{
	char path[4096];
	char *value, *readback;
	int path_len;
	static const char large_name[] = "security.ima";
	static const char small_name[] = "user.ext4-credit-test";
	static const char small_value[] = "small-xattr";
	char small_readback[sizeof(small_value)];

	if (argc != 2) {
		fprintf(stderr, "Usage: %s MOUNTPOINT\n", argv[0]);
		return 2;
	}
	path_len = snprintf(path, sizeof(path), "%s/credit-test", argv[1]);
	if (path_len < 0 || (size_t)path_len >= sizeof(path)) {
		fprintf(stderr, "Mount path is too long\n");
		return 2;
	}

	if (creat(path, 0600) < 0)
		return fail("create test file");

	value = malloc(LARGE_VALUE_SIZE);
	readback = malloc(LARGE_VALUE_SIZE);
	if (!value || !readback)
		return fail("allocate xattr buffers");
	memset(value, 0x5a, LARGE_VALUE_SIZE);
	value[0] = 1;

	if (setxattr(path, large_name, value, LARGE_VALUE_SIZE, 0) < 0)
		return fail("create large ea_inode xattr");
	if (getxattr(path, large_name, readback, LARGE_VALUE_SIZE) !=
	    LARGE_VALUE_SIZE || memcmp(value, readback, LARGE_VALUE_SIZE))
		return fail("verify newly created xattr");
	puts("PASS: large xattr creation and readback");

	value[0] = 2;
	errno = 0;
	if (setxattr(path, large_name, value, LARGE_VALUE_SIZE, XATTR_REPLACE) !=
	    -1 || errno != ENOSPC)
		return fail("oversized replacement should return ENOSPC");
	if (getxattr(path, large_name, readback, LARGE_VALUE_SIZE) !=
	    LARGE_VALUE_SIZE || readback[0] != 1)
		return fail("failed replacement changed the old value");
	puts("PASS: oversized replacement rejected without changing old value");

	errno = 0;
	if (setxattr(path, large_name, value, LARGE_VALUE_SIZE, XATTR_CREATE) !=
	    -1 || errno != EEXIST)
		return fail("XATTR_CREATE on existing name should return EEXIST");
	puts("PASS: XATTR_CREATE semantics");

	if (removexattr(path, large_name) < 0)
		return fail("remove large xattr");
	puts("PASS: large xattr removal");

	if (setxattr(path, small_name, small_value, sizeof(small_value), 0) < 0)
		return fail("create small user xattr");
	if (getxattr(path, small_name, small_readback, sizeof(small_readback)) !=
	    sizeof(small_value) ||
	    memcmp(small_value, small_readback, sizeof(small_value)))
		return fail("verify small user xattr");
	if (removexattr(path, small_name) < 0)
		return fail("remove small user xattr");
	puts("PASS: small user xattr create, readback, and removal");

	free(readback);
	free(value);
	return 0;
}
