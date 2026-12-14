// SPDX-License-Identifier: GPL-2.0
/*
 * F_OFD_SEAL_IOCTL: ioctl() on a sealed open file does a few things that every
 * file has, and nothing that belongs to the driver behind it. The same goes
 * for io_uring's IORING_OP_URING_CMD on anything but a socket.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <linux/sockios.h>

#include "../kselftest_harness.h"
#include "ofd_seals_test.h"

/* A command that nothing implements. */
#define IOCTL_NOBODY	_IO('!', 0xfe)

static int seal_ioctl(int fd)
{
	return seal(fd, F_OFD_SEAL_IOCTL);
}

FIXTURE(regular)
{
	char path[64];
	int fd;
};

FIXTURE_SETUP(regular)
{
	strcpy(self->path, "/tmp/ofd_seals_ioctl.XXXXXX");
	self->fd = mkstemp(self->path);
	ASSERT_LE(0, self->fd);
	ASSERT_EQ(5, write(self->fd, "hello", 5));
	ASSERT_EQ(0, lseek(self->fd, 0, SEEK_SET));
}

FIXTURE_TEARDOWN(regular)
{
	close(self->fd);
	unlink(self->path);
}

/* Everything on the list goes on as before. */
TEST_F(regular, allowed)
{
	struct fiemap fm = { .fm_length = ~0ULL };
	long long qsize;
	int n, one = 1, zero = 0;

	ASSERT_EQ(0, seal_ioctl(self->fd));
	EXPECT_EQ(F_OFD_SEAL_IOCTL | F_OFD_SEAL_REOPEN, seals_of(self->fd));

	EXPECT_EQ(0, ioctl(self->fd, FIOCLEX));
	EXPECT_EQ(FD_CLOEXEC, fcntl(self->fd, F_GETFD));
	EXPECT_EQ(0, ioctl(self->fd, FIONCLEX));
	EXPECT_EQ(0, fcntl(self->fd, F_GETFD));

	EXPECT_EQ(0, ioctl(self->fd, FIONBIO, &one));
	EXPECT_NE(0, fcntl(self->fd, F_GETFL) & O_NONBLOCK);
	EXPECT_EQ(0, ioctl(self->fd, FIONBIO, &zero));
	EXPECT_EQ(0, fcntl(self->fd, F_GETFL) & O_NONBLOCK);

	n = -1;
	EXPECT_EQ(0, ioctl(self->fd, FIONREAD, &n));
	EXPECT_EQ(5, n);
	qsize = -1;
	EXPECT_EQ(0, ioctl(self->fd, FIOQSIZE, &qsize));
	n = -1;
	EXPECT_EQ(0, ioctl(self->fd, FIGETBSZ, &n));
	EXPECT_LT(0, n);
	/* Not every filesystem maps extents. The seal must not be the reason. */
	if (ioctl(self->fd, FS_IOC_FIEMAP, &fm))
		EXPECT_NE(EPERM, errno);
}

/*
 * What isatty() and a read of the window size send goes to a terminal only.
 * On any other file the numbers may be a command of the driver's own, so the
 * driver is not asked, and the answer is the ENOTTY that a file that is no
 * terminal should have given anyway. isatty() says no as it did before.
 */
TEST_F(regular, terminal_queries_are_for_terminals)
{
	struct termios tio;
	struct winsize ws;

	EXPECT_EQ(-1, ioctl(self->fd, TCGETS, &tio));
	EXPECT_EQ(ENOTTY, errno);
	EXPECT_EQ(-1, ioctl(self->fd, TIOCGWINSZ, &ws));
	EXPECT_EQ(ENOTTY, errno);

	ASSERT_EQ(0, seal_ioctl(self->fd));
	EXPECT_EQ(-1, ioctl(self->fd, TCGETS, &tio));
	EXPECT_EQ(ENOTTY, errno);
	EXPECT_EQ(-1, ioctl(self->fd, TIOCGWINSZ, &ws));
	EXPECT_EQ(ENOTTY, errno);
	EXPECT_EQ(0, isatty(self->fd));
	EXPECT_EQ(ENOTTY, errno);
}

