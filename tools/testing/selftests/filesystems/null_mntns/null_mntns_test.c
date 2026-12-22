// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../../kselftest_harness.h"
#include "../statmount/statmount.h"

#ifndef __NR_fchroot
#define __NR_fchroot 472
#endif

#ifndef FD_NULL_NS
#define FD_NULL_NS -10005
#endif

#ifndef FSCONFIG_CMD_CREATE
#define FSCONFIG_CMD_CREATE 6
#endif

#ifndef FSMOUNT_NAMESPACE
#define FSMOUNT_NAMESPACE 0x00000002
#endif

#ifndef OPEN_TREE_NAMESPACE
#define OPEN_TREE_NAMESPACE (1 << 1)
#endif

#ifndef UNSHARE_EMPTY_MNTNS
#define UNSHARE_EMPTY_MNTNS 0x00100000
#endif

#ifndef PIDFD_GET_MNT_NAMESPACE
#define PIDFD_GET_MNT_NAMESPACE _IO(0xFF, 3)
#endif

#define NOBODY_UID 65534

/* Makes a copy of this binary report its effective uid, see below. */
#define REPORT_EUID_ARG "--report-euid"
#define REPORT_EUID_ROOT 10
#define REPORT_EUID_OTHER 11

/* Stack for the CLONE_FS helper in setns_null_shared_fs_struct. */
#define NULL_MNTNS_CLONE_STACK (64 * 1024)

static int sys_fchroot(int fd, unsigned int flags)
{
	return syscall(__NR_fchroot, fd, flags);
}

static int sys_fsopen(const char *fsname, unsigned int flags)
{
	return syscall(__NR_fsopen, fsname, flags);
}

static int sys_fsconfig(int fd, unsigned int cmd, const char *key,
			const void *value, int aux)
{
	return syscall(__NR_fsconfig, fd, cmd, key, value, aux);
}

static int sys_open_tree(int dfd, const char *path, unsigned int flags)
{
	return syscall(__NR_open_tree, dfd, path, flags);
}

static int sys_fsmount(int fd, unsigned int flags, unsigned int attr_flags)
{
	return syscall(__NR_fsmount, fd, flags, attr_flags);
}

static int sys_mount_setattr(int dfd, const char *path, unsigned int flags,
			     struct mount_attr *attr)
{
	return syscall(__NR_mount_setattr, dfd, path, flags, attr,
		       sizeof(*attr));
}

/*
 * Raw syscall: glibc's getcwd() rejects the kernel's "(unreachable)"
 * result and falls back to a generic implementation.
 */
static long sys_getcwd(char *buf, size_t size)
{
	return syscall(__NR_getcwd, buf, size);
}

static int drop_to_nobody(void)
{
	return setresuid(NOBODY_UID, NOBODY_UID, NOBODY_UID);
}

static int enter_null_mntns(void)
{
	return setns(FD_NULL_NS, CLONE_NEWNS);
}

/*
 * Runs before the test harness gets to see the arguments, in the setuid copy
 * of this binary that exec_reports_root() executes.
 */
__attribute__((constructor))
static void report_euid(int argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], REPORT_EUID_ARG))
		_exit(geteuid() == 0 ? REPORT_EUID_ROOT : REPORT_EUID_OTHER);
}

/*
 * Execute the setuid root binary @fd as nobody. Returns 1 if the setuid bit
 * was honoured, 0 if it was ignored, and -1 on failure.
 */
static int exec_reports_root(int fd)
{
	char *argv[] = { "null_mntns_test", REPORT_EUID_ARG, NULL };
	char *envp[] = { NULL };
	int status;
	pid_t pid;

	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		if (drop_to_nobody())
			_exit(1);
		syscall(__NR_execveat, fd, "", argv, envp, AT_EMPTY_PATH);
		_exit(1);
	}
	if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
		return -1;
	switch (WEXITSTATUS(status)) {
	case REPORT_EUID_ROOT:
		return 1;
	case REPORT_EUID_OTHER:
		return 0;
	default:
		return -1;
	}
}

