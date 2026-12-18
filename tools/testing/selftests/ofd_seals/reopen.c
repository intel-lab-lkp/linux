// SPDX-License-Identifier: GPL-2.0
/*
 * F_OFD_SEAL_REOPEN: no new open file can be made from a sealed one.
 *
 * The ways from an open file to another open file of the same object that
 * walk no name are tried before the seal, where they have to work, and after,
 * where they have to fail with EPERM: the links in /proc/<pid>/fd and what
 * leads to them, an empty path, exec of the descriptor, linkat(), a file
 * handle and io_uring's openat. What only looks has to go on working.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <linux/kcm.h>
#include <linux/sockios.h>

#include "../kselftest_harness.h"
#include "ofd_seals_test.h"

static void fd_link(char *buf, size_t len, const char *task, int fd)
{
	snprintf(buf, len, "/proc/%s/fd/%d", task, fd);
}

/* open() and close again: 0, or the errno. */
static int try_open(const char *path, int flags)
{
	int fd = open(path, flags | O_CLOEXEC, 0600);

	if (fd < 0)
		return errno;
	close(fd);
	return 0;
}

static int try_openat_empty(int dfd, int flags)
{
	int fd = openat(dfd, "", flags | O_EMPTYPATH | O_CLOEXEC);

	if (fd < 0)
		return errno;
	close(fd);
	return 0;
}

FIXTURE(reopen)
{
	char dir[64];
	char path[128];
	char link[128];
	int fd;
};

