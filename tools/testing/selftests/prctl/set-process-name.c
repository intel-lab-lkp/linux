// SPDX-License-Identifier: GPL-2.0
/*
 * This test covers the PR_SET_NAME functionality of prctl calls
 */

#include <errno.h>
#include <sys/prctl.h>
#include <string.h>

#include "kselftest_harness.h"

#ifndef PR_SET_EXT_NAME
# define PR_SET_EXT_NAME 17
# define PR_GET_EXT_NAME 18
#endif

#define CHANGE_NAME "changename"
#define LONG_NAME	"change_to_very_long_extended_name"
#define LONG_NAME_CAP	"change_to_very_"
#define EMPTY_NAME ""
#define TASK_COMM_LEN 16
#define TASK_COMM_EXT_LEN 64
#define MAX_PATH_LEN 50

int set_name(char *name)
{
	int res;

	res = prctl(PR_SET_NAME, name, NULL, NULL, NULL);

	if (res < 0)
		return -errno;
	return res;
}

int set_ext_name(char *name)
{
	int res;

	res = prctl(PR_SET_EXT_NAME, name, NULL, NULL, NULL);

	if (res < 0)
		return -errno;
	return res;
}

/*
 * Return 0 if strings match
 */
int check_is_name_correct(char *check_name)
{
	char name[TASK_COMM_LEN];
	int res;

	res = prctl(PR_GET_NAME, name, NULL, NULL, NULL);

	if (res < 0)
		return -errno;

	return strcmp(name, check_name);
}

/*
 * Return 0 if strings match
 */
int check_is_ext_name_correct(char *check_name)
{
	char name[TASK_COMM_EXT_LEN];
	int res;

	res = prctl(PR_GET_EXT_NAME, name, NULL, NULL, NULL);

	if (res < 0)
		return -errno;

	return strcmp(name, check_name);
}

int check_null_pointer(char *check_name)
{
	char *name = NULL;
	int res;

	res = prctl(PR_GET_NAME, name, NULL, NULL, NULL);

	return res;
}

int check_name(void)
{

	int pid;

	pid = getpid();
	FILE *fptr = NULL;
	char path[MAX_PATH_LEN] = {};
	char name[TASK_COMM_EXT_LEN] = {};
	char output[TASK_COMM_EXT_LEN] = {};
	int j;

	j = snprintf(path, MAX_PATH_LEN, "/proc/self/task/%d/comm", pid);
	fptr = fopen(path, "r");
	if (!fptr)
		return -EIO;

	fscanf(fptr, "%s", output);
	if (ferror(fptr))
		return -EIO;

	int res = prctl(PR_GET_NAME, name, NULL, NULL, NULL);

	if (res < 0)
		return -errno;

	return strcmp(output, name);
}

TEST(rename_process) {

	EXPECT_GE(set_name(CHANGE_NAME), 0);
	EXPECT_FALSE(check_is_name_correct(CHANGE_NAME));

	EXPECT_GE(set_name(EMPTY_NAME), 0);
	EXPECT_FALSE(check_is_name_correct(EMPTY_NAME));

	EXPECT_GE(set_name(CHANGE_NAME), 0);
	EXPECT_LT(check_null_pointer(CHANGE_NAME), 0);

	EXPECT_FALSE(check_name());
}

TEST(ext_process_name) {
	char longer_name[TASK_COMM_EXT_LEN + 8];
	char longer_name_cap[TASK_COMM_EXT_LEN];
	int res;

	/* Probe for support; skip if the kernel lacks PR_SET_EXT_NAME */
	res = set_ext_name(LONG_NAME);
	if (res == -EINVAL)
		SKIP(return, "PR_SET_EXT_NAME not supported by this kernel");
	EXPECT_GE(res, 0);

	EXPECT_FALSE(check_is_ext_name_correct(LONG_NAME));
	EXPECT_FALSE(check_is_name_correct(LONG_NAME_CAP));
	EXPECT_FALSE(check_name());

	/* PR_SET_NAME truncates to TASK_COMM_LEN and clears the tail */
	EXPECT_GE(set_name(CHANGE_NAME), 0);
	EXPECT_FALSE(check_is_ext_name_correct(CHANGE_NAME));

	/* Names longer than TASK_COMM_EXT_LEN - 1 are truncated */
	memset(longer_name, 'a', sizeof(longer_name) - 1);
	longer_name[sizeof(longer_name) - 1] = '\0';
	memcpy(longer_name_cap, longer_name, TASK_COMM_EXT_LEN - 1);
	longer_name_cap[TASK_COMM_EXT_LEN - 1] = '\0';

	EXPECT_GE(set_ext_name(longer_name), 0);
	EXPECT_FALSE(check_is_ext_name_correct(longer_name_cap));

	/* Reserved arguments must be zero */
	res = prctl(PR_SET_EXT_NAME, LONG_NAME, 1, NULL, NULL);
	EXPECT_EQ(res, -1);
	EXPECT_EQ(errno, EINVAL);

	res = prctl(PR_GET_EXT_NAME, longer_name_cap, 1, NULL, NULL);
	EXPECT_EQ(res, -1);
	EXPECT_EQ(errno, EINVAL);

	/* NULL pointers fault */
	res = prctl(PR_SET_EXT_NAME, NULL, NULL, NULL, NULL);
	EXPECT_EQ(res, -1);
	EXPECT_EQ(errno, EFAULT);

	res = prctl(PR_GET_EXT_NAME, NULL, NULL, NULL, NULL);
	EXPECT_EQ(res, -1);
	EXPECT_EQ(errno, EFAULT);

	/* leave a short name behind for subsequent tests */
	EXPECT_GE(set_name(CHANGE_NAME), 0);
}

TEST_HARNESS_MAIN
