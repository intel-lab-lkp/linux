// SPDX-License-Identifier: GPL-2.0
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <linux/kernel.h>
#include <linux/types.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/resource.h>
#include <api/fs/fs.h>
#include "dso.h"
#include "dsos.h"
#include "machine.h"
#include "symbol.h"
#include "symbol_conf.h"
#include "tests.h"
#include "debug.h"

static char *test_file(int size)
{
#define TEMPL "/tmp/perf-test-XXXXXX"
	static char buf_templ[sizeof(TEMPL)];
	char *templ = buf_templ;
	int fd, i;
	unsigned char *buf;

	strcpy(buf_templ, TEMPL);
#undef TEMPL

	fd = mkstemp(templ);
	if (fd < 0) {
		perror("mkstemp failed");
		return NULL;
	}

	buf = malloc(size);
	if (!buf) {
		close(fd);
		return NULL;
	}

	for (i = 0; i < size; i++)
		buf[i] = (unsigned char) ((int) i % 10);

	if (size != write(fd, buf, size))
		templ = NULL;

	free(buf);
	close(fd);
	return templ;
}

#define TEST_FILE_SIZE (DSO__DATA_CACHE_SIZE * 20)

struct test_data_offset {
	off_t offset;
	u8 data[10];
	int size;
};

static struct test_data_offset offsets[] = {
	/* Fill first cache page. */
	{
		.offset = 10,
		.data   = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 },
		.size   = 10,
	},
	/* Read first cache page. */
	{
		.offset = 10,
		.data   = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 },
		.size   = 10,
	},
	/* Fill cache boundary pages. */
	{
		.offset = DSO__DATA_CACHE_SIZE - DSO__DATA_CACHE_SIZE % 10,
		.data   = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 },
		.size   = 10,
	},
	/* Read cache boundary pages. */
	{
		.offset = DSO__DATA_CACHE_SIZE - DSO__DATA_CACHE_SIZE % 10,
		.data   = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 },
		.size   = 10,
	},
	/* Fill final cache page. */
	{
		.offset = TEST_FILE_SIZE - 10,
		.data   = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 },
		.size   = 10,
	},
	/* Read final cache page. */
	{
		.offset = TEST_FILE_SIZE - 10,
		.data   = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 },
		.size   = 10,
	},
	/* Read final cache page. */
	{
		.offset = TEST_FILE_SIZE - 3,
		.data   = { 7, 8, 9, 0, 0, 0, 0, 0, 0, 0 },
		.size   = 3,
	},
};

/* move it from util/dso.c for compatibility */
static int dso__data_fd(struct dso *dso, struct machine *machine)
{
	int fd = -1;

	if (dso__data_get_fd(dso, machine, dso__find_binary_type(dso), &fd))
		dso__data_put_fd(dso);

	return fd;
}

static void dsos__delete(struct dsos *dsos)
{
	down_write(&dsos->lock);
	for (unsigned int i = 0; i < dsos->cnt; i++) {
		struct dso *dso = dsos->dsos[i];

		dso__data_close(dso);
		unlink(dso__name(dso));
	}
	up_write(&dsos->lock);
	dsos__exit(dsos);
}

