// SPDX-License-Identifier: GPL-2.0-or-later

#define _GNU_SOURCE

#include <assert.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <linux/nsfs.h>
#include <linux/stat.h>
#include <linux/sched.h>

#include "statmount.h"
#include "../utils.h"
#include "kselftest.h"

#define NSID_PASS 0
#define NSID_FAIL 1
#define NSID_SKIP 2
#define NSID_ERROR 3

static void handle_result(int ret, const char *testname)
{
	if (ret == NSID_PASS)
		ksft_test_result_pass("%s\n", testname);
	else if (ret == NSID_FAIL)
		ksft_test_result_fail("%s\n", testname);
	else if (ret == NSID_ERROR)
		ksft_exit_fail_msg("%s\n", testname);
	else
		ksft_test_result_skip("%s\n", testname);
}

static int get_mnt_ns_id(const char *mnt_ns, uint64_t *mnt_ns_id)
{
	int fd = open(mnt_ns, O_RDONLY);

	if (fd < 0) {
		ksft_print_msg("failed to open for ns %s: %s\n",
			       mnt_ns, strerror(errno));
		sleep(60);
		return NSID_ERROR;
	}

	if (ioctl(fd, NS_GET_MNTNS_ID, mnt_ns_id) < 0) {
		ksft_print_msg("failed to get the nsid for ns %s: %s\n",
			       mnt_ns, strerror(errno));
		return NSID_ERROR;
	}
	close(fd);
	return NSID_PASS;
}

static int setup_namespace(void)
{
	if (setup_userns() != 0)
		return NSID_ERROR;

	return NSID_PASS;
}

static int _test_statmount_mnt_ns_id(void)
{
	struct statmount sm;
	uint64_t mnt_ns_id;
	uint64_t root_id;
	int ret;

	ret = get_mnt_ns_id("/proc/self/ns/mnt", &mnt_ns_id);
	if (ret != NSID_PASS)
		return ret;

	root_id = get_unique_mnt_id("/");
	if (!root_id)
		return NSID_ERROR;

	ret = statmount(root_id, 0, 0, STATMOUNT_MNT_NS_ID, &sm, sizeof(sm), 0);
	if (ret == -1) {
		ksft_print_msg("statmount mnt ns id: %s\n", strerror(errno));
		return NSID_ERROR;
	}

	if (sm.size != sizeof(sm)) {
		ksft_print_msg("unexpected size: %u != %u\n", sm.size,
			       (uint32_t)sizeof(sm));
		return NSID_FAIL;
	}
	if (sm.mask != STATMOUNT_MNT_NS_ID) {
		ksft_print_msg("statmount mnt ns id unavailable\n");
		return NSID_SKIP;
	}

	if (sm.mnt_ns_id != mnt_ns_id) {
		ksft_print_msg("unexpected mnt ns ID: 0x%llx != 0x%llx\n",
			       (unsigned long long)sm.mnt_ns_id,
			       (unsigned long long)mnt_ns_id);
		return NSID_FAIL;
	}

	return NSID_PASS;
}

static int _test_statmount_mnt_ns_id_by_fd(void)
{
	struct statmount sm;
	uint64_t mnt_ns_id;
	int ret, fd, mounted = 1, status = NSID_ERROR;
	char mnt[] = "/statmount.fd.XXXXXX";

	ret = get_mnt_ns_id("/proc/self/ns/mnt", &mnt_ns_id);
	if (ret != NSID_PASS)
		return ret;

	if (!mkdtemp(mnt)) {
		ksft_print_msg("statmount by fd mnt ns id mkdtemp: %s\n",
			       strerror(errno));
		return NSID_ERROR;
	}

	if (mount(mnt, mnt, NULL, MS_BIND, 0)) {
		ksft_print_msg("statmount by fd mnt ns id mount: %s\n", strerror(errno));
		status = NSID_ERROR;
		goto err;
	}

	fd = open(mnt, O_PATH);
	if (fd < 0) {
		ksft_print_msg("statmount by fd mnt ns id open: %s\n", strerror(errno));
		goto err;
	}

	ret = statmount(0, 0, fd, STATMOUNT_MNT_NS_ID, &sm, sizeof(sm),
			STATMOUNT_BY_FD);
	if (ret == -1) {
		ksft_print_msg("statmount mnt ns id statmount: %s\n", strerror(errno));
		status = NSID_ERROR;
		goto out;
	}

	if (sm.size != sizeof(sm)) {
		ksft_print_msg("unexpected size: %u != %u\n", sm.size,
			       (uint32_t)sizeof(sm));
		status = NSID_FAIL;
		goto out;
	}
	if (sm.mask != STATMOUNT_MNT_NS_ID) {
		ksft_print_msg("statmount mnt ns id unavailable\n");
		status = NSID_SKIP;
		goto out;
	}

	if (sm.mnt_ns_id != mnt_ns_id) {
		ksft_print_msg("unexpected mnt ns ID: 0x%llx != 0x%llx\n",
			       (unsigned long long)sm.mnt_ns_id,
			       (unsigned long long)mnt_ns_id);
		status = NSID_FAIL;
		goto out;
	}

	mounted = 0;
	if (umount2(mnt, MNT_DETACH)) {
		ksft_print_msg("statmount by fd mnt ns id umount2: %s\n", strerror(errno));
		goto out;
	}

	ret = statmount(0, 0, fd, STATMOUNT_MNT_NS_ID, &sm, sizeof(sm), STATMOUNT_BY_FD);
	if (ret == -1) {
		ksft_print_msg("statmount mnt ns id statmount: %s\n", strerror(errno));
		status = NSID_ERROR;
		goto out;
	}

	if (sm.size != sizeof(sm)) {
		ksft_print_msg("unexpected size: %u != %u\n", sm.size,
			       (uint32_t)sizeof(sm));
		status = NSID_FAIL;
		goto out;
	}

	if (sm.mask == STATMOUNT_MNT_NS_ID) {
		ksft_print_msg("unexpected STATMOUNT_MNT_NS_ID in mask\n");
		status = NSID_FAIL;
		goto out;
	}

	status = NSID_PASS;
out:
	close(fd);
	if (mounted)
		umount2(mnt, MNT_DETACH);
err:
	rmdir(mnt);
	return status;
}