FIXTURE_SETUP(reopen)
{
	strcpy(self->dir, "/tmp/ofd_reopen.XXXXXX");
	ASSERT_NE(NULL, mkdtemp(self->dir));
	snprintf(self->path, sizeof(self->path), "%s/file", self->dir);
	snprintf(self->link, sizeof(self->link), "%s/link", self->dir);
	self->fd = open(self->path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
	ASSERT_LE(0, self->fd);
	ASSERT_EQ(5, write(self->fd, "hello", 5));
}

FIXTURE_TEARDOWN(reopen)
{
	char other[160];

	close(self->fd);
	unlink(self->link);
	snprintf(other, sizeof(other), "%s/name", self->dir);
	unlink(other);
	unlink(self->path);
	rmdir(self->dir);
}

/* Every way in works while there is no seal. */
TEST_F(reopen, works_without_seal)
{
	char p[64], dev[64];

	fd_link(p, sizeof(p), "self", self->fd);
	EXPECT_EQ(0, try_open(p, O_RDONLY));
	EXPECT_EQ(0, try_open(p, O_WRONLY));
	EXPECT_EQ(0, try_open(p, O_PATH));
	EXPECT_EQ(0, try_openat_empty(self->fd, O_RDONLY));
	EXPECT_EQ(0, try_openat_empty(self->fd, O_PATH));
	fd_link(p, sizeof(p), "thread-self", self->fd);
	EXPECT_EQ(0, try_open(p, O_RDONLY));

	snprintf(dev, sizeof(dev), "/dev/fd/%d", self->fd);
	if (!access("/dev/fd", F_OK))
		EXPECT_EQ(0, try_open(dev, O_RDONLY));

	/* A chain of links that ends at the link in /proc. */
	fd_link(p, sizeof(p), "self", self->fd);
	ASSERT_EQ(0, symlink(p, self->link));
	EXPECT_EQ(0, try_open(self->link, O_RDONLY));
	EXPECT_EQ(0, seals_of(self->fd));
}

TEST_F(reopen, open_is_refused)
{
	char p[64], dev[64];

	EXPECT_EQ(0, seal(self->fd, F_OFD_SEAL_REOPEN));
	EXPECT_EQ(F_OFD_SEAL_REOPEN, seals_of(self->fd));

	fd_link(p, sizeof(p), "self", self->fd);
	EXPECT_EQ(EPERM, try_open(p, O_RDONLY));
	EXPECT_EQ(EPERM, try_open(p, O_WRONLY));
	EXPECT_EQ(EPERM, try_open(p, O_RDWR));
	EXPECT_EQ(EPERM, try_open(p, O_PATH));
	EXPECT_EQ(EPERM, try_open(p, O_RDONLY | O_CREAT));
	EXPECT_EQ(EPERM, try_openat_empty(self->fd, O_RDONLY));
	EXPECT_EQ(EPERM, try_openat_empty(self->fd, O_PATH));

	fd_link(p, sizeof(p), "thread-self", self->fd);
	EXPECT_EQ(EPERM, try_open(p, O_RDONLY));

	snprintf(dev, sizeof(dev), "/dev/fd/%d", self->fd);
	if (!access("/dev/fd", F_OK))
		EXPECT_EQ(EPERM, try_open(dev, O_RDONLY));

	/* A chain of links that ends at the link in /proc. */
	fd_link(p, sizeof(p), "self", self->fd);
	ASSERT_EQ(0, symlink(p, self->link));
	EXPECT_EQ(EPERM, try_open(self->link, O_RDONLY));

	/* The name still opens: the seal is on the open file, not the inode. */
	EXPECT_EQ(0, try_open(self->path, O_RDONLY));

	/* And the open file is as good as before. */
	EXPECT_EQ(0, lseek(self->fd, 0, SEEK_SET));
	EXPECT_EQ(5, read(self->fd, dev, 5));
}

TEST_F(reopen, looks_go_on)
{
	char p[64], buf[PATH_MAX];
	struct stat st;

	ASSERT_EQ(0, seal(self->fd, F_OFD_SEAL_REOPEN));
	fd_link(p, sizeof(p), "self", self->fd);

	EXPECT_EQ(0, stat(p, &st));
	EXPECT_EQ(5, st.st_size);
	EXPECT_EQ(0, lstat(p, &st));
	EXPECT_EQ(0, fstatat(self->fd, "", &st, AT_EMPTY_PATH));
	EXPECT_EQ(0, fstat(self->fd, &st));
	EXPECT_EQ(0, access(p, F_OK));
	EXPECT_LT(0, readlink(p, buf, sizeof(buf)));

	/* Whether it could be opened is not a look. */
	EXPECT_EQ(-1, access(p, R_OK));
	EXPECT_EQ(EPERM, errno);
}

/* Only stat(), access() with F_OK and readlink() count as a look. */
TEST_F(reopen, other_reads_through_the_link_are_refused)
{
	char p[64], buf[64];
	struct statfs sfs;

	fd_link(p, sizeof(p), "self", self->fd);
	ASSERT_EQ(0, statfs(p, &sfs));
	ASSERT_EQ(0, seal(self->fd, F_OFD_SEAL_REOPEN));

	EXPECT_EQ(-1, statfs(p, &sfs));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, getxattr(p, "user.none", buf, sizeof(buf)));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, listxattr(p, buf, sizeof(buf)));
	EXPECT_EQ(EPERM, errno);

	/* The descriptor itself answers all of them. */
	EXPECT_EQ(0, fstatfs(self->fd, &sfs));
	EXPECT_LE(0, flistxattr(self->fd, NULL, 0));
}

TEST_F(reopen, path_calls_that_change_are_refused)
{
	char p[64], name[160];
	int ifd;

	ASSERT_EQ(0, seal(self->fd, F_OFD_SEAL_REOPEN));
	fd_link(p, sizeof(p), "self", self->fd);
	snprintf(name, sizeof(name), "%s/name", self->dir);

	EXPECT_EQ(-1, truncate(p, 0));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, chmod(p, 0644));
	EXPECT_EQ(EPERM, errno);
#ifdef SYS_fchmodat2
	EXPECT_EQ(-1, syscall(SYS_fchmodat2, self->fd, "", 0644, AT_EMPTY_PATH));
	EXPECT_EQ(EPERM, errno);