static int test__dso_data(struct test_suite *test __maybe_unused, int subtest __maybe_unused)
{
	struct machine machine;
	struct dso *dso;
	char *file = test_file(TEST_FILE_SIZE);
	size_t i;

	TEST_ASSERT_VAL("No test file", file);

	memset(&machine, 0, sizeof(machine));
	dsos__init(&machine.dsos);

	dso = dso__new(file);
	TEST_ASSERT_VAL("Failed to get dso", dso);
	/* override the binary type for dso data access */
	dso__set_binary_type(dso, DSO_BINARY_TYPE__SYSTEM_PATH_DSO);
	dso__set_bintype_searched(dso);
	TEST_ASSERT_VAL("Failed to add dso", !dsos__add(&machine.dsos, dso));
	TEST_ASSERT_VAL("Failed to access to dso",
			dso__data_fd(dso, &machine) >= 0);

	/* Basic 10 bytes tests. */
	for (i = 0; i < ARRAY_SIZE(offsets); i++) {
		struct test_data_offset *data = &offsets[i];
		ssize_t size;
		u8 buf[10];

		memset(buf, 0, 10);
		size = dso__data_read_offset(dso, &machine,
					     dso__find_binary_type(dso),
					     data->offset, buf, 10);

		TEST_ASSERT_VAL("Wrong size", size == data->size);
		TEST_ASSERT_VAL("Wrong data", !memcmp(buf, data->data, 10));
	}

	/* Read cross multiple cache pages. */
	{
		ssize_t size;
		int c;
		u8 *buf;

		buf = malloc(TEST_FILE_SIZE);
		TEST_ASSERT_VAL("ENOMEM\n", buf);

		/* First iteration to fill caches, second one to read them. */
		for (c = 0; c < 2; c++) {
			memset(buf, 0, TEST_FILE_SIZE);
			size = dso__data_read_offset(dso, &machine,
						     dso__find_binary_type(dso),
						     10, buf, TEST_FILE_SIZE);

			TEST_ASSERT_VAL("Wrong size",
				size == (TEST_FILE_SIZE - 10));

			for (i = 0; i < (size_t)size; i++)
				TEST_ASSERT_VAL("Wrong data",
					buf[i] == (i % 10));
		}

		free(buf);
	}

	dso__put(dso);
	dsos__delete(&machine.dsos);
	unlink(file);
	return 0;
}

static long open_files_cnt(void)
{
	char path[PATH_MAX];
	struct dirent *dent;
	DIR *dir;
	long nr = 0;

	scnprintf(path, PATH_MAX, "%s/self/fd", procfs__mountpoint());
	pr_debug("fd path: %s\n", path);

	dir = opendir(path);
	TEST_ASSERT_VAL("failed to open fd directory", dir);

	while ((dent = readdir(dir)) != NULL) {
		if (!strcmp(dent->d_name, ".") ||
		    !strcmp(dent->d_name, ".."))
			continue;

		nr++;
	}

	closedir(dir);
	return nr - 1;
}

static int dsos__create(int cnt, int size, struct dsos *dsos)
{
	int i;

	dsos__init(dsos);

	for (i = 0; i < cnt; i++) {
		struct dso *dso;
		char *file = test_file(size);

		TEST_ASSERT_VAL("failed to get dso file", file);
		dso = dso__new(file);
		TEST_ASSERT_VAL("failed to get dso", dso);
		/* override the binary type for dso data access */
		dso__set_binary_type(dso, DSO_BINARY_TYPE__SYSTEM_PATH_DSO);
		dso__set_bintype_searched(dso);
		TEST_ASSERT_VAL("failed to add dso", !dsos__add(dsos, dso));
		dso__put(dso);
	}

	return 0;
}

static int set_fd_limit(int n)
{
	struct rlimit rlim;

	if (getrlimit(RLIMIT_NOFILE, &rlim))
		return -1;

	pr_debug("file limit %ld, new %d\n", (long) rlim.rlim_cur, n);

	rlim.rlim_cur = n;
	return setrlimit(RLIMIT_NOFILE, &rlim);
}

