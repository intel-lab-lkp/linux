// SPDX-License-Identifier: GPL-2.0
/*
 * Test fs.fuse.userns_mounts_disabled.
 *
 * The locked variant sets the sysctl to 2, which can't be undone until
 * reboot. It only runs if the sysctl already is 2 or if
 * FUSE_USERNS_MOUNTS_TEST_LOCK=1 is set in the environment.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <linux/mount.h>

#include "../../kselftest_harness.h"
#include "../wrappers.h"

#define SYSCTL_PATH "/proc/sys/fs/fuse/userns_mounts_disabled"
#define FUSE_DEV_PATH "/dev/fuse"
#define LOCK_ENV "FUSE_USERNS_MOUNTS_TEST_LOCK"
#define MOUNTPOINT_TEMPLATE "/tmp/fuse_userns_XXXXXX"
#define FUSE_ROOTMODE "40000"

#define CUSE_DEV_PATH "/dev/cuse"

/* Mirrors enum fuse_userns_mounts in fs/fuse/fuse_i.h. */
enum fuse_userns_mounts {
	FUSE_USERNS_MOUNTS_ALLOWED	= 0,
	FUSE_USERNS_MOUNTS_REFUSED	= 1,
	FUSE_USERNS_MOUNTS_LOCKED	= 2,
};

/* Exit code of a child that couldn't set up its namespaces. */
#define CHILD_SETUP_FAILED	255

static int write_file(const char *path, const char *buf)
{
	ssize_t ret;
	int fd;

	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	ret = write(fd, buf, strlen(buf));
	if (ret < 0)
		ret = -errno;
	else if ((size_t)ret != strlen(buf))
		ret = -EIO;
	else
		ret = 0;
	close(fd);
	return ret;
}

static int read_sysctl(unsigned int *val)
{
	char buf[32] = {};
	ssize_t ret;
	int fd;

	fd = open(SYSCTL_PATH, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	ret = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (ret < 0)
		return -errno;
	if (sscanf(buf, "%u", val) != 1)
		return -EINVAL;
	return 0;
}

static int write_sysctl(unsigned int val)
{
	char buf[32];

	snprintf(buf, sizeof(buf), "%u", val);
	return write_file(SYSCTL_PATH, buf);
}

/* Become root in a new user and mount namespace. */
static int enter_userns(void)
{
	if (unshare(CLONE_NEWUSER | CLONE_NEWNS))
		return -errno;
	if (write_file("/proc/self/setgroups", "deny") ||
	    write_file("/proc/self/uid_map", "0 0 1") ||
	    write_file("/proc/self/gid_map", "0 0 1"))
		return -EPERM;
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL))
		return -errno;
	return 0;
}

/* Stay in the initial user namespace but don't touch the caller's mounts. */
static int enter_mntns(void)
{
	if (unshare(CLONE_NEWNS))
		return -errno;
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL))
		return -errno;
	return 0;
}