/* Copy this binary to @path as a setuid executable. */
static int copy_self_setuid(const char *path)
{
	char buf[65536];
	int in, out, ret = -1;
	ssize_t n;

	in = open("/proc/self/exe", O_RDONLY);
	if (in < 0)
		return -1;
	out = open(path, O_WRONLY | O_CREAT | O_EXCL, 0755);
	if (out < 0)
		goto out_in;
	while ((n = read(in, buf, sizeof(buf))) > 0) {
		if (write(out, buf, n) != n)
			goto out_out;
	}
	if (n == 0)
		ret = fchmod(out, 04755);
out_out:
	close(out);
out_in:
	close(in);
	return ret;
}

/* Parked CLONE_FS child; dies with its parent so it never leaks. */
static int null_mntns_park(void *arg)
{
	pid_t parent = (pid_t)(long)arg;

	prctl(PR_SET_PDEATHSIG, SIGKILL);
	/* The parent may have died before the death signal was armed. */
	if (getppid() != parent)
		_exit(0);
	pause();
	return 0;
}

TEST(setns_null_nstype)
{
	if (geteuid() != 0)
		ASSERT_EQ(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0), 0);

	/* There is no namespace to infer the type from. */
	ASSERT_EQ(setns(FD_NULL_NS, 0), -1);
	ASSERT_EQ(errno, EINVAL);

	/* Only the mount namespace can be null so far. */
	ASSERT_EQ(setns(FD_NULL_NS, CLONE_NEWNET), -1);
	ASSERT_EQ(errno, EINVAL);
	ASSERT_EQ(setns(FD_NULL_NS, CLONE_NEWNS | CLONE_NEWNET), -1);
	ASSERT_EQ(errno, EINVAL);
}

TEST(setns_null_unprivileged)
{
	if (geteuid() == 0)
		ASSERT_EQ(drop_to_nobody(), 0);

	/* Without no_new_privs entering is not allowed... */
	ASSERT_EQ(enter_null_mntns(), -1);
	ASSERT_EQ(errno, EPERM);

	/* ... with no_new_privs set it is allowed. */
	ASSERT_EQ(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0), 0);
	ASSERT_EQ(enter_null_mntns(), 0);
}

TEST(setns_null_root_and_cwd)
{
	char buf[PATH_MAX];
	int rootfd, fd;

	rootfd = open("/", O_PATH | O_DIRECTORY);
	ASSERT_GE(rootfd, 0);

	ASSERT_EQ(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0), 0);
	ASSERT_EQ(enter_null_mntns(), 0);

	/* Like any mount namespace switch, root and cwd move: to failfs. */
	ASSERT_EQ(open("/etc/passwd", O_RDONLY), -1);
	ASSERT_EQ(errno, EOPNOTSUPP);
	ASSERT_EQ(open("etc/passwd", O_RDONLY), -1);
	ASSERT_EQ(errno, EOPNOTSUPP);
	ASSERT_GT(sys_getcwd(buf, sizeof(buf)), 0);
	ASSERT_EQ(strcmp(buf, "/"), 0);

	/* Descriptors held from before keep working. */
	fd = openat(rootfd, "etc/passwd", O_RDONLY);
	ASSERT_GE(fd, 0);
	close(fd);
	close(rootfd);
}

TEST(setns_null_ns_link)
{
	int procfd;

	procfd = open("/proc", O_PATH | O_DIRECTORY);
	ASSERT_GE(procfd, 0);

	ASSERT_EQ(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0), 0);
	ASSERT_EQ(enter_null_mntns(), 0);

	/* There is no mount namespace to name. */
	ASSERT_EQ(openat(procfd, "self/ns/mnt", O_RDONLY), -1);
	ASSERT_EQ(errno, ENOENT);

	/* The other namespaces are untouched. */
	ASSERT_EQ(faccessat(procfd, "self/ns/net", F_OK, 0), 0);
	close(procfd);
}

