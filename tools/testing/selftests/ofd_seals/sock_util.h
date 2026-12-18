/* SPDX-License-Identifier: GPL-2.0 */
/*
 * What the programs for the two socket seals share beyond ofd_seals_test.h:
 * sockets on loopback, a call made in a child, and one io_uring request that
 * was filled in elsewhere. Include it after ofd_seals_test.h.
 */
#ifndef OFD_SEALS_SOCK_UTIL_H
#define OFD_SEALS_SOCK_UTIL_H

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/un.h>

static inline void loopback(struct sockaddr_in *sin, unsigned short port)
{
	memset(sin, 0, sizeof(*sin));
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sin->sin_port = htons(port);
}

/* A socket of @type bound to a port of loopback that the kernel picks. */
static inline int bound_socket(int type, struct sockaddr_in *sin)
{
	socklen_t len = sizeof(*sin);
	int fd = socket(AF_INET, type, 0);

	if (fd < 0)
		return -1;
	loopback(sin, 0);
	if (bind(fd, (struct sockaddr *)sin, sizeof(*sin)) ||
	    getsockname(fd, (struct sockaddr *)sin, &len)) {
		close(fd);
		return -1;
	}
	return fd;
}

/*
 * Run @fn(@fd) in a child and return what it returned, which is an errno or 0.
 * The child has its own table of descriptors, and the same open files.
 */
static inline int in_child(int (*fn)(int), int fd)
{
	int status;
	pid_t pid = fork();

	if (pid < 0)
		return -1;
	if (!pid)
		_exit(fn(fd));
	if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
		return -1;
	return WEXITSTATUS(status);
}

/* Run the request in @sqe and return its result: what the call would return. */
static inline int ring_run_sqe(struct ring *r, const struct io_uring_sqe *sqe)
{
	int res, err;

	*ring_sqe(r) = *sqe;
	err = ring_run(r, &res);
	return err ? err : res;
}

#endif /* OFD_SEALS_SOCK_UTIL_H */
