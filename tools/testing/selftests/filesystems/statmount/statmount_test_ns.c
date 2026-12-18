// SPDX-License-Identifier: GPL-2.0-or-later

#define _GNU_SOURCE

#include <assert.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <linux/nsfs.h>
#include <linux/stat.h>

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
		ksft_print_msg("statmount by fd mnt ns id mkdtemp: %s\n", strerror(errno));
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

	nr_mounts = listmount(LSMT_ROOT, mnt_ns_id, 0, list, 256, 0);
	if (nr_mounts == (uint64_t)-1) {
		ksft_print_msg("listmount: %s\n", strerror(errno));
		return NSID_ERROR;
	}

	if (nr_mounts != child_nr_mounts) {
		ksft_print_msg("listmount results is %llu != %llu\n",
			       (unsigned long long)nr_mounts,
			       (unsigned long long)child_nr_mounts);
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
	char pval = 0;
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

		nr_mounts = listmount(LSMT_ROOT, 0, 0, list, 256, 0);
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

static int check_propagate_result(const char *label, const struct statmount *sm,
				  uint64_t expected_mnt_id,
				  uint64_t expected_master,
				  uint64_t expected_prop)
{
	uint64_t required = STATMOUNT_MNT_BASIC | STATMOUNT_PROPAGATE_FROM;

	if ((sm->mask & required) != required) {
		ksft_print_msg("%s: got mask 0x%llx (want 0x%llx)\n",
			       label, (unsigned long long)sm->mask,
			       (unsigned long long)required);
		return NSID_FAIL;
	}
	if (sm->mnt_id != expected_mnt_id) {
		ksft_print_msg("%s: mnt_id=%llu != expected %llu\n",
			       label, (unsigned long long)sm->mnt_id,
			       (unsigned long long)expected_mnt_id);
		return NSID_FAIL;
	}
	if (!(sm->mnt_propagation & MS_SLAVE) ||
	    sm->mnt_master != expected_master) {
		ksft_print_msg("%s: propagation=0x%llx master=%llu (want MS_SLAVE, master=%llu)\n",
			       label, (unsigned long long)sm->mnt_propagation,
			       (unsigned long long)sm->mnt_master,
			       (unsigned long long)expected_master);
		return NSID_FAIL;
	}
	if (sm->propagate_from != expected_prop) {
		ksft_print_msg("%s: propagate_from=%llu != expected %llu\n",
			       label, (unsigned long long)sm->propagate_from,
			       (unsigned long long)expected_prop);
		return NSID_FAIL;
	}
	return NSID_PASS;
}

static int run_chroot_propagate_control(const char *jail,
					uint64_t expected_master)
{
	struct statmount sm;
	uint64_t jid;
	pid_t pid;
	int jfd, ret;

	pid = fork();
	if (pid < 0) {
		ksft_print_msg("fork chroot control: %s\n", strerror(errno));
		return NSID_ERROR;
	}
	if (pid != 0) {
		ret = wait_for_pid(pid);
		if (ret != NSID_PASS && ret != NSID_FAIL &&
		    ret != NSID_SKIP && ret != NSID_ERROR) {
			ksft_print_msg("chroot control: unexpected status %d\n",
				       ret);
			return NSID_FAIL;
		}
		return ret;
	}

	if (chroot(jail) || chdir("/")) {
		ksft_print_msg("chroot(%s): %s\n", jail, strerror(errno));
		exit(NSID_ERROR);
	}

	jfd = open("/slave", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (jfd < 0) {
		ksft_print_msg("chroot open /slave: %s\n", strerror(errno));
		exit(NSID_ERROR);
	}
	jid = get_unique_mnt_id("/slave");
	if (!jid) {
		close(jfd);
		exit(NSID_ERROR);
	}
	memset(&sm, 0, sizeof(sm));
	if (statmount(0, 0, jfd,
		      STATMOUNT_MNT_BASIC | STATMOUNT_PROPAGATE_FROM,
		      &sm, sizeof(sm), STATMOUNT_BY_FD) < 0) {
		ksft_print_msg("chroot statmount: %s\n", strerror(errno));
		close(jfd);
		exit(NSID_FAIL);
	}
	ret = check_propagate_result("chroot own-ns", &sm, jid,
				     expected_master, 0);
	close(jfd);
	exit(ret);
}

static int _test_statmount_propagate_from_foreign_ns(void)
{
	const char *tmpdir = getenv("TMPDIR");
	char abs_tmpdir[PATH_MAX], base[PATH_MAX + 32];
	char master[PATH_MAX + 64], slave[PATH_MAX + 64];
	char jail[PATH_MAX + 64], jail_slave[PATH_MAX + 64];
	uint64_t req_mask = STATMOUNT_MNT_BASIC | STATMOUNT_PROPAGATE_FROM |
			    STATMOUNT_MNT_NS_ID;
	uint64_t expected_master, slave_mnt_id, orig_ns_id, new_ns_id;
	struct statmount sm;
	struct mnt_id_req req;
	int mfd = -1, sfd = -1, ns_fd = -1;
	int ret = NSID_ERROR, chroot_ret = NSID_PASS, final_ret = NSID_PASS;
	bool mounted_base = false;

	if (!tmpdir || !tmpdir[0])
		tmpdir = "/tmp";
	if (!realpath(tmpdir, abs_tmpdir)) {
		ksft_print_msg("realpath(%s): %s\n", tmpdir, strerror(errno));
		return NSID_ERROR;
	}
	if (strlen(abs_tmpdir) + 64 >= PATH_MAX) {
		ksft_print_msg("TMPDIR path too long: %s\n", abs_tmpdir);
		return NSID_ERROR;
	}
	snprintf(base, sizeof(base), "%s/statmount.prop.XXXXXX", abs_tmpdir);
	if (!mkdtemp(base)) {
		ksft_print_msg("mkdtemp(%s): %s\n", base, strerror(errno));
		return NSID_ERROR;
	}

	if (mount("tmpfs", base, "tmpfs", 0, NULL)) {
		ksft_print_msg("mount tmpfs %s: %s\n", base, strerror(errno));
		goto out;
	}
	mounted_base = true;

	snprintf(master, sizeof(master), "%s/master", base);
	snprintf(slave, sizeof(slave), "%s/slave", base);
	snprintf(jail, sizeof(jail), "%s/jail", base);
	snprintf(jail_slave, sizeof(jail_slave), "%s/jail/slave", base);
	if (mkdir(master, 0755) || mkdir(slave, 0755) ||
	    mkdir(jail, 0755) || mkdir(jail_slave, 0755)) {
		ksft_print_msg("mkdir fixtures: %s\n", strerror(errno));
		goto out;
	}

	if (mount("tmpfs", master, "tmpfs", 0, NULL) ||
	    mount(NULL, master, NULL, MS_SHARED, NULL)) {
		ksft_print_msg("setup shared master: %s\n", strerror(errno));
		goto out;
	}

	if (mount(master, slave, NULL, MS_BIND, NULL) ||
	    mount(NULL, slave, NULL, MS_SLAVE, NULL)) {
		ksft_print_msg("setup slave mount: %s\n", strerror(errno));
		goto out;
	}

	if (mount(master, jail_slave, NULL, MS_BIND, NULL) ||
	    mount(NULL, jail_slave, NULL, MS_SLAVE, NULL)) {
		ksft_print_msg("setup chroot slave mount: %s\n", strerror(errno));
		goto out;
	}

	/* Independently query the shared master's peer group ID */
	mfd = open(master, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (mfd < 0) {
		ksft_print_msg("open master: %s\n", strerror(errno));
		goto out;
	}
	memset(&sm, 0, sizeof(sm));
	if (statmount(0, 0, mfd, STATMOUNT_MNT_BASIC, &sm, sizeof(sm),
		      STATMOUNT_BY_FD) < 0) {
		ksft_print_msg("statmount master: %s\n", strerror(errno));
		goto out;
	}
	expected_master = sm.mnt_peer_group;
	if (!expected_master) {
		ksft_print_msg("shared master peer group is 0\n");
		ret = NSID_FAIL;
		goto out;
	}

	/* Retain slave mount FD and original mount namespace FD (> 0) */
	sfd = open(slave, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (sfd < 0) {
		ksft_print_msg("open slave: %s\n", strerror(errno));
		goto out;
	}
	ns_fd = open("/proc/self/ns/mnt", O_RDONLY | O_CLOEXEC);
	if (ns_fd == 0) {
		int dup_fd = fcntl(ns_fd, F_DUPFD_CLOEXEC, 3);

		close(ns_fd);
		ns_fd = dup_fd;
	}
	if (ns_fd < 0) {
		ksft_print_msg("open /proc/self/ns/mnt: %s\n", strerror(errno));
		goto out;
	}
	if (ioctl(ns_fd, NS_GET_MNTNS_ID, &orig_ns_id) < 0) {
		ksft_print_msg("NS_GET_MNTNS_ID(orig): %s\n", strerror(errno));
		goto out;
	}

	/* Own-namespace positive control */
	memset(&sm, 0, sizeof(sm));
	if (statmount(0, 0, sfd, req_mask, &sm, sizeof(sm), STATMOUNT_BY_FD) < 0) {
		ksft_print_msg("own-ns statmount: %s\n", strerror(errno));
		ret = NSID_FAIL;
		goto out;
	}
	slave_mnt_id = sm.mnt_id;
	if (sm.mnt_ns_id != orig_ns_id) {
		ksft_print_msg("own-ns mnt_ns_id=%llu != %llu\n",
			       (unsigned long long)sm.mnt_ns_id,
			       (unsigned long long)orig_ns_id);
		ret = NSID_FAIL;
		goto out;
	}
	ret = check_propagate_result("own-ns", &sm, slave_mnt_id,
				     expected_master, expected_master);
	if (ret != NSID_PASS)
		goto out;

	/* Chrooted own-namespace negative control: master is outside chroot */
	chroot_ret = run_chroot_propagate_control(jail, expected_master);
	if (chroot_ret != NSID_PASS)
		final_ret = chroot_ret;

	/* Switch into a new mount namespace so orig_ns_id/ns_fd/sfd are foreign */
	if (unshare(CLONE_NEWNS) < 0) {
		ksft_print_msg("unshare(CLONE_NEWNS): %s\n", strerror(errno));
		ret = NSID_ERROR;
		goto out;
	}
	ret = get_mnt_ns_id("/proc/self/ns/mnt", &new_ns_id);
	if (ret != NSID_PASS)
		goto out;
	if (new_ns_id == orig_ns_id) {
		ksft_print_msg("unshare(CLONE_NEWNS) did not change ns id\n");
		ret = NSID_ERROR;
		goto out;
	}

	/* 1) Foreign query via mnt_ns_id */
	memset(&sm, 0, sizeof(sm));
	if (statmount(slave_mnt_id, orig_ns_id, 0,
		      STATMOUNT_MNT_BASIC | STATMOUNT_PROPAGATE_FROM,
		      &sm, sizeof(sm), 0) < 0) {
		ksft_print_msg("foreign mnt_ns_id statmount: %s\n", strerror(errno));
		final_ret = NSID_FAIL;
	} else if (check_propagate_result("foreign mnt_ns_id", &sm,
					  slave_mnt_id, expected_master,
					  expected_master) != NSID_PASS) {
		final_ret = NSID_FAIL;
	}

	/* 2) Foreign query via mnt_ns_fd */
	memset(&req, 0, sizeof(req));
	req.size = sizeof(req);
	req.mnt_ns_fd = ns_fd;
	req.mnt_id = slave_mnt_id;
	req.param = STATMOUNT_MNT_BASIC | STATMOUNT_PROPAGATE_FROM;
	memset(&sm, 0, sizeof(sm));
	if (syscall(__NR_statmount, &req, &sm, sizeof(sm), 0) < 0) {
		ksft_print_msg("foreign mnt_ns_fd statmount: %s\n", strerror(errno));
		final_ret = NSID_FAIL;
	} else if (check_propagate_result("foreign mnt_ns_fd", &sm,
					  slave_mnt_id, expected_master,
					  expected_master) != NSID_PASS) {
		final_ret = NSID_FAIL;
	}

	/* 3) Foreign query via STATMOUNT_BY_FD */
	memset(&sm, 0, sizeof(sm));
	if (statmount(0, 0, sfd,
		      STATMOUNT_MNT_BASIC | STATMOUNT_PROPAGATE_FROM,
		      &sm, sizeof(sm), STATMOUNT_BY_FD) < 0) {
		ksft_print_msg("foreign STATMOUNT_BY_FD: %s\n", strerror(errno));
		final_ret = NSID_FAIL;
	} else if (check_propagate_result("foreign STATMOUNT_BY_FD", &sm,
					  slave_mnt_id, expected_master,
					  expected_master) != NSID_PASS) {
		final_ret = NSID_FAIL;
	}

	ret = final_ret;

out:
	if (ns_fd >= 0)
		close(ns_fd);
	if (sfd >= 0)
		close(sfd);
	if (mfd >= 0)
		close(mfd);
	if (mounted_base && umount2(base, MNT_DETACH)) {
		ksft_print_msg("cleanup umount2(%s): %s\n",
			       base, strerror(errno));
		if (ret == NSID_PASS)
			ret = NSID_FAIL;
	}
	if (rmdir(base)) {
		ksft_print_msg("cleanup rmdir(%s): %s\n",
			       base, strerror(errno));
		if (ret == NSID_PASS)
			ret = NSID_FAIL;
	}
	return ret;
}

static void test_statmount_propagate_from_foreign_ns(void)
{
	pid_t pid;
	int ret;

	pid = fork();
	if (pid < 0)
		ksft_exit_fail_msg("failed to fork: %s\n", strerror(errno));

	if (pid != 0) {
		ret = wait_for_pid(pid);
		if (ret != NSID_PASS && ret != NSID_FAIL &&
		    ret != NSID_SKIP && ret != NSID_ERROR) {
			ksft_print_msg("unexpected worker status %d\n", ret);
			ret = NSID_FAIL;
		}
		handle_result(ret, "test statmount propagate_from foreign ns");
		return;
	}

	ret = setup_namespace();
	if (ret != NSID_PASS)
		exit(ret);
	exit(_test_statmount_propagate_from_foreign_ns());
}

int main(void)
{
	int ret;

	ksft_print_header();
	ret = statmount(0, 0, 0, 0, NULL, 0, 0);
	assert(ret == -1);
	if (errno == ENOSYS)
		ksft_exit_skip("statmount() syscall not supported\n");

	ksft_set_plan(3);
	test_statmount_mnt_ns_id();
	test_listmount_ns();
	test_statmount_propagate_from_foreign_ns();

	if (ksft_get_fail_cnt() + ksft_get_error_cnt() > 0)
		ksft_exit_fail();
	else
		ksft_exit_pass();
}