TEST(setns_null_fork_and_unshare)
{
	int procfd, status;
	pid_t pid;

	procfd = open("/proc", O_PATH | O_DIRECTORY);
	ASSERT_GE(procfd, 0);

	ASSERT_EQ(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0), 0);
	ASSERT_EQ(enter_null_mntns(), 0);

	/*
	 * Not being in any mount namespace is trivially cloned, so CLONE_NEWNS
	 * leaves the caller without one. The usual privilege check applies.
	 */
	if (geteuid() == 0) {
		ASSERT_EQ(unshare(CLONE_NEWNS), 0);
		ASSERT_EQ(openat(procfd, "self/ns/mnt", O_RDONLY), -1);
		ASSERT_EQ(errno, ENOENT);
	} else {
		ASSERT_EQ(unshare(CLONE_NEWNS), -1);
		ASSERT_EQ(errno, EPERM);
	}

	/* A failfs root counts as chrooted: no user namespaces either. */
	ASSERT_EQ(unshare(CLONE_NEWUSER), -1);
	ASSERT_EQ(errno, EPERM);

	/* Children are not in any mount namespace either. */
	pid = fork();
	ASSERT_GE(pid, 0);
	if (pid == 0) {
		if (openat(procfd, "self/ns/mnt", O_RDONLY) >= 0 ||
		    errno != ENOENT)
			_exit(1);
		_exit(0);
	}
	ASSERT_EQ(waitpid(pid, &status, 0), pid);
	ASSERT_TRUE(WIFEXITED(status));
	ASSERT_EQ(WEXITSTATUS(status), 0);
	close(procfd);
}

TEST(setns_null_no_mount_changes)
{
	struct mount_attr attr = { .attr_set = MOUNT_ATTR_RDONLY };
	int rootfd, fsfd, readyfd, treefd;

	if (geteuid() != 0)
		SKIP(return, "checking that privilege does not help requires root");

	rootfd = open("/", O_PATH | O_DIRECTORY);
	ASSERT_GE(rootfd, 0);
	/* An fscontext opened before, as if inherited from an ancestor. */
	fsfd = sys_fsopen("tmpfs", 0);
	ASSERT_GE(fsfd, 0);
	/* Likewise one that is ready to be mounted, and a detached mount. */
	readyfd = sys_fsopen("tmpfs", 0);
	ASSERT_GE(readyfd, 0);
	ASSERT_EQ(sys_fsconfig(readyfd, FSCONFIG_CMD_CREATE, NULL, NULL, 0), 0);
	treefd = sys_open_tree(rootfd, "", OPEN_TREE_CLONE | AT_EMPTY_PATH);
	ASSERT_GE(treefd, 0);

	ASSERT_EQ(enter_null_mntns(), 0);

	/* No mount state can change, however privileged the caller. */
	ASSERT_EQ(sys_fsopen("tmpfs", 0), -1);
	ASSERT_EQ(errno, EPERM);
	ASSERT_EQ(sys_fsconfig(fsfd, FSCONFIG_CMD_CREATE, NULL, NULL, 0), -1);
	ASSERT_EQ(errno, EPERM);
	ASSERT_EQ(sys_open_tree(rootfd, "", OPEN_TREE_CLONE | AT_EMPTY_PATH), -1);
	ASSERT_EQ(errno, EPERM);
	ASSERT_EQ(sys_open_tree(rootfd, "", OPEN_TREE_NAMESPACE | AT_EMPTY_PATH), -1);
	ASSERT_EQ(errno, EPERM);
	ASSERT_EQ(sys_fsmount(readyfd, 0, 0), -1);
	ASSERT_EQ(errno, EPERM);
	ASSERT_EQ(sys_fsmount(readyfd, FSMOUNT_NAMESPACE, 0), -1);
	ASSERT_EQ(errno, EPERM);
	ASSERT_EQ(sys_mount_setattr(treefd, "", AT_EMPTY_PATH, &attr), -1);
	ASSERT_EQ(errno, EPERM);

	close(treefd);
	close(readyfd);
	close(fsfd);
	close(rootfd);
}

TEST(setns_null_empty_mntns)
{
	char buf[PATH_MAX];
	int rootfd;

	if (geteuid() != 0)
		SKIP(return, "unshare() of a mount namespace requires CAP_SYS_ADMIN");

	rootfd = open("/", O_PATH | O_DIRECTORY);
	ASSERT_GE(rootfd, 0);

	ASSERT_EQ(enter_null_mntns(), 0);
	ASSERT_EQ(sys_fchroot(rootfd, 0), 0);
	ASSERT_EQ(fchdir(rootfd), 0);

	/*
	 * Unlike for CLONE_NEWNS there is no trivial way to do this: it asks
	 * for a root mount, with root and cwd reset to it.
	 */
	ASSERT_EQ(unshare(UNSHARE_EMPTY_MNTNS), -1);
	ASSERT_EQ(errno, EPERM);
	ASSERT_GT(sys_getcwd(buf, sizeof(buf)), 0);
	ASSERT_EQ(access("/proc/self", F_OK), 0);
	close(rootfd);
}