static void test_statmount_mnt_ns_id(void)
{
	pid_t pid;
	int ret;

	pid = fork();
	if (pid < 0)
		ksft_exit_fail_msg("failed to fork: %s\n", strerror(errno));

	/* We're the original pid, wait for the result. */
	if (pid != 0) {
		ret = wait_for_pid(pid);
		handle_result(ret, "test statmount ns id");
		return;
	}

	ret = setup_namespace();
	if (ret != NSID_PASS)
		exit(ret);
	ret = _test_statmount_mnt_ns_id();
	if (ret != NSID_PASS)
		exit(ret);
	ret = _test_statmount_mnt_ns_id_by_fd();
	exit(ret);
}

static int validate_external_listmount(pid_t pid, uint64_t child_nr_mounts)
{
	uint64_t list[256];
	uint64_t mnt_ns_id;
	uint64_t nr_mounts;
	char buf[256];
	int ret;

	/* Get the mount ns id for our child. */
	snprintf(buf, sizeof(buf), "/proc/%lu/ns/mnt", (unsigned long)pid);
	ret = get_mnt_ns_id(buf, &mnt_ns_id);

	nr_mounts = listmount(LSMT_ROOT, mnt_ns_id, -1, 0, list, 256, 0);
	if (nr_mounts == (uint64_t)-1) {
		ksft_print_msg("listmount: %s\n", strerror(errno));
		return NSID_ERROR;
	}

	if (nr_mounts != child_nr_mounts) {
		ksft_print_msg("listmount results is %zi != %zi\n", nr_mounts,
			       child_nr_mounts);
		return NSID_FAIL;
	}

	/* Validate that all of our entries match our mnt_ns_id. */
	for (int i = 0; i < nr_mounts; i++) {
		struct statmount sm;

		ret = statmount(list[i], mnt_ns_id, 0, STATMOUNT_MNT_NS_ID, &sm,
				sizeof(sm), 0);
		if (ret < 0) {
			ksft_print_msg("statmount mnt ns id: %s\n", strerror(errno));
			return NSID_ERROR;
		}

		if (sm.mask != STATMOUNT_MNT_NS_ID) {
			ksft_print_msg("statmount mnt ns id unavailable\n");
			return NSID_SKIP;
		}

		if (sm.mnt_ns_id != mnt_ns_id) {
			ksft_print_msg("listmount gave us the wrong ns id: 0x%llx != 0x%llx\n",
				       (unsigned long long)sm.mnt_ns_id,
				       (unsigned long long)mnt_ns_id);
			return NSID_FAIL;
		}
	}

	return NSID_PASS;
}