/* Whatever is not on the list is refused, known to the kernel or not. */
TEST_F(regular, refused)
{
#ifdef FS_IOC_GETFSUUID
	struct fsuuid2 uuid;
#endif
	int flags = 0, one = 1;
	int before;

	/* How the commands fare without the seal depends on the filesystem. */
	before = ioctl(self->fd, FS_IOC_GETFLAGS, &flags) ? errno : 0;
	EXPECT_NE(EPERM, before);
	EXPECT_EQ(-1, ioctl(self->fd, IOCTL_NOBODY));
	EXPECT_EQ(ENOTTY, errno);

	ASSERT_EQ(0, seal_ioctl(self->fd));

	EXPECT_EQ(-1, ioctl(self->fd, FS_IOC_GETFLAGS, &flags));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, ioctl(self->fd, FS_IOC_SETFLAGS, &flags));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, ioctl(self->fd, FICLONE, self->fd));
	EXPECT_EQ(EPERM, errno);
#ifdef FS_IOC_GETFSUUID
	EXPECT_EQ(-1, ioctl(self->fd, FS_IOC_GETFSUUID, &uuid));
	EXPECT_EQ(EPERM, errno);
#endif
	EXPECT_EQ(-1, ioctl(self->fd, IOCTL_NOBODY));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, ioctl(self->fd, FIOASYNC, &one));
	EXPECT_EQ(EPERM, errno);
}

/* The seal is on the open file: every descriptor for it is bound alike. */
TEST_F(regular, every_holder)
{
	int copy, status;
	pid_t pid;

	ASSERT_EQ(0, seal_ioctl(self->fd));

	copy = dup(self->fd);
	ASSERT_LE(0, copy);
	EXPECT_EQ(-1, ioctl(copy, IOCTL_NOBODY));
	EXPECT_EQ(EPERM, errno);
	close(copy);

	copy = pass_fd(self->fd);
	ASSERT_LE(0, copy);
	EXPECT_EQ(-1, ioctl(copy, IOCTL_NOBODY));
	EXPECT_EQ(EPERM, errno);
	close(copy);

	pid = fork();
	ASSERT_LE(0, pid);
	if (!pid)
		_exit(ioctl(self->fd, IOCTL_NOBODY) == -1 && errno == EPERM ? 0 : 1);
	ASSERT_EQ(pid, waitpid(pid, &status, 0));
	EXPECT_TRUE(WIFEXITED(status) && !WEXITSTATUS(status));
}

/* Another open of the same file is another open file, with no seal. */
TEST_F(regular, other_open_file)
{
	int other;

	ASSERT_EQ(0, seal_ioctl(self->fd));
	other = open(self->path, O_RDONLY);
	ASSERT_LE(0, other);
	EXPECT_EQ(0, seals_of(other));
	EXPECT_EQ(-1, ioctl(other, IOCTL_NOBODY));
	EXPECT_EQ(ENOTTY, errno);
	close(other);
}

/* FIONREAD on a pipe is answered by the pipe, and still is. */
TEST(pipe_fionread)
{
	struct termios tio;
	struct winsize ws;
	int p[2], n = -1;

	ASSERT_EQ(0, pipe(p));
	ASSERT_EQ(3, write(p[1], "abc", 3));
	ASSERT_EQ(0, seal_ioctl(p[0]));
	EXPECT_EQ(0, ioctl(p[0], FIONREAD, &n));
	EXPECT_EQ(3, n);
	EXPECT_EQ(-1, ioctl(p[0], IOCTL_NOBODY));
	EXPECT_EQ(EPERM, errno);
	/* A pipe is no terminal, and says so. */
	EXPECT_EQ(-1, ioctl(p[0], TCGETS, &tio));
	EXPECT_EQ(ENOTTY, errno);
	EXPECT_EQ(-1, ioctl(p[0], TIOCGWINSZ, &ws));
	EXPECT_EQ(ENOTTY, errno);
	/* The other end is another open file. */
	EXPECT_EQ(-1, ioctl(p[1], IOCTL_NOBODY));
	EXPECT_NE(EPERM, errno);
	close(p[0]);
	close(p[1]);
}

/*
 * A socket's ioctls about the network are refused, its FIONREAD is not.
 * FIOASYNC is refused: O_ASYNC is set with fcntl(F_SETFL), where
 * F_OFD_SEAL_FLAGS decides.
 */