TEST(setns_null_statmount)
{
	struct statmount sm;
	uint64_t ids[4];
	int rootfd;

	rootfd = open("/", O_PATH | O_DIRECTORY);
	ASSERT_GE(rootfd, 0);
	ASSERT_GT(listmount(LSMT_ROOT, 0, 0, ids, 4, 0), 0);

	ASSERT_EQ(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0), 0);
	ASSERT_EQ(enter_null_mntns(), 0);

	/* Without a namespace id these are about the caller's own. */
	ASSERT_EQ(listmount(LSMT_ROOT, 0, 0, ids, 4, 0), -1);
	ASSERT_EQ(errno, ENOENT);
	ASSERT_EQ(statmount(ids[0], 0, 0, STATMOUNT_MNT_BASIC, &sm, sizeof(sm), 0), -1);
	ASSERT_EQ(errno, ENOENT);

	/* A file descriptor names the mount without any namespace. */
	ASSERT_EQ(statmount(0, 0, rootfd, STATMOUNT_SB_BASIC, &sm, sizeof(sm),
			    STATMOUNT_BY_FD), 0);
	close(rootfd);
}

TEST(setns_null_ignores_setuid)
{
	char template[] = "/tmp/null_mntns_test.XXXXXX";
	char path[sizeof(template) + sizeof("/suid")];
	int rootfd, suidfd;

	if (geteuid() != 0)
		SKIP(return, "creating a setuid root binary requires root");

	/*
	 * From the original mount namespace, which stays alive: the setuid
	 * binary needs a root where its interpreter can be found.
	 */
	rootfd = open("/", O_PATH | O_DIRECTORY);
	ASSERT_GE(rootfd, 0);

	ASSERT_EQ(unshare(CLONE_NEWNS), 0);
	ASSERT_EQ(mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL), 0);
	ASSERT_NE(mkdtemp(template), NULL);
	ASSERT_EQ(mount("tmpfs", template, "tmpfs", 0, "mode=0755"), 0);
	snprintf(path, sizeof(path), "%s/suid", template);
	ASSERT_EQ(copy_self_setuid(path), 0);
	suidfd = open(path, O_PATH);
	ASSERT_GE(suidfd, 0);

	/* The setuid bit works on a mount in the caller's namespace. */
	ASSERT_EQ(exec_reports_root(suidfd), 1);

	/*
	 * Nothing else is in the mount namespace, so leaving it unmounts the
	 * tmpfs. A mount without a namespace must not be taken for one of a
	 * caller without a namespace.
	 */
	ASSERT_EQ(enter_null_mntns(), 0);
	ASSERT_EQ(sys_fchroot(rootfd, 0), 0);
	ASSERT_EQ(exec_reports_root(suidfd), 0);

	ASSERT_EQ(fchdir(rootfd), 0);
	rmdir(template);
	close(suidfd);
	close(rootfd);
}

TEST(setns_null_rmdir_mountpoint)
{
	char template[] = "/tmp/null_mntns_test.XXXXXX";
	const char *name = template + strlen("/tmp/");
	int tmpfd, nsfd;

	if (geteuid() != 0)
		SKIP(return, "mounting tmpfs requires CAP_SYS_ADMIN");

	/* A private mount namespace so the test mount never leaks. */
	ASSERT_EQ(unshare(CLONE_NEWNS), 0);
	ASSERT_EQ(mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL), 0);

	tmpfd = open("/tmp", O_PATH | O_DIRECTORY);
	ASSERT_GE(tmpfd, 0);
	ASSERT_NE(mkdtemp(template), NULL);
	ASSERT_EQ(mount("tmpfs", template, "tmpfs", 0, NULL), 0);
	/* Pin the namespace, or leaving it would take the mount with it. */
	nsfd = open("/proc/self/ns/mnt", O_RDONLY);
	ASSERT_GE(nsfd, 0);

	ASSERT_EQ(enter_null_mntns(), 0);

	/*
	 * A mount in another namespace would be detached by rmdir; without
	 * a mount namespace the mountpoint counts as local and stays.
	 */
	ASSERT_EQ(unlinkat(tmpfd, name, AT_REMOVEDIR), -1);
	ASSERT_EQ(errno, EBUSY);
	close(nsfd);
	close(tmpfd);
}