#endif

	/* A new name would be a way to open it again. */
	EXPECT_EQ(-1, linkat(self->fd, "", AT_FDCWD, name, AT_EMPTY_PATH));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, linkat(AT_FDCWD, p, AT_FDCWD, name, AT_SYMLINK_FOLLOW));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, access(name, F_OK));

	ifd = inotify_init1(IN_CLOEXEC);
	if (ifd >= 0) {
		EXPECT_EQ(-1, inotify_add_watch(ifd, p, IN_MODIFY));
		EXPECT_EQ(EPERM, errno);
		close(ifd);
	}
}

TEST_F(reopen, linkat_works_without_seal)
{
	char name[160];

	snprintf(name, sizeof(name), "%s/name", self->dir);
	ASSERT_EQ(0, linkat(self->fd, "", AT_FDCWD, name, AT_EMPTY_PATH));
}

/*
 * A mount of one file that is attached nowhere yet gets a name when it is
 * attached, and the name opens the file again. With the descriptor itself as
 * what is moved no path is walked, so move_mount() asks the seal there. This
 * runs in a mount namespace of its own, so that what it mounts goes with it.
 */
TEST_F(reopen, a_mount_of_the_file_gets_no_name)
{
	pid_t pid;
	int ret;

	pid = fork();
	ASSERT_LE(0, pid);
	if (!pid) {
		char other[128];
		int mnt, fd;

		snprintf(other, sizeof(other), "%s/name", self->dir);
		fd = open(other, O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
		if (fd < 0)
			_exit(1);
		close(fd);
		if (unshare(CLONE_NEWNS) ||
		    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL))
			_exit(77);

		/* Without the seal it is attached over the other file. */
		mnt = sys_open_tree(AT_FDCWD, self->path,
				    OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC);
		if (mnt < 0)
			_exit(77);
		if (sys_move_mount(mnt, "", AT_FDCWD, other,
				   MOVE_MOUNT_F_EMPTY_PATH))
			_exit(errno == ENOSYS ? 77 : 2);
		close(mnt);
		if (umount2(other, MNT_DETACH))
			_exit(3);

		mnt = sys_open_tree(AT_FDCWD, self->path,
				    OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC);
		if (mnt < 0)
			_exit(4);
		if (seal(mnt, F_OFD_SEAL_REOPEN))
			_exit(5);
		if (sys_move_mount(mnt, "", AT_FDCWD, other,
				   MOVE_MOUNT_F_EMPTY_PATH) != -1 || errno != EPERM)
			_exit(6);
		_exit(0);
	}
	ret = wait_for(pid);
	if (ret == 77)
		SKIP(return, "may not mount here, or no new mount interface");
	EXPECT_EQ(0, ret);
}

/* A sealed file without a name cannot be given one. */
TEST_F(reopen, tmpfile_gets_no_name)
{
	char name[160], p[64];
	int fd = open(self->dir, O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);

	if (fd < 0)
		SKIP(return, "no O_TMPFILE here");
	/* The teardown removes this name, should a linkat() get through. */
	snprintf(name, sizeof(name), "%s/name", self->dir);
	ASSERT_EQ(0, seal(fd, F_OFD_SEAL_REOPEN));

	EXPECT_EQ(-1, linkat(fd, "", AT_FDCWD, name, AT_EMPTY_PATH));
	EXPECT_EQ(EPERM, errno);
	fd_link(p, sizeof(p), "self", fd);
	EXPECT_EQ(-1, linkat(AT_FDCWD, p, AT_FDCWD, name, AT_SYMLINK_FOLLOW));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, access(name, F_OK));
	EXPECT_EQ(ENOENT, errno);
	close(fd);
}

/* Any seal on a file that is not a directory brings this one along. */
TEST_F(reopen, comes_with_any_seal)
{
	char p[64];

	ASSERT_EQ(0, seal(self->fd, F_OFD_SEAL_FLAGS));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_REOPEN, seals_of(self->fd));
	fd_link(p, sizeof(p), "self", self->fd);
	EXPECT_EQ(EPERM, try_open(p, O_RDONLY));
}