TEST(unix_socket)
{
	struct ifconf ifc = { .ifc_len = 0 };
	int sv[2], n = -1, one = 1, zero = 0;

	ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
	ASSERT_EQ(2, write(sv[1], "ab", 2));
	EXPECT_EQ(0, ioctl(sv[0], SIOCGIFCONF, &ifc));
	EXPECT_EQ(0, ioctl(sv[0], FIOASYNC, &one));
	EXPECT_NE(0, fcntl(sv[0], F_GETFL) & O_ASYNC);
	EXPECT_EQ(0, ioctl(sv[0], FIOASYNC, &zero));

	ASSERT_EQ(0, seal_ioctl(sv[0]));
	EXPECT_EQ(0, ioctl(sv[0], FIONREAD, &n));
	EXPECT_EQ(2, n);
	EXPECT_EQ(-1, ioctl(sv[0], SIOCGIFCONF, &ifc));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, ioctl(sv[0], SIOCGSTAMP, &ifc));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, ioctl(sv[0], FIOASYNC, &one));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(0, fcntl(sv[0], F_GETFL) & O_ASYNC);
	EXPECT_EQ(0, fcntl(sv[0], F_SETFL, O_ASYNC));
	EXPECT_NE(0, fcntl(sv[0], F_GETFL) & O_ASYNC);
	close(sv[0]);
	close(sv[1]);
}

/*
 * A character device that is no terminal gets none of the queries that go on
 * to a driver: FIONREAD, TCGETS and TIOCGWINSZ are its driver's to give a
 * meaning to. The two questions of a terminal are answered with ENOTTY,
 * FIONREAD is refused like any other command. What the kernel answers by
 * itself for every file goes on.
 */
TEST(a_device_that_is_no_terminal)
{
	struct termios tio;
	struct winsize ws;
	int null, n = -1, one = 1;

	null = open("/dev/null", O_RDWR | O_CLOEXEC);
	ASSERT_LE(0, null);
	EXPECT_EQ(-1, ioctl(null, FIONREAD, &n));
	EXPECT_EQ(ENOTTY, errno);
	EXPECT_EQ(-1, ioctl(null, TCGETS, &tio));
	EXPECT_EQ(ENOTTY, errno);

	ASSERT_EQ(0, seal_ioctl(null));
	EXPECT_EQ(-1, ioctl(null, FIONREAD, &n));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, ioctl(null, TCGETS, &tio));
	EXPECT_EQ(ENOTTY, errno);
	EXPECT_EQ(-1, ioctl(null, TIOCGWINSZ, &ws));
	EXPECT_EQ(ENOTTY, errno);
	EXPECT_EQ(0, isatty(null));
	EXPECT_EQ(0, ioctl(null, FIONBIO, &one));
	EXPECT_EQ(0, ioctl(null, FIOCLEX));
	EXPECT_EQ(1, write(null, "x", 1));
	close(null);
}

/*
 * A terminal: a program can still tell that it is one and how large the
 * window is, and cannot change its settings, its size or its process group.
 */
TEST(terminal)
{
	struct termios tio;
	struct winsize ws = { .ws_row = 30, .ws_col = 100 };
	int master, slave, n = -1;
	pid_t pgrp;

	master = posix_openpt(O_RDWR | O_NOCTTY);
	if (master < 0)
		SKIP(return, "no /dev/ptmx: %s", strerror(errno));
	if (grantpt(master) || unlockpt(master))
		SKIP(return, "no pty: %s", strerror(errno));
	slave = open(ptsname(master), O_RDWR | O_NOCTTY);
	if (slave < 0)
		SKIP(return, "cannot open %s: %s", ptsname(master),
		     strerror(errno));

	ASSERT_EQ(0, ioctl(slave, TIOCSWINSZ, &ws));
	ASSERT_EQ(0, tcgetattr(slave, &tio));
	ASSERT_EQ(0, tcsetattr(slave, TCSANOW, &tio));

	ASSERT_EQ(0, seal_ioctl(slave));

	EXPECT_EQ(1, isatty(slave));
	EXPECT_EQ(0, tcgetattr(slave, &tio));
	EXPECT_EQ(0, ioctl(slave, TCGETS, &tio));
	memset(&ws, 0, sizeof(ws));
	EXPECT_EQ(0, ioctl(slave, TIOCGWINSZ, &ws));
	EXPECT_EQ(100, ws.ws_col);
	EXPECT_EQ(0, ioctl(slave, FIONREAD, &n));
	EXPECT_EQ(0, n);

	EXPECT_EQ(-1, tcsetattr(slave, TCSANOW, &tio));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, ioctl(slave, TIOCSWINSZ, &ws));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, ioctl(slave, TIOCGPGRP, &pgrp));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, ioctl(slave, TIOCSCTTY, 0));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(-1, ioctl(slave, TIOCSTI, "x"));
	EXPECT_EQ(EPERM, errno);

	/* The other side of the pty is another open file. */
	ws.ws_col = 80;
	EXPECT_EQ(0, ioctl(master, TIOCSWINSZ, &ws));
	EXPECT_EQ(0, ioctl(slave, TIOCGWINSZ, &ws));
	EXPECT_EQ(80, ws.ws_col);

	close(slave);
	close(master);
}