TEST(setns_null_and_back)
{
	int nsfd, fd;

	if (geteuid() != 0)
		SKIP(return, "joining a mount namespace requires CAP_SYS_ADMIN");

	nsfd = open("/proc/self/ns/mnt", O_RDONLY);
	ASSERT_GE(nsfd, 0);

	ASSERT_EQ(enter_null_mntns(), 0);
	ASSERT_EQ(open("/etc/passwd", O_RDONLY), -1);

	/* setns() into a real mount namespace is the way out. */
	ASSERT_EQ(setns(nsfd, CLONE_NEWNS), 0);
	fd = open("/etc/passwd", O_RDONLY);
	ASSERT_GE(fd, 0);
	close(fd);
	close(nsfd);
}

TEST(setns_null_twice)
{
	char buf[PATH_MAX];
	int tmpfd;

	tmpfd = open("/tmp", O_PATH | O_DIRECTORY);
	ASSERT_GE(tmpfd, 0);

	if (geteuid() == 0)
		ASSERT_EQ(drop_to_nobody(), 0);
	ASSERT_EQ(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0), 0);

	ASSERT_EQ(enter_null_mntns(), 0);

	/* Move cwd back onto a real directory in between. */
	ASSERT_EQ(fchdir(tmpfd), 0);
	ASSERT_GT(sys_getcwd(buf, sizeof(buf)), 0);
	ASSERT_NE(strcmp(buf, "/"), 0);

	/*
	 * Leaving again succeeds and resets root and cwd as usual: with the
	 * root already on failfs there is no ".." barrier to lift.
	 */
	ASSERT_EQ(enter_null_mntns(), 0);
	ASSERT_GT(sys_getcwd(buf, sizeof(buf)), 0);
	ASSERT_EQ(strcmp(buf, "/"), 0);
	close(tmpfd);
}

TEST(setns_pidfd_target_without_mntns)
{
	int procfd, pidfd, pipefd[2];
	char c;
	pid_t pid;

	procfd = open("/proc", O_PATH | O_DIRECTORY);
	ASSERT_GE(procfd, 0);
	ASSERT_EQ(pipe(pipefd), 0);
	ASSERT_EQ(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0), 0);

	pid = fork();
	ASSERT_GE(pid, 0);
	if (pid == 0) {
		close(pipefd[0]);
		prctl(PR_SET_PDEATHSIG, SIGKILL);
		if (enter_null_mntns())
			_exit(1);
		if (write(pipefd[1], "x", 1) != 1)
			_exit(1);
		pause();
		_exit(0);
	}
	close(pipefd[1]);
	ASSERT_EQ(read(pipefd[0], &c, 1), 1);

	pidfd = syscall(__NR_pidfd_open, pid, 0);
	ASSERT_GE(pidfd, 0);

	/* There is no mount namespace to get, as with /proc/PID/ns/mnt. */
	ASSERT_EQ(ioctl(pidfd, PIDFD_GET_MNT_NAMESPACE, 0), -1);
	ASSERT_EQ(errno, ENOENT);

	/*
	 * Joining the mount namespace of a task that is not in any leaves
	 * the caller's own, as setns(FD_NULL_NS) would.
	 */
	ASSERT_EQ(setns(pidfd, CLONE_NEWNS), 0);
	ASSERT_EQ(openat(procfd, "self/ns/mnt", O_RDONLY), -1);
	ASSERT_EQ(errno, ENOENT);
	ASSERT_EQ(open("/etc/passwd", O_RDONLY), -1);
	ASSERT_EQ(errno, EOPNOTSUPP);

	ASSERT_EQ(kill(pid, SIGKILL), 0);
	ASSERT_EQ(waitpid(pid, NULL, 0), pid);
	close(pidfd);
	close(procfd);
}