static void test_listmount_ns(void)
{
	uint64_t nr_mounts;
	char pval;
	int child_ready_pipe[2];
	int parent_ready_pipe[2];
	pid_t pid;
	int ret, child_ret;

	if (pipe(child_ready_pipe) < 0)
		ksft_exit_fail_msg("failed to create the child pipe: %s\n",
				   strerror(errno));
	if (pipe(parent_ready_pipe) < 0)
		ksft_exit_fail_msg("failed to create the parent pipe: %s\n",
				   strerror(errno));

	pid = fork();
	if (pid < 0)
		ksft_exit_fail_msg("failed to fork: %s\n", strerror(errno));

	if (pid == 0) {
		char cval;
		uint64_t list[256];

		close(child_ready_pipe[0]);
		close(parent_ready_pipe[1]);

		ret = setup_namespace();
		if (ret != NSID_PASS)
			exit(ret);

		nr_mounts = listmount(LSMT_ROOT, 0, -1, 0, list, 256, 0);
		if (nr_mounts == (uint64_t)-1) {
			ksft_print_msg("listmount: %s\n", strerror(errno));
			exit(NSID_FAIL);
		}

		/*
		 * Tell our parent how many mounts we have, and then wait for it
		 * to tell us we're done.
		 */
		if (write(child_ready_pipe[1], &nr_mounts, sizeof(nr_mounts)) !=
					sizeof(nr_mounts))
			ret = NSID_ERROR;
		if (read(parent_ready_pipe[0], &cval, sizeof(cval)) != sizeof(cval))
			ret = NSID_ERROR;
		exit(NSID_PASS);
	}

	close(child_ready_pipe[1]);
	close(parent_ready_pipe[0]);

	/* Wait until the child has created everything. */
	if (read(child_ready_pipe[0], &nr_mounts, sizeof(nr_mounts)) !=
	    sizeof(nr_mounts))
		ret = NSID_ERROR;

	ret = validate_external_listmount(pid, nr_mounts);

	if (write(parent_ready_pipe[1], &pval, sizeof(pval)) != sizeof(pval))
		ret = NSID_ERROR;

	child_ret = wait_for_pid(pid);
	if (child_ret != NSID_PASS)
		ret = child_ret;
	handle_result(ret, "test listmount ns id");
}

static void test_statmount_by_fd_flags(void)
{
	struct statmount sm;
	int mnt_ns_fd;
	int ret;
	uint64_t mount_id;

	mount_id = get_unique_mnt_id("/");
	if (mount_id < 0) {
		ksft_test_result_fail("failed to get mount id for /: %s\n",
				      strerror(errno));

		return;
	}

	mnt_ns_fd = get_self_mount_namespace_fd();
	if (mnt_ns_fd < 0) {
		ksft_test_result_fail(
			"failed to obtain self mount namespace FD: %s\n",
			strerror(errno));

		return;
	}

	ret = statmount(mount_id, 0, mnt_ns_fd, STATMOUNT_SB_BASIC, &sm,
			sizeof(sm), STATMOUNT_BY_NS_FD);

	if (ret < 0) {
		ksft_test_result_fail(
			"statmount returned error on by-namespace-fd query: %s\n",
			strerror(errno));

		goto exit_mnt_ns_fd;
	}

	ret = statmount(0, 0, mnt_ns_fd, STATMOUNT_SB_BASIC, &sm, sizeof(sm),
			STATMOUNT_BY_FD | STATMOUNT_BY_NS_FD);

	if (ret >= 0 || errno != EINVAL) {
		ksft_test_result_fail(
			"statmount returned unexpected result on flag conflict: %s\n",
			strerror(errno));

		goto exit_mnt_ns_fd;
	}

	ksft_test_result_pass("test_statmount_by_fd_flags\n");
exit_mnt_ns_fd:
	close(mnt_ns_fd);
}

static int get_first_mount_namespace_id(int ns_fd, unsigned int listmount_flags,
					uint64_t *out)
{
	struct statmount sm;
	int ret;
	uint64_t mount;

	ret = listmount(LSMT_ROOT, 0, ns_fd, 0, &mount, 1, listmount_flags);
	switch (ret) {
	case -1:
		return -1;
	case 0:
		errno = ENOENT;
		return -1;
	default:
	}

	ret = statmount(mount, 0, ns_fd, STATMOUNT_MNT_NS_ID, &sm, sizeof(sm),
			listmount_flags);

	if (ret < 0)
		return -1;

	*out = sm.mnt_ns_id;
	return 0;
}