/* Returns 0 or -errno of the mount. Nobody serves the connection. */
static int mount_fuse_legacy(const char *target)
{
	char opts[128];
	int fd, ret = 0;

	fd = open(FUSE_DEV_PATH, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return -errno;

	snprintf(opts, sizeof(opts), "fd=%d,rootmode=%s,user_id=0,group_id=0",
		 fd, FUSE_ROOTMODE);
	if (mount("fuse", target, "fuse", 0, opts))
		ret = -errno;
	else if (umount2(target, MNT_DETACH))
		ret = -errno;

	close(fd);
	return ret;
}

/*
 * Open a fuse fs_context with everything but the create command. The
 * connection dies with the last reference to /dev/fuse, so @dev_fd has to
 * stay open until the superblock exists.
 */
static int fuse_fs_context(int *dev_fd)
{
	int fd, fs_fd, ret;

	fd = open(FUSE_DEV_PATH, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return -errno;

	fs_fd = sys_fsopen("fuse", FSOPEN_CLOEXEC);
	if (fs_fd < 0) {
		ret = -errno;
		close(fd);
		return ret;
	}

	if (sys_fsconfig(fs_fd, FSCONFIG_SET_FD, "fd", NULL, fd) ||
	    sys_fsconfig(fs_fd, FSCONFIG_SET_STRING, "rootmode", FUSE_ROOTMODE, 0) ||
	    sys_fsconfig(fs_fd, FSCONFIG_SET_STRING, "user_id", "0", 0) ||
	    sys_fsconfig(fs_fd, FSCONFIG_SET_STRING, "group_id", "0", 0)) {
		ret = -errno;
		close(fs_fd);
		close(fd);
		return ret;
	}

	*dev_fd = fd;
	return fs_fd;
}

/* Create the superblock and a detached mount; returns 0 or -errno. */
static int fuse_fs_context_create(int fs_fd)
{
	int mnt_fd;

	if (sys_fsconfig(fs_fd, FSCONFIG_CMD_CREATE, NULL, NULL, 0))
		return -errno;

	mnt_fd = sys_fsmount(fs_fd, FSMOUNT_CLOEXEC, 0);
	if (mnt_fd < 0)
		return -errno;

	close(mnt_fd);
	return 0;
}

static int mount_fuse_new(void)
{
	int fs_fd, dev_fd, ret;

	fs_fd = fuse_fs_context(&dev_fd);
	if (fs_fd < 0)
		return fs_fd;

	ret = fuse_fs_context_create(fs_fd);
	close(fs_fd);
	close(dev_fd);
	return ret;
}

static int send_fds(int sock, const int *fds, int nfds)
{
	char cbuf[CMSG_SPACE(2 * sizeof(int))] = {};
	char c = 'x';
	struct iovec iov = { .iov_base = &c, .iov_len = 1 };
	struct msghdr msg = {
		.msg_iov = &iov,
		.msg_iovlen = 1,
		.msg_control = cbuf,
		.msg_controllen = CMSG_SPACE(nfds * sizeof(int)),
	};
	struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);

	cmsg->cmsg_level = SOL_SOCKET;
	cmsg->cmsg_type = SCM_RIGHTS;
	cmsg->cmsg_len = CMSG_LEN(nfds * sizeof(int));
	memcpy(CMSG_DATA(cmsg), fds, nfds * sizeof(int));

	return sendmsg(sock, &msg, 0) == 1 ? 0 : -errno;
}

static int recv_fds(int sock, int *fds, int nfds)
{
	char cbuf[CMSG_SPACE(2 * sizeof(int))] = {};
	char c;
	struct iovec iov = { .iov_base = &c, .iov_len = 1 };
	struct msghdr msg = {
		.msg_iov = &iov,
		.msg_iovlen = 1,
		.msg_control = cbuf,
		.msg_controllen = CMSG_SPACE(nfds * sizeof(int)),
	};
	struct cmsghdr *cmsg;

	if (recvmsg(sock, &msg, MSG_CMSG_CLOEXEC) != 1)
		return -EBADMSG;

	cmsg = CMSG_FIRSTHDR(&msg);
	if (!cmsg || cmsg->cmsg_type != SCM_RIGHTS ||
	    cmsg->cmsg_len != CMSG_LEN(nfds * sizeof(int)))
		return -EBADMSG;

	memcpy(fds, CMSG_DATA(cmsg), nfds * sizeof(int));
	return 0;
}

enum child_op {
	MOUNT_LEGACY,
	MOUNT_NEW,
	SEND_FS_CONTEXT,
	WRITE_SYSCTL,
	OPEN_CUSE,
};

/*
 * Run @op in a child, in a new user namespace if @userns is set.
 * Returns 0 or -errno of the operation, or -CHILD_SETUP_FAILED.
 */
static int run_child(bool userns, enum child_op op, const char *target,
		     int sock)
{
	unsigned int val;
	int status, ret, fds[2];
	pid_t pid;

	pid = fork();
	if (pid < 0)
		return -errno;

	if (pid == 0) {
		ret = userns ? enter_userns() : enter_mntns();
		if (ret)
			_exit(CHILD_SETUP_FAILED);

		switch (op) {
		case MOUNT_LEGACY:
			ret = mount_fuse_legacy(target);
			break;
		case MOUNT_NEW:
			ret = mount_fuse_new();
			break;
		case SEND_FS_CONTEXT:
			fds[0] = fuse_fs_context(&fds[1]);
			ret = fds[0] < 0 ? fds[0] : send_fds(sock, fds, 2);
			break;
		case WRITE_SYSCTL:
			ret = read_sysctl(&val);
			if (!ret)
				ret = write_sysctl(val);
			break;
		case OPEN_CUSE:
			/* Starts a cuse server; closing it tears it down again. */
			ret = open(CUSE_DEV_PATH, O_RDWR | O_CLOEXEC);
			if (ret < 0)
				ret = -errno;
			else
				ret = close(ret);
			break;
		}
		_exit(-ret);
	}

	if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
		return -ECHILD;
	return -WEXITSTATUS(status);
}

static bool lock_requested(void)
{
	const char *env = getenv(LOCK_ENV);

	return env && !strcmp(env, "1");
}

TEST(sysctl_invalid_values)
{
	const char *invalid[] = { "3", "4294967295", "-1", "abc" };
	unsigned int before, after;
	size_t i;
	int ret;

	if (geteuid())
		SKIP(return, "must be run as root");
	if (read_sysctl(&before))
		SKIP(return, SYSCTL_PATH " not available");

	for (i = 0; i < ARRAY_SIZE(invalid); i++) {
		ret = write_file(SYSCTL_PATH, invalid[i]);
		if (ret != -EINVAL)
			TH_LOG("writing \"%s\" returned %d", invalid[i], ret);
		EXPECT_EQ(ret, -EINVAL);
	}

	ASSERT_EQ(read_sysctl(&after), 0);
	EXPECT_EQ(after, before);
}

TEST(sysctl_userns_write)
{
	unsigned int before, after;
	int ret;

	if (geteuid())
		SKIP(return, "must be run as root");
	if (read_sysctl(&before))
		SKIP(return, SYSCTL_PATH " not available");

	/*
	 * Root in the user namespace is global root, so it passes the
	 * permission check on the file and only rewrites the current value.
	 * Lacking CAP_SYS_ADMIN in the initial user namespace must stop it.
	 */
	ret = run_child(true, WRITE_SYSCTL, NULL, -1);
	if (ret == -CHILD_SETUP_FAILED)
		SKIP(return, "cannot create a user namespace");
	EXPECT_EQ(ret, -EPERM);

	ASSERT_EQ(read_sysctl(&after), 0);
	EXPECT_EQ(after, before);
}

FIXTURE(fuse_userns) {
	char mountpoint[sizeof(MOUNTPOINT_TEMPLATE)];
	unsigned int orig;
};

FIXTURE_VARIANT(fuse_userns) {
	unsigned int state;
	int userns_mount_ret;
};

FIXTURE_VARIANT_ADD(fuse_userns, allowed) {
	.state = FUSE_USERNS_MOUNTS_ALLOWED,
	.userns_mount_ret = 0,
};

FIXTURE_VARIANT_ADD(fuse_userns, refused) {
	.state = FUSE_USERNS_MOUNTS_REFUSED,
	.userns_mount_ret = -EPERM,
};

/* Keep this one last: nothing can unlock the sysctl after it ran. */
FIXTURE_VARIANT_ADD(fuse_userns, locked) {
	.state = FUSE_USERNS_MOUNTS_LOCKED,
	.userns_mount_ret = -EPERM,
};

FIXTURE_SETUP(fuse_userns)
{
	strcpy(self->mountpoint, MOUNTPOINT_TEMPLATE);
	self->orig = FUSE_USERNS_MOUNTS_LOCKED;

	if (geteuid())
		SKIP(return, "must be run as root");
	if (read_sysctl(&self->orig))
		SKIP(return, SYSCTL_PATH " not available");
	if (access(FUSE_DEV_PATH, R_OK | W_OK))
		SKIP(return, FUSE_DEV_PATH " not available");

	if (self->orig == FUSE_USERNS_MOUNTS_LOCKED &&
	    variant->state != FUSE_USERNS_MOUNTS_LOCKED)
		SKIP(return, "sysctl is locked");
	if (variant->state == FUSE_USERNS_MOUNTS_LOCKED &&
	    self->orig != FUSE_USERNS_MOUNTS_LOCKED && !lock_requested())
		SKIP(return, "set " LOCK_ENV "=1 to lock the sysctl until reboot");

	ASSERT_EQ(write_sysctl(variant->state), 0);
	ASSERT_NE(mkdtemp(self->mountpoint), NULL);
}

FIXTURE_TEARDOWN(fuse_userns)
{
	if (self->orig != FUSE_USERNS_MOUNTS_LOCKED)
		write_sysctl(self->orig);
	rmdir(self->mountpoint);
}

TEST_F(fuse_userns, sysctl_writes)
{
	unsigned int val, i;

	for (i = FUSE_USERNS_MOUNTS_ALLOWED; i <= FUSE_USERNS_MOUNTS_REFUSED; i++) {
		if (variant->state == FUSE_USERNS_MOUNTS_LOCKED) {
			EXPECT_EQ(write_sysctl(i), -EPERM);
		} else {
			EXPECT_EQ(write_sysctl(i), 0);
			ASSERT_EQ(read_sysctl(&val), 0);
			EXPECT_EQ(val, i);
		}
	}

	/* Writing the current value is always fine. */
	EXPECT_EQ(write_sysctl(variant->state), 0);
	ASSERT_EQ(read_sysctl(&val), 0);
	EXPECT_EQ(val, variant->state);
}

TEST_F(fuse_userns, userns_mount)
{
	int ret;

	ret = run_child(true, MOUNT_LEGACY, self->mountpoint, -1);
	if (ret == -CHILD_SETUP_FAILED)
		SKIP(return, "cannot create a user namespace");
	EXPECT_EQ(ret, variant->userns_mount_ret);
}

TEST_F(fuse_userns, userns_fsmount)
{
	int ret;

	ret = run_child(true, MOUNT_NEW, NULL, -1);
	if (ret == -CHILD_SETUP_FAILED)
		SKIP(return, "cannot create a user namespace");
	EXPECT_EQ(ret, variant->userns_mount_ret);
}

TEST_F(fuse_userns, init_userns_mount)
{
	EXPECT_EQ(run_child(false, MOUNT_LEGACY, self->mountpoint, -1), 0);
}

TEST_F(fuse_userns, init_userns_fsmount)
{
	EXPECT_EQ(run_child(false, MOUNT_NEW, NULL, -1), 0);
}

/*
 * The fs_context is opened in a user namespace and created by root in the
 * initial one. The superblock would belong to the user namespace, so it's
 * refused just the same.
 */
TEST_F(fuse_userns, userns_fs_context_created_by_init_userns)
{
	int sock[2], fds[2], ret;

	ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sock), 0);

	ret = run_child(true, SEND_FS_CONTEXT, NULL, sock[1]);
	close(sock[1]);
	if (ret == -CHILD_SETUP_FAILED) {
		close(sock[0]);
		SKIP(return, "cannot create a user namespace");
	}
	ASSERT_EQ(ret, 0);

	ret = recv_fds(sock[0], fds, 2);
	close(sock[0]);
	ASSERT_EQ(ret, 0);

	EXPECT_EQ(fuse_fs_context_create(fds[0]), variant->userns_mount_ret);
	close(fds[0]);
	close(fds[1]);
}

TEST_F(fuse_userns, userns_cuse)
{
	int ret;

	if (access(CUSE_DEV_PATH, R_OK | W_OK))
		SKIP(return, CUSE_DEV_PATH " not available");

	ret = run_child(true, OPEN_CUSE, NULL, -1);
	if (ret == -CHILD_SETUP_FAILED)
		SKIP(return, "cannot create a user namespace");
	EXPECT_EQ(ret, variant->userns_mount_ret);
}

TEST_F(fuse_userns, init_userns_cuse)
{
	if (access(CUSE_DEV_PATH, R_OK | W_OK))
		SKIP(return, CUSE_DEV_PATH " not available");

	EXPECT_EQ(run_child(false, OPEN_CUSE, NULL, -1), 0);
}

TEST_HARNESS_MAIN