TEST(setns_pidfd_userns_target_without_mntns)
{
	int procfd, pidfd, pipefd[2];
	char c;
	pid_t pid;

	procfd = open("/proc", O_PATH | O_DIRECTORY);
	ASSERT_GE(procfd, 0);
	ASSERT_EQ(pipe(pipefd), 0);

	if (geteuid() == 0)
		ASSERT_EQ(drop_to_nobody(), 0);
	/* Changing the uid cleared this, but the child has to be accessible. */
	ASSERT_EQ(prctl(PR_SET_DUMPABLE, 1, 0, 0, 0), 0);

	/* A child privileged in a user namespace of its own. */
	pid = fork();
	ASSERT_GE(pid, 0);
	if (pid == 0) {
		close(pipefd[0]);
		prctl(PR_SET_PDEATHSIG, SIGKILL);
		if (unshare(CLONE_NEWUSER))
			c = 's';
		else if (enter_null_mntns())
			c = 'f';
		else
			c = 'x';
		if (write(pipefd[1], &c, 1) != 1)
			_exit(1);
		pause();
		_exit(0);
	}
	close(pipefd[1]);
	ASSERT_EQ(read(pipefd[0], &c, 1), 1);
	if (c == 's') {
		kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);
		SKIP(return, "unprivileged user namespaces are not available");
	}
	ASSERT_EQ(c, 'x');

	pidfd = syscall(__NR_pidfd_open, pid, 0);
	ASSERT_GE(pidfd, 0);

	/*
	 * The caller has CAP_SYS_CHROOT in the user namespace it joins along
	 * the way. That is enough, as it is when the target has a mount
	 * namespace: no_new_privs is not needed.
	 */
	ASSERT_EQ(setns(pidfd, CLONE_NEWUSER | CLONE_NEWNS), 0);
	ASSERT_EQ(openat(procfd, "self/ns/mnt", O_RDONLY), -1);
	ASSERT_EQ(errno, ENOENT);

	ASSERT_EQ(kill(pid, SIGKILL), 0);
	ASSERT_EQ(waitpid(pid, NULL, 0), pid);
	close(pidfd);
	close(procfd);
}

TEST(setns_null_root_not_invariant)
{
	int rootfd, fd;

	if (geteuid() != 0)
		SKIP(return, "fchroot() to a real directory requires CAP_SYS_CHROOT");

	rootfd = open("/", O_PATH | O_DIRECTORY);
	ASSERT_GE(rootfd, 0);

	ASSERT_EQ(enter_null_mntns(), 0);

	/*
	 * The failfs root is only where setns() leaves the task, not an
	 * invariant of the null mount namespace: root and cwd can be set
	 * to real directories again.
	 */
	ASSERT_EQ(sys_fchroot(rootfd, 0), 0);
	ASSERT_EQ(fchdir(rootfd), 0);
	fd = open("/etc/passwd", O_RDONLY);
	ASSERT_GE(fd, 0);
	close(fd);

	/* Still without a mount namespace. */
	ASSERT_EQ(open("/proc/self/ns/mnt", O_RDONLY), -1);
	ASSERT_EQ(errno, ENOENT);
	close(rootfd);
}

TEST(setns_null_rejected_when_chrooted)
{
	char template[] = "/tmp/null_mntns_test.XXXXXX";
	int tmpfd;

	if (geteuid() != 0)
		SKIP(return, "chroot() requires CAP_SYS_CHROOT");

	tmpfd = open("/tmp", O_PATH | O_DIRECTORY);
	ASSERT_GE(tmpfd, 0);
	ASSERT_NE(mkdtemp(template), NULL);
	ASSERT_EQ(chroot(template), 0);
	ASSERT_EQ(chdir("/"), 0);

	/* Remove the jail while still privileged; sticky /tmp blocks nobody. */
	unlinkat(tmpfd, template + strlen("/tmp/"), AT_REMOVEDIR);

	ASSERT_EQ(drop_to_nobody(), 0);
	ASSERT_EQ(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0), 0);

	/* Moving to the failfs root must not lift the ".." barrier. */
	ASSERT_EQ(enter_null_mntns(), -1);
	ASSERT_EQ(errno, EPERM);
}

TEST(setns_null_shared_fs_struct)
{
	char stack[NULL_MNTNS_CLONE_STACK];
	pid_t pid;

	if (geteuid() == 0)
		ASSERT_EQ(drop_to_nobody(), 0);

	/* A CLONE_FS sibling shares the fs_struct: bump fs->users to 2. */
	pid = clone(null_mntns_park, stack + sizeof(stack), CLONE_FS | SIGCHLD,
		    (void *)(long)getpid());
	ASSERT_GE(pid, 0);

	ASSERT_EQ(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0), 0);

	/* The sibling would be left behind on the old root. */
	ASSERT_EQ(enter_null_mntns(), -1);
	ASSERT_EQ(errno, EINVAL);

	ASSERT_EQ(kill(pid, SIGKILL), 0);
	ASSERT_EQ(waitpid(pid, NULL, 0), pid);
}

TEST_HARNESS_MAIN