static int test__dso_data_cache(struct test_suite *test __maybe_unused, int subtest __maybe_unused)
	__context_unsafe(/* single-threaded test */)
{
	struct machine machine;
	long nr_end, nr = open_files_cnt();
	int dso_cnt, limit, i, fd;

	/* Rest the internal dso open counter limit. */
	reset_fd_limit();

	memset(&machine, 0, sizeof(machine));

	/* set as system limit */
	limit = nr * 4;
	TEST_ASSERT_VAL("failed to set file limit", !set_fd_limit(limit));

	/* and this is now our dso open FDs limit */
	dso_cnt = limit / 2;
	TEST_ASSERT_VAL("failed to create dsos\n",
			!dsos__create(dso_cnt, TEST_FILE_SIZE, &machine.dsos));

	for (i = 0; i < (dso_cnt - 1); i++) {
		struct dso *dso = machine.dsos.dsos[i];

		/*
		 * Open dsos via dso__data_fd(), it opens the data
		 * file and keep it open (unless open file limit).
		 */
		fd = dso__data_fd(dso, &machine);
		TEST_ASSERT_VAL("failed to get fd", fd > 0);

		if (i % 2) {
			#define BUFSIZE 10
			u8 buf[BUFSIZE];
			ssize_t n;

			n = dso__data_read_offset(dso, &machine,
						  dso__find_binary_type(dso),
						  0, buf, BUFSIZE);
			TEST_ASSERT_VAL("failed to read dso", n == BUFSIZE);
		}
	}

	/* verify the first one is already open */
	TEST_ASSERT_VAL("dsos[0] is not open",
			dso__data_is_open(machine.dsos.dsos[0], DSO_BINARY_TYPE__SYSTEM_PATH_DSO));

	/* open +1 dso to reach the allowed limit */
	fd = dso__data_fd(machine.dsos.dsos[i], &machine);
	TEST_ASSERT_VAL("failed to get fd", fd > 0);

	/* should force the first one to be closed */
	TEST_ASSERT_VAL("failed to close dsos[0]",
			!dso__data_is_open(machine.dsos.dsos[0], DSO_BINARY_TYPE__SYSTEM_PATH_DSO));

	/* cleanup everything */
	dsos__delete(&machine.dsos);

	/* Make sure we did not leak any file descriptor. */
	nr_end = open_files_cnt();
	pr_debug("nr start %ld, nr stop %ld\n", nr, nr_end);
	TEST_ASSERT_VAL("failed leaking files", nr == nr_end);
	return 0;
}

static long new_limit(int count)
{
	int fd = open("/dev/null", O_RDONLY);
	long ret = fd;
	if (count > 0)
		ret = new_limit(--count);
	close(fd);
	return ret;
}

static int test__dso_data_reopen(struct test_suite *test __maybe_unused, int subtest __maybe_unused)
	__context_unsafe(/* single-threaded test */)
{
	struct machine machine;
	long nr_end, nr = open_files_cnt(), lim = new_limit(3);
	int fd, fd_extra;

#define dso_0 (machine.dsos.dsos[0])
#define dso_1 (machine.dsos.dsos[1])
#define dso_2 (machine.dsos.dsos[2])

	/* Rest the internal dso open counter limit. */
	reset_fd_limit();

	memset(&machine, 0, sizeof(machine));

	/*
	 * Test scenario:
	 * - create 3 dso objects
	 * - set process file descriptor limit to current
	 *   files count + 3
	 * - test that the first dso gets closed when we
	 *   reach the files count limit
	 */

	/* Make sure we are able to open 3 fds anyway */
	TEST_ASSERT_VAL("failed to set file limit",
			!set_fd_limit((lim)));

	TEST_ASSERT_VAL("failed to create dsos\n",
			!dsos__create(3, TEST_FILE_SIZE, &machine.dsos));

	/* open dso_0 */
	fd = dso__data_fd(dso_0, &machine);
	TEST_ASSERT_VAL("failed to get fd", fd > 0);

	/* open dso_1 */
	fd = dso__data_fd(dso_1, &machine);
	TEST_ASSERT_VAL("failed to get fd", fd > 0);

	/*
	 * open extra file descriptor and we just
	 * reached the files count limit
	 */
	fd_extra = open("/dev/null", O_RDONLY);
	TEST_ASSERT_VAL("failed to open extra fd", fd_extra > 0);

	/* open dso_2 */
	fd = dso__data_fd(dso_2, &machine);
	TEST_ASSERT_VAL("failed to get fd", fd > 0);

	/*
	 * dso_0 should get closed, because we reached
	 * the file descriptor limit
	 */
	TEST_ASSERT_VAL("failed to close dso_0",
			!dso__data_is_open(dso_0, DSO_BINARY_TYPE__SYSTEM_PATH_DSO));

	/* open dso_0 */
	fd = dso__data_fd(dso_0, &machine);
	TEST_ASSERT_VAL("failed to get fd", fd > 0);

	/*
	 * dso_1 should get closed, because we reached
	 * the file descriptor limit
	 */
	TEST_ASSERT_VAL("failed to close dso_1",
			!dso__data_is_open(dso_1, DSO_BINARY_TYPE__SYSTEM_PATH_DSO));

	/* cleanup everything */
	close(fd_extra);
	dsos__delete(&machine.dsos);

	/* Make sure we did not leak any file descriptor. */
	nr_end = open_files_cnt();
	pr_debug("nr start %ld, nr stop %ld\n", nr, nr_end);
	TEST_ASSERT_VAL("failed leaking files", nr == nr_end);
	return 0;
}