/* The seal is on the open file, so every descriptor for it is bound. */
TEST_F(reopen, dup_is_bound)
{
	char p[64];
	int fd2;

	ASSERT_EQ(0, seal(self->fd, F_OFD_SEAL_REOPEN));
	fd2 = dup(self->fd);
	ASSERT_LE(0, fd2);
	fd_link(p, sizeof(p), "self", fd2);
	EXPECT_EQ(EPERM, try_open(p, O_RDONLY));
	EXPECT_EQ(EPERM, try_openat_empty(fd2, O_RDONLY));
	close(fd2);
}

TEST_F(reopen, fork_is_bound_both_ways)
{
	char p[64];
	int pfd[2], status;
	pid_t pid;
	char c;

	ASSERT_EQ(0, pipe(pfd));
	ASSERT_EQ(0, seal(self->fd, F_OFD_SEAL_REOPEN));
	pid = fork();
	ASSERT_LE(0, pid);
	if (!pid) {
		close(pfd[1]);
		fd_link(p, sizeof(p), "self", self->fd);
		if (try_open(p, O_RDONLY) != EPERM)
			_exit(1);
		/* Stay until the parent has looked at us. */
		if (read(pfd[0], &c, 1))
			_exit(2);
		_exit(0);
	}
	close(pfd[0]);
	snprintf(p, sizeof(p), "/proc/%d/fd/%d", pid, self->fd);
	EXPECT_EQ(EPERM, try_open(p, O_RDONLY));
	close(pfd[1]);
	ASSERT_EQ(pid, waitpid(pid, &status, 0));
	EXPECT_TRUE(WIFEXITED(status));
	EXPECT_EQ(0, WEXITSTATUS(status));
}

TEST_F(reopen, scm_rights_copy_is_bound)
{
	char p[64];
	int sv[2], status, fd;
	pid_t pid;

	ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv));
	ASSERT_EQ(0, seal(self->fd, F_OFD_SEAL_REOPEN));
	pid = fork();
	ASSERT_LE(0, pid);
	if (!pid) {
		/* Without its sending end it sees a parent that is gone. */
		close(sv[0]);
		close(self->fd);
		fd = recv_fd(sv[1]);
		if (fd < 0)
			_exit(2);
		if (seals_of(fd) != F_OFD_SEAL_REOPEN)
			_exit(3);
		fd_link(p, sizeof(p), "self", fd);
		_exit(try_open(p, O_RDONLY) == EPERM ? 0 : 1);
	}
	ASSERT_EQ(0, send_fd(sv[0], self->fd));
	ASSERT_EQ(pid, waitpid(pid, &status, 0));
	EXPECT_TRUE(WIFEXITED(status));
	EXPECT_EQ(0, WEXITSTATUS(status));
	close(sv[0]);
	close(sv[1]);
}

/* The read end of a pipe cannot be turned into a write end. */
TEST(pipe_end_stays_what_it_is)
{
	char p[64];
	int pfd[2];

	ASSERT_EQ(0, pipe2(pfd, O_CLOEXEC));
	fd_link(p, sizeof(p), "self", pfd[0]);
	EXPECT_EQ(0, try_open(p, O_WRONLY | O_NONBLOCK));
	ASSERT_EQ(0, seal(pfd[0], F_OFD_SEAL_REOPEN));
	EXPECT_EQ(EPERM, try_open(p, O_WRONLY | O_NONBLOCK));
	EXPECT_EQ(EPERM, try_open(p, O_RDONLY | O_NONBLOCK));
	/* The other end is another open file. */
	fd_link(p, sizeof(p), "self", pfd[1]);
	EXPECT_EQ(0, try_open(p, O_WRONLY | O_NONBLOCK));
	close(pfd[0]);
	close(pfd[1]);
}