#ifdef __x86_64__
/* ioctl() by the 32-bit entry of a 64-bit kernel, which has its own switch. */
static long ioctl32(int fd, unsigned long cmd, unsigned long arg)
{
	return int80(I386_NR_ioctl, fd, cmd, arg);
}

TEST_F(regular, compat)
{
	int *flags, works = int80_works();

	/* Without IA32 emulation, int $0x80 is a fault and not an error. */
	if (!works)
		SKIP(return, "no 32-bit system calls on this kernel");
	ASSERT_EQ(1, works);
	EXPECT_EQ(0, ioctl32(self->fd, FIONCLEX, 0));

	flags = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
		     MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
	ASSERT_NE(MAP_FAILED, flags);

	EXPECT_NE(-EPERM, ioctl32(self->fd, FS_IOC32_GETFLAGS,
				  (unsigned long)flags));
	EXPECT_EQ(-ENOTTY, ioctl32(self->fd, IOCTL_NOBODY, 0));

	ASSERT_EQ(0, seal_ioctl(self->fd));

	EXPECT_EQ(-EPERM, ioctl32(self->fd, FS_IOC32_GETFLAGS,
				  (unsigned long)flags));
	EXPECT_EQ(-EPERM, ioctl32(self->fd, FICLONE, self->fd));
	EXPECT_EQ(-EPERM, ioctl32(self->fd, IOCTL_NOBODY, 0));
	EXPECT_EQ(0, ioctl32(self->fd, FIOCLEX, 0));
	EXPECT_EQ(FD_CLOEXEC, fcntl(self->fd, F_GETFD));
	*flags = -1;
	EXPECT_EQ(0, ioctl32(self->fd, FIONREAD, (unsigned long)flags));
	EXPECT_EQ(5, *flags);
	munmap(flags, 4096);
}
#endif

/* Run IORING_OP_URING_CMD with @cmd_op on @fd, and return its result. */
static int ring_uring_cmd(struct ring *r, int fd, unsigned int cmd_op)
{
	struct io_uring_sqe *sqe = ring_sqe(r);
	int res = 0, err;

	sqe->opcode = IORING_OP_URING_CMD;
	sqe->fd = fd;
	sqe->cmd_op = cmd_op;
	err = ring_run(r, &res);
	return err ? err : res;
}

/*
 * /dev/null answers every uring_cmd with 0, which makes it the one file whose
 * command interface can be called without any hardware. A socket's commands
 * are not the IOCTL seal's to refuse.
 */
TEST(uring_cmd)
{
	struct ring r;
	int null, sock, err;

	err = ring_init(&r);
	if (err)
		SKIP(return, "no io_uring: %s", strerror(-err));
	null = open("/dev/null", O_RDWR);
	ASSERT_LE(0, null);

	err = ring_uring_cmd(&r, null, 0);
	if (err == -EINVAL || err == -EOPNOTSUPP)
		SKIP(return, "no uring_cmd on /dev/null: %s", strerror(-err));
	ASSERT_EQ(0, err);
	ASSERT_EQ(0, seal_ioctl(null));
	EXPECT_EQ(-EPERM, ring_uring_cmd(&r, null, 0));
	close(null);

	/* Not every kind of socket has commands, UDP has. */
	sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (sock >= 0 &&
	    ring_uring_cmd(&r, sock, SOCKET_URING_OP_SIOCINQ) >= 0) {
		ASSERT_EQ(0, seal_ioctl(sock));
		EXPECT_LE(0, ring_uring_cmd(&r, sock, SOCKET_URING_OP_SIOCINQ));
	} else {
		TH_LOG("no uring_cmd on a UDP socket, not tried");
	}
	if (sock >= 0)
		close(sock);
	ring_exit(&r);
}

/* F_OFD_SEAL_ALL has this seal in it. */
TEST_F(regular, all)
{
	ASSERT_LT(0, seals_fcntl(self->fd, F_OFD_SEAL_ALL));
	EXPECT_NE(0, seals_of(self->fd) & F_OFD_SEAL_IOCTL);
	EXPECT_EQ(-1, ioctl(self->fd, IOCTL_NOBODY));
	EXPECT_EQ(EPERM, errno);
	EXPECT_EQ(0, ioctl(self->fd, FIOCLEX));
}

TEST_HARNESS_MAIN