static int write_test_file(const char *path, size_t size, u8 seed)
{
	u8 *buf;
	int fd;
	ssize_t n;

	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return -1;

	buf = malloc(size);
	if (!buf) {
		close(fd);
		return -1;
	}

	for (size_t i = 0; i < size; i++)
		buf[i] = (u8)((i + seed) % 251);

	n = write(fd, buf, size);
	free(buf);
	close(fd);
	return n == (ssize_t)size ? 0 : -1;
}

static int create_symfs_dirs(const char *symfs)
{
	char path[PATH_MAX];
	const char *const subdirs[] = {
		"bin",
		"usr",
		"usr/lib",
		"usr/lib/debug",
		"usr/lib/debug/bin",
	};

	for (size_t i = 0; i < ARRAY_SIZE(subdirs); i++) {
		scnprintf(path, sizeof(path), "%s/%s", symfs, subdirs[i]);
		if (mkdir(path, 0700) && errno != EEXIST)
			return -1;
	}
	return 0;
}

static void remove_symfs_dirs(const char *symfs)
{
	char path[PATH_MAX];
	const char *const subdirs[] = {
		"usr/lib/debug/bin",
		"usr/lib/debug",
		"usr/lib",
		"usr",
		"bin",
	};

	for (size_t i = 0; i < ARRAY_SIZE(subdirs); i++) {
		scnprintf(path, sizeof(path), "%s/%s", symfs, subdirs[i]);
		rmdir(path);
	}
	rmdir(symfs);
}