TEST(memfd_stays_one_open_file)
{
	char p[64];
	int fd = memfd_create("ofd_reopen", MFD_CLOEXEC);

	if (fd < 0)
		SKIP(return, "no memfd_create(): %s", strerror(errno));
	fd_link(p, sizeof(p), "self", fd);
	EXPECT_EQ(0, try_open(p, O_RDWR));
	ASSERT_EQ(0, seal(fd, F_OFD_SEAL_REOPEN));
	EXPECT_EQ(EPERM, try_open(p, O_RDWR));
	EXPECT_EQ(EPERM, try_open(p, O_RDONLY));
	close(fd);
}

/*
 * A directory is where a walk goes on from, and is never kept from being
 * opened again. So it does not take this seal, alone or beside another.
 */
TEST_F(reopen, a_directory_does_not_take_it)
{
	char p[64];
	int dfd, fd;

	dfd = open(self->dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ASSERT_LE(0, dfd);
	EXPECT_EQ(-1, seal(dfd, F_OFD_SEAL_REOPEN));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(-1, seal(dfd, F_OFD_SEAL_REOPEN | F_OFD_SEAL_FLAGS));
	EXPECT_EQ(EINVAL, errno);
	EXPECT_EQ(0, seals_of(dfd));

	fd = openat(dfd, "file", O_RDONLY | O_CLOEXEC);
	EXPECT_LE(0, fd);
	if (fd >= 0)
		close(fd);
	/* A fresh open file for the same directory, with no seal on it. */
	fd = openat(dfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	EXPECT_LE(0, fd);
	if (fd >= 0) {
		EXPECT_EQ(0, seals_of(fd));
		close(fd);
	}
	fd_link(p, sizeof(p), "self", dfd);
	EXPECT_EQ(0, try_open(p, O_RDONLY | O_DIRECTORY));
	close(dfd);
}

/*
 * Another seal on a directory does not bring this one along. It brings
 * F_OFD_SEAL_BENEATH, which is what keeps a directory from shedding its seals.
 */
TEST_F(reopen, another_seal_on_a_directory_brings_beneath)
{
	int dfd = open(self->dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	int fd;

	ASSERT_LE(0, dfd);
	ASSERT_EQ(0, seal(dfd, F_OFD_SEAL_FLAGS));
	EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_BENEATH, seals_of(dfd));
	/* A new open file of it, by ".", is sealed like it. */
	fd = openat(dfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	EXPECT_LE(0, fd);
	if (fd >= 0) {
		EXPECT_EQ(F_OFD_SEAL_FLAGS | F_OFD_SEAL_BENEATH, seals_of(fd));
		close(fd);
	}
	close(dfd);
}

/* To run a file is to open it once more. */
TEST(exec_of_the_file_is_refused)
{
	static const char * const argv[] = { "true", NULL };
	static const char * const envp[] = { NULL };
	const char *bin = "/bin/true";
	int fd, status;
	pid_t pid;

	if (access(bin, X_OK)) {
		bin = "/usr/bin/true";
		if (access(bin, X_OK))
			SKIP(return, "no true(1) to run");
	}
	fd = open(bin, O_RDONLY | O_CLOEXEC);
	ASSERT_LE(0, fd);

	pid = fork();
	ASSERT_LE(0, pid);
	if (!pid) {
		syscall(SYS_execveat, fd, "", argv, envp, AT_EMPTY_PATH);
		_exit(100);
	}
	ASSERT_EQ(pid, waitpid(pid, &status, 0));
	ASSERT_TRUE(WIFEXITED(status));
	/* A shell script as true(1) cannot be run from a close-on-exec fd. */
	if (WEXITSTATUS(status) != 0)
		SKIP(return, "%s does not run by descriptor", bin);

	ASSERT_EQ(0, seal(fd, F_OFD_SEAL_REOPEN));
	pid = fork();
	ASSERT_LE(0, pid);
	if (!pid) {
		syscall(SYS_execveat, fd, "", argv, envp, AT_EMPTY_PATH);
		_exit(errno == EPERM ? 100 : 101);
	}
	ASSERT_EQ(pid, waitpid(pid, &status, 0));
	ASSERT_TRUE(WIFEXITED(status));
	EXPECT_EQ(100, WEXITSTATUS(status));
	close(fd);
}

TEST_F(reopen, handle_is_refused)
{
	struct {
		struct file_handle fh;
		unsigned char bytes[MAX_HANDLE_SZ];
	} h = { .fh.handle_bytes = MAX_HANDLE_SZ };
	int mnt_id, ret;

	ret = name_to_handle_at(self->fd, "", &h.fh, &mnt_id, AT_EMPTY_PATH);
	if (ret && (errno == EOPNOTSUPP || errno == ENOSYS))
		SKIP(return, "no file handles here: %s", strerror(errno));
	ASSERT_EQ(0, ret);

	ASSERT_EQ(0, seal(self->fd, F_OFD_SEAL_REOPEN));
	h.fh.handle_bytes = MAX_HANDLE_SZ;
	EXPECT_EQ(-1, name_to_handle_at(self->fd, "", &h.fh, &mnt_id,
					AT_EMPTY_PATH));
	EXPECT_EQ(EPERM, errno);
}

/*
 * The links in map_files are not covered: following one takes a capability
 * over the initial user namespace, and tracers open them to name mapped code.
 */
TEST_F(reopen, map_files_still_opens)
{
	char p[96];
	void *map;
	long page = sysconf(_SC_PAGESIZE);
	int fd;

	if (geteuid())
		SKIP(return, "map_files needs CAP_SYS_ADMIN");
	ASSERT_EQ(0, ftruncate(self->fd, page));
	map = mmap(NULL, page, PROT_READ, MAP_SHARED, self->fd, 0);
	ASSERT_NE(MAP_FAILED, map);
	snprintf(p, sizeof(p), "/proc/self/map_files/%lx-%lx",
		 (unsigned long)map, (unsigned long)map + page);
	if (try_open(p, O_RDONLY))
		SKIP(return, "map_files does not open here");

	ASSERT_EQ(0, seal(self->fd, F_OFD_SEAL_REOPEN));
	fd = open(p, O_RDONLY);
	EXPECT_LE(0, fd);
	if (fd >= 0) {
		/* A new open file, so it has no seals. */
		EXPECT_EQ(0, seals_of(fd));
		close(fd);
	}
	munmap(map, page);
}

/* io_uring's openat walks the same way. */
TEST_F(reopen, io_uring_openat_is_refused)
{
	struct ring r;
	char p[64];
	int res = 0, ret;

	ret = ring_init(&r);
	if (ret)
		SKIP(return, "no io_uring here: %s", strerror(-ret));
	fd_link(p, sizeof(p), "self", self->fd);
	ASSERT_EQ(0, uring_openat(&r, AT_FDCWD, p, O_RDONLY | O_CLOEXEC, &res));
	ASSERT_LE(0, res);
	close(res);

	ASSERT_EQ(0, seal(self->fd, F_OFD_SEAL_REOPEN));
	ASSERT_EQ(0, uring_openat(&r, AT_FDCWD, p, O_RDONLY | O_CLOEXEC, &res));
	EXPECT_EQ(-EPERM, res);
	if (res >= 0)
		close(res);
	ring_exit(&r);
}

/* Another KCM socket of the same multiplexor would not have the seal. */
TEST(kcm_clone_is_refused)
{
	struct kcm_clone info = { .fd = -1 };
	int fd;

	fd = socket(AF_KCM, SOCK_DGRAM | SOCK_CLOEXEC, KCMPROTO_CONNECTED);
	if (fd < 0)
		SKIP(return, "no KCM: %s", strerror(errno));

	ASSERT_EQ(0, ioctl(fd, SIOCKCMCLONE, &info));
	close(info.fd);
	ASSERT_EQ(0, seal(fd, F_OFD_SEAL_REOPEN));
	EXPECT_EQ(-1, ioctl(fd, SIOCKCMCLONE, &info));
	EXPECT_EQ(EPERM, errno);
	close(fd);
}

TEST_HARNESS_MAIN