static void test_listmount_zero_fd(void)
{
	struct clone_args clone_args;
	int child_pidfd = -1;
	int child_mnt_ns_fd = -1;
	int self_mnt_ns_fd = -1;
	int stdin_backup_fd = -1;

	uint64_t child_first_mount_ns_id;
	uint64_t child_first_mount_ns_id_zero_flag;
	uint64_t child_first_mount_ns_id_zero_noflag;
	uint64_t self_first_mount_ns_id;

	self_mnt_ns_fd = get_self_mount_namespace_fd();
	if (self_mnt_ns_fd < 0)
		ksft_exit_fail_perror(
			"failed to obtain current process mount namespace");

	clone_args = (struct clone_args){
		.flags = CLONE_NEWUSER | CLONE_NEWNS | CLONE_PIDFD |
			 CLONE_AUTOREAP,
		.pidfd = (uint64_t)&child_pidfd,
	};

	switch (syscall(__NR_clone3, &clone_args, sizeof(clone_args))) {
	case -1:
		ksft_exit_fail_perror("failed to clone3");
	case 0:
		poll(NULL, 0, -1);
		exit(NSID_FAIL);
	default:
	}

	/* Obtain data to assert and test */
	child_mnt_ns_fd = ioctl(child_pidfd, PIDFD_GET_MNT_NAMESPACE, 0);
	if (child_mnt_ns_fd < 0) {
		ksft_test_result_fail(
			"failed to get child mount namespace FD: %s\n",
			strerror(errno));

		goto exit_child_pidfd;
	}

	if (get_first_mount_namespace_id(self_mnt_ns_fd, LISTMOUNT_BY_NS_FD,
					 &self_first_mount_ns_id) < 0) {
		ksft_test_result_fail(
			"failed to get self's mount namespace ID: %s\n",
			strerror(errno));

		goto exit_child_mnt_ns_fd;
	}

	if (get_first_mount_namespace_id(child_mnt_ns_fd, LISTMOUNT_BY_NS_FD,
					 &child_first_mount_ns_id) < 0) {
		ksft_test_result_fail(
			"failed to get child's mount namespace ID: %s\n",
			strerror(errno));

		goto exit_child_mnt_ns_fd;
	}

	/* This shall be returned on exit_dup_stdin */
	stdin_backup_fd = dup(0);
	if (stdin_backup_fd < 0)
		ksft_exit_fail_perror("failed to dup(0)");

	if (dup2(child_mnt_ns_fd, 0) < 0)
		ksft_exit_fail_perror("failed to dup(fd, 0)");

	if (get_first_mount_namespace_id(
		    0, 0, &child_first_mount_ns_id_zero_noflag) < 0) {
		ksft_test_result_fail(
			"failed to get mount namespace ID of zero FD without specified flag: %s\n",
			strerror(errno));

		goto exit_dup_stdin;
	}

	if (get_first_mount_namespace_id(0, LISTMOUNT_BY_NS_FD,
					 &child_first_mount_ns_id_zero_flag) <
	    0) {
		ksft_test_result_fail(
			"failed to get mount namespace ID of zero FD with correct flag set: %s\n",
			strerror(errno));

		goto exit_dup_stdin;
	}

	/* Assert values */
	if (child_first_mount_ns_id_zero_flag != child_first_mount_ns_id) {
		ksft_test_result_fail(
			"assertion failed: %lu == %lu; namespace got by FD 0 with LISTMOUNT_BY_NS_FD\n",
			child_first_mount_ns_id_zero_flag,
			child_first_mount_ns_id);

		goto exit_dup_stdin;
	}

	if (child_first_mount_ns_id_zero_noflag != self_first_mount_ns_id) {
		ksft_test_result_fail(
			"assertion failed: %lu == %lu; namespace got by FD 0 without LISTMOUNT_BY_NS_FD flag "
			"should be the same as current namespace\n",
			child_first_mount_ns_id_zero_noflag,
			self_first_mount_ns_id);

		goto exit_dup_stdin;
	}

	if (child_first_mount_ns_id_zero_noflag == child_first_mount_ns_id) {
		ksft_test_result_fail(
			"assertion failed: %lu != %lu; namespace got by FD 0 with and without LISTMOUNT_BY_NS_FD should differ\n",
			child_first_mount_ns_id_zero_noflag,
			child_first_mount_ns_id);

		goto exit_dup_stdin;
	}

	ksft_test_result_pass("test_listmount_zero_fd\n");

exit_dup_stdin:
	assert(dup2(stdin_backup_fd, 0) > -1);
	close(stdin_backup_fd);
exit_child_mnt_ns_fd:
	close(child_mnt_ns_fd);
exit_child_pidfd:
	if (syscall(__NR_pidfd_send_signal, child_pidfd, SIGKILL, NULL, 0) <
	    0) {
		ksft_test_result_error("failed to kill child: %s\n",
				       strerror(errno));
	}

	close(child_pidfd);
	close(self_mnt_ns_fd);
}

int main(void)
{
	int ret;

	ksft_print_header();
	ret = statmount(0, 0, 0, 0, NULL, 0, 0);
	assert(ret == -1);
	if (errno == ENOSYS)
		ksft_exit_skip("statmount() syscall not supported\n");

	ksft_set_plan(4);
	test_statmount_mnt_ns_id();
	test_listmount_ns();
	test_statmount_by_fd_flags();
	test_listmount_zero_fd();

	if (ksft_get_fail_cnt() + ksft_get_error_cnt() > 0)
		ksft_exit_fail();
	else
		ksft_exit_pass();
}