static int test__dso_data_multi_type(struct test_suite *test __maybe_unused,
				     int subtest __maybe_unused)
{
	char symfs[] = "/tmp/perf-test-symfs-XXXXXX";
	char bin_path[PATH_MAX], dbg_path[PATH_MAX];
	const char *saved_symfs = symbol_conf.symfs;
	struct machine machine;
	struct rlimit saved_rlim;
	struct dso *dso = NULL;
	long nr_end, nr = open_files_cnt();
	size_t bin_size = TEST_FILE_SIZE;
	size_t dbg_size = TEST_FILE_SIZE / 2;
	rlim_t min_lim;
	bool rlim_changed = false;
	int fd1 = -1, fd2 = -1;
	u8 buf[32];
	ssize_t n;
	int ret = TEST_FAIL;

	if (getrlimit(RLIMIT_NOFILE, &saved_rlim))
		return TEST_FAIL;

	if (!mkdtemp(symfs)) {
		perror("mkdtemp failed");
		return TEST_FAIL;
	}

	min_lim = (rlim_t)(nr + 4) * 2;
	if (min_lim < 16)
		min_lim = 16;
	if (saved_rlim.rlim_cur != RLIM_INFINITY &&
	    saved_rlim.rlim_cur < min_lim) {
		struct rlimit rlim = saved_rlim;

		rlim.rlim_cur = saved_rlim.rlim_max == RLIM_INFINITY ||
				saved_rlim.rlim_max > min_lim ?
				min_lim : saved_rlim.rlim_max;
		if (setrlimit(RLIMIT_NOFILE, &rlim)) {
			rmdir(symfs);
			return TEST_FAIL;
		}
		rlim_changed = true;
	}

	reset_fd_limit();
	memset(&machine, 0, sizeof(machine));
	dsos__init(&machine.dsos);

	scnprintf(bin_path, sizeof(bin_path), "%s/bin/multi_test", symfs);
	scnprintf(dbg_path, sizeof(dbg_path), "%s/usr/lib/debug/bin/multi_test.debug", symfs);

	if (create_symfs_dirs(symfs))
		goto out_cleanup;

	if (write_test_file(bin_path, bin_size, 1) ||
	    write_test_file(dbg_path, dbg_size, 100))
		goto out_cleanup;

	symbol_conf.symfs = symfs;

	dso = dso__new("/bin/multi_test");
	if (!dso) {
		pr_debug("Failed to get dso\n");
		goto out_cleanup;
	}
	dso__set_binary_type(dso, DSO_BINARY_TYPE__SYSTEM_PATH_DSO);
	dso__set_bintype_searched(dso);
	if (dsos__add(&machine.dsos, dso)) {
		pr_debug("Failed to add dso\n");
		goto out_cleanup;
	}

	/* Check separate sizes per binary type. */
	if (dso__data_size(dso, &machine, DSO_BINARY_TYPE__SYSTEM_PATH_DSO) !=
	    (off_t)bin_size) {
		pr_debug("Wrong binary size\n");
		goto out_cleanup;
	}
	if (dso__data_size(dso, &machine, DSO_BINARY_TYPE__FEDORA_DEBUGINFO) !=
	    (off_t)dbg_size) {
		pr_debug("Wrong debuginfo size\n");
		goto out_cleanup;
	}

	/* Check separate fds per binary type. */
	if (!dso__data_get_fd(dso, &machine,
			      DSO_BINARY_TYPE__SYSTEM_PATH_DSO, &fd1)) {
		pr_debug("Failed to get binary fd\n");
		goto out_cleanup;
	}
	dso__data_put_fd(dso);
	if (!dso__data_get_fd(dso, &machine,
			      DSO_BINARY_TYPE__FEDORA_DEBUGINFO, &fd2)) {
		pr_debug("Failed to get debuginfo fd\n");
		goto out_cleanup;
	}
	dso__data_put_fd(dso);
	if (fd1 < 0 || fd2 < 0 || fd1 == fd2) {
		pr_debug("Expected distinct fds\n");
		goto out_cleanup;
	}
	if (!dso__data_is_open(dso, DSO_BINARY_TYPE__SYSTEM_PATH_DSO)) {
		pr_debug("Binary type should be open\n");
		goto out_cleanup;
	}
	if (!dso__data_is_open(dso, DSO_BINARY_TYPE__FEDORA_DEBUGINFO)) {
		pr_debug("Debuginfo type should be open\n");
		goto out_cleanup;
	}

	/* Read and cache distinct data at the same offset for each type. */
	for (int iter = 0; iter < 2; iter++) {
		n = dso__data_read_offset(dso, &machine, DSO_BINARY_TYPE__SYSTEM_PATH_DSO,
					  0, buf, sizeof(buf));
		if (n != sizeof(buf)) {
			pr_debug("Wrong binary read size\n");
			goto out_cleanup;
		}
		for (size_t i = 0; i < sizeof(buf); i++) {
			if (buf[i] != (u8)((i + 1) % 251)) {
				pr_debug("Wrong binary data\n");
				goto out_cleanup;
			}
		}

		n = dso__data_read_offset(dso, &machine, DSO_BINARY_TYPE__FEDORA_DEBUGINFO,
					  0, buf, sizeof(buf));
		if (n != sizeof(buf)) {
			pr_debug("Wrong debuginfo read size\n");
			goto out_cleanup;
		}
		for (size_t i = 0; i < sizeof(buf); i++) {
			if (buf[i] != (u8)((i + 100) % 251)) {
				pr_debug("Wrong debuginfo data\n");
				goto out_cleanup;
			}
		}
	}

	/* Error on one binary type must not affect other types on the same DSO. */
	n = dso__data_read_offset(dso, &machine, DSO_BINARY_TYPE__UBUNTU_DEBUGINFO,
				  0, buf, sizeof(buf));
	if (n >= 0) {
		pr_debug("Missing type should fail\n");
		goto out_cleanup;
	}
	if (dso__data_status(dso, DSO_BINARY_TYPE__UBUNTU_DEBUGINFO) !=
	    DSO_DATA_STATUS_ERROR) {
		pr_debug("Missing type should have error status\n");
		goto out_cleanup;
	}
	if (dso__data_status(dso, DSO_BINARY_TYPE__SYSTEM_PATH_DSO) !=
	    DSO_DATA_STATUS_OK) {
		pr_debug("Binary type status should remain OK\n");
		goto out_cleanup;
	}
	if (dso__data_status(dso, DSO_BINARY_TYPE__FEDORA_DEBUGINFO) !=
	    DSO_DATA_STATUS_OK) {
		pr_debug("Debuginfo type status should remain OK\n");
		goto out_cleanup;
	}

	/* Closing the DSO closes all open binary types. */
	dso__data_close(dso);
	if (dso__data_is_open(dso, DSO_BINARY_TYPE__FEDORA_DEBUGINFO)) {
		pr_debug("Debuginfo type should be closed\n");
		goto out_cleanup;
	}
	if (dso__data_is_open(dso, DSO_BINARY_TYPE__SYSTEM_PATH_DSO)) {
		pr_debug("Binary type should be closed\n");
		goto out_cleanup;
	}

	ret = TEST_OK;

out_cleanup:
	if (dso) {
		dso__data_close(dso);
		dso__put(dso);
	}
	symbol_conf.symfs = saved_symfs;
	dsos__exit(&machine.dsos);
	unlink(bin_path);
	unlink(dbg_path);
	remove_symfs_dirs(symfs);
	if (rlim_changed) {
		setrlimit(RLIMIT_NOFILE, &saved_rlim);
		reset_fd_limit();
	}

	nr_end = open_files_cnt();
	pr_debug("nr start %ld, nr stop %ld\n", nr, nr_end);
	TEST_ASSERT_VAL("failed leaking files", nr == nr_end);
	return ret;
}

static int test__dso_data_multi_type_cache(struct test_suite *test __maybe_unused,
					   int subtest __maybe_unused)
	__context_unsafe(/* single-threaded test */)
{
	char symfs[] = "/tmp/perf-test-symfs-cache-XXXXXX";
	const char *saved_symfs = symbol_conf.symfs;
	struct rlimit saved_rlim;
	struct machine machine;
	long nr_end, nr = open_files_cnt();
	int dso_cnt = 0, limit, i, fd;
	char path[PATH_MAX];
	int ret = TEST_FAIL;

	if (getrlimit(RLIMIT_NOFILE, &saved_rlim))
		return TEST_FAIL;

	if (!mkdtemp(symfs)) {
		perror("mkdtemp failed");
		return TEST_FAIL;
	}

	reset_fd_limit();
	memset(&machine, 0, sizeof(machine));
	dsos__init(&machine.dsos);

	if (create_symfs_dirs(symfs))
		goto out_cleanup;

	limit = nr * 4;
	if (set_fd_limit(limit))
		goto out_cleanup;

	/* This is our internal dso open FDs limit (limit / 2). */
	dso_cnt = limit / 2;
	if (dso_cnt < 4)
		goto out_cleanup;

	symbol_conf.symfs = symfs;

	for (i = 0; i < dso_cnt; i++) {
		struct dso *dso;
		char name[64];
		size_t fsize = i == 0 ? 2 * DSO__DATA_CACHE_SIZE : DSO__DATA_CACHE_SIZE;

		scnprintf(name, sizeof(name), "/bin/dso_%d", i);
		scnprintf(path, sizeof(path), "%s%s", symfs, name);
		if (write_test_file(path, fsize, i))
			goto out_cleanup;

		if (i == 0) {
			scnprintf(path, sizeof(path), "%s/usr/lib/debug%s.debug", symfs, name);
			if (write_test_file(path, DSO__DATA_CACHE_SIZE, i + 50))
				goto out_cleanup;
		}

		dso = dso__new(name);
		if (!dso)
			goto out_cleanup;
		dso__set_binary_type(dso, DSO_BINARY_TYPE__SYSTEM_PATH_DSO);
		dso__set_bintype_searched(dso);
		if (dsos__add(&machine.dsos, dso)) {
			dso__put(dso);
			goto out_cleanup;
		}
		dso__put(dso);
	}

	/* Open two binary types on dsos[0] (uses 2 fds) and cache EOF page of binary. */
	if (!dso__data_get_fd(machine.dsos.dsos[0], &machine,
			      DSO_BINARY_TYPE__SYSTEM_PATH_DSO, &fd)) {
		pr_debug("failed to open binary type on dsos[0]\n");
		goto out_cleanup;
	}
	dso__data_put_fd(machine.dsos.dsos[0]);
	{
		u8 buf[16];

		if (dso__data_read_offset(machine.dsos.dsos[0], &machine,
					  DSO_BINARY_TYPE__SYSTEM_PATH_DSO,
					  2 * DSO__DATA_CACHE_SIZE - 8,
					  buf, sizeof(buf)) != 8 ||
		    buf[0] != (u8)((2 * DSO__DATA_CACHE_SIZE - 8) % 251)) {
			pr_debug("failed to cache initial binary data on dsos[0]\n");
			goto out_cleanup;
		}
	}
	if (!dso__data_get_fd(machine.dsos.dsos[0], &machine,
			      DSO_BINARY_TYPE__FEDORA_DEBUGINFO, &fd)) {
		pr_debug("failed to open debuginfo type on dsos[0]\n");
		goto out_cleanup;
	}
	dso__data_put_fd(machine.dsos.dsos[0]);

	/* Open 1 fd each on dsos[1..dso_cnt-3], reaching dso_cnt - 1 open fds total. */
	for (i = 1; i < dso_cnt - 2; i++) {
		fd = dso__data_fd(machine.dsos.dsos[i], &machine);
		if (fd <= 0) {
			pr_debug("failed to get fd\n");
			goto out_cleanup;
		}
	}

	if (!dso__data_is_open(machine.dsos.dsos[0], DSO_BINARY_TYPE__SYSTEM_PATH_DSO)) {
		pr_debug("dsos[0] binary should be open\n");
		goto out_cleanup;
	}
	if (!dso__data_is_open(machine.dsos.dsos[0], DSO_BINARY_TYPE__FEDORA_DEBUGINFO)) {
		pr_debug("dsos[0] debuginfo should be open\n");
		goto out_cleanup;
	}

	/* Opening 1 more DSO hits fd_limit and must close BOTH fds on dsos[0]. */
	fd = dso__data_fd(machine.dsos.dsos[dso_cnt - 2], &machine);
	if (fd <= 0) {
		pr_debug("failed to get fd\n");
		goto out_cleanup;
	}

	if (dso__data_is_open(machine.dsos.dsos[0], DSO_BINARY_TYPE__SYSTEM_PATH_DSO)) {
		pr_debug("failed to close dsos[0] binary\n");
		goto out_cleanup;
	}
	if (dso__data_is_open(machine.dsos.dsos[0], DSO_BINARY_TYPE__FEDORA_DEBUGINFO)) {
		pr_debug("failed to close dsos[0] debuginfo\n");
		goto out_cleanup;
	}

	/*
	 * Cached reads (including crossing a 4 KiB-aligned EOF) on evicted
	 * dsos[0] must succeed without reopening the fd, while uncached reads
	 * and uncached types reopen cleanly.
	 */
	{
		u8 buf[16];

		if (dso__data_read_offset(machine.dsos.dsos[0], &machine,
					  DSO_BINARY_TYPE__SYSTEM_PATH_DSO,
					  2 * DSO__DATA_CACHE_SIZE - 8,
					  buf, sizeof(buf)) != 8) {
			pr_debug("failed to read cached dsos[0] binary\n");
			goto out_cleanup;
		}
		if (buf[0] != (u8)((2 * DSO__DATA_CACHE_SIZE - 8) % 251)) {
			pr_debug("wrong cached binary data\n");
			goto out_cleanup;
		}
		if (dso__data_is_open(machine.dsos.dsos[0],
				      DSO_BINARY_TYPE__SYSTEM_PATH_DSO)) {
			pr_debug("cached read should not reopen evicted fd\n");
			goto out_cleanup;
		}
		if (dso__data_read_offset(machine.dsos.dsos[0], &machine,
					  DSO_BINARY_TYPE__SYSTEM_PATH_DSO,
					  0, buf, sizeof(buf)) != sizeof(buf)) {
			pr_debug("failed to reread uncached dsos[0] binary\n");
			goto out_cleanup;
		}
		if (buf[0] != 0) {
			pr_debug("wrong reopened binary data\n");
			goto out_cleanup;
		}
		if (!dso__data_is_open(machine.dsos.dsos[0],
				       DSO_BINARY_TYPE__SYSTEM_PATH_DSO)) {
			pr_debug("uncached read should reopen evicted fd\n");
			goto out_cleanup;
		}
		if (dso__data_read_offset(machine.dsos.dsos[0], &machine,
					  DSO_BINARY_TYPE__FEDORA_DEBUGINFO,
					  0, buf, sizeof(buf)) != sizeof(buf)) {
			pr_debug("failed to reread dsos[0] debuginfo\n");
			goto out_cleanup;
		}
		if (buf[0] != 50) {
			pr_debug("wrong reopened debuginfo data\n");
			goto out_cleanup;
		}
	}

	ret = TEST_OK;

out_cleanup:
	symbol_conf.symfs = saved_symfs;
	down_write(&machine.dsos.lock);
	for (unsigned int j = 0; j < machine.dsos.cnt; j++)
		dso__data_close(machine.dsos.dsos[j]);
	up_write(&machine.dsos.lock);
	dsos__exit(&machine.dsos);

	for (i = 0; i < dso_cnt; i++) {
		scnprintf(path, sizeof(path), "%s/bin/dso_%d", symfs, i);
		unlink(path);
		if (i == 0) {
			scnprintf(path, sizeof(path), "%s/usr/lib/debug/bin/dso_0.debug", symfs);
			unlink(path);
		}
	}
	remove_symfs_dirs(symfs);
	setrlimit(RLIMIT_NOFILE, &saved_rlim);
	reset_fd_limit();

	nr_end = open_files_cnt();
	pr_debug("nr start %ld, nr stop %ld\n", nr, nr_end);
	TEST_ASSERT_VAL("failed leaking files", nr == nr_end);
	return ret;
}

static struct test_case tests__dso_data[] = {
	TEST_CASE("read", dso_data),
	TEST_CASE("cache", dso_data_cache),
	TEST_CASE("reopen", dso_data_reopen),
	TEST_CASE("multiple binary types", dso_data_multi_type),
	TEST_CASE("multiple binary types cache limit", dso_data_multi_type_cache),
	{	.name = NULL, }
};

struct test_suite suite__dso_data = {
	.desc = "DSO data tests",
	.test_cases = tests__dso_data,
};
