// SPDX-License-Identifier: GPL-2.0-only
/* Exercise the signed int boundary on a real virtio-vsock receive queue. */
#include <errno.h>
#include <limits.h>
#include <mntent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <linux/sockios.h>

#include "control.h"
#include "timeout.h"
#include "util.h"
#include "vsock_test_large_queue.h"

/* Allow another GiB for skb overhead and other allocations. */
#define QUEUE_MEMORY_MIN	(3ULL << 30)
#define QUEUE_BATCH		(32U << 20)

static bool system_memory_available(unsigned long long needed)
{
	unsigned long long available = 0, low_free = ULLONG_MAX;
	char line[128];
	FILE *f;

	f = fopen("/proc/meminfo", "r");
	if (!f)
		return false;
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "MemAvailable: %llu kB", &available) == 1)
			continue;
		/* The socket buffer allocations cannot use highmem. */
		if (sscanf(line, "LowFree: %llu kB", &low_free) == 1)
			continue;
	}
	fclose(f);
	return min(available, low_free) >= (needed + 1023) / 1024;
}

static FILE *cgroup_file(const char *dir, const char *name)
{
	char path[PATH_MAX];

	if (snprintf(path, sizeof(path), "%s/%s", dir, name) >= sizeof(path)) {
		errno = ENAMETOOLONG;
		return NULL;
	}
	return fopen(path, "r");
}

static int cgroup_value(const char *dir, const char *name,
			unsigned long long *value)
{
	char word[4];
	FILE *f;
	int ret = 0;

	f = cgroup_file(dir, name);
	if (!f)
		return -errno;
	if (fscanf(f, "%llu", value) != 1) {
		if (fscanf(f, "%3s", word) == 1 && !strcmp(word, "max"))
			*value = ULLONG_MAX;
		else
			ret = -EINVAL;
	}
	fclose(f);
	return ret;
}

/* A parent can impose a smaller limit than the test's own cgroup. */
static bool cgroup_hierarchy_available(const char *root, char *dir, bool v2,
				       unsigned long long needed)
{
	const char *usage_file = v2 ? "memory.current" : "memory.usage_in_bytes";
	const char *limit_file = v2 ? "memory.max" : "memory.limit_in_bytes";
	unsigned long long limit, high, usage;
	int ret;

	for (;;) {
		ret = cgroup_value(dir, limit_file, &limit);
		/* v2 only exposes memory.max where the controller is enabled. */
		if (ret && !(v2 && ret == -ENOENT))
			return false;
		if (!ret && v2) {
			if (cgroup_value(dir, "memory.high", &high))
				return false;
			limit = min(limit, high);
		}
		if (!ret && limit != ULLONG_MAX &&
		    (cgroup_value(dir, usage_file, &usage) ||
		     usage > limit || limit - usage < needed))
			return false;

		if (strlen(dir) == strlen(root))
			return true;
		*strrchr(dir, '/') = '\0';
	}
}

/* A subtree mount can hide a limiting ancestor. A cgroup namespace can
 * also make the membership path relative to a different root than the
 * mount. Check both before trusting the apparent headroom.
 */
static bool cgroup_matches(const char *root, const char *dir, bool v2)
{
	int pid, self = getpid();
	bool found = false;
	FILE *f;

	f = cgroup_file(root, v2 ? "cgroup.type" : "cgroup.sane_behavior");
	if (f) {
		fclose(f);
		if (v2)
			return false; /* cgroup.type is absent only on the root. */
	} else if (!v2 || errno != ENOENT) {
		return false; /* cgroup.sane_behavior exists only on the v1 root. */
	}
	f = cgroup_file(dir, v2 ? "cgroup.threads" : "tasks");
	if (!f)
		return false;
	while (fscanf(f, "%d", &pid) == 1) {
		if (pid == self) {
			found = true;
			break;
		}
	}
	fclose(f);
	return found;
}

static bool cgroup_available(const char *member, bool v2, unsigned long long needed)
{
	struct mntent *mnt;
	char dir[PATH_MAX];
	bool ok = false;
	FILE *mounts;

	mounts = setmntent("/proc/self/mounts", "r");
	if (!mounts)
		return false;
	while ((mnt = getmntent(mounts))) {
		if (v2 ? strcmp(mnt->mnt_type, "cgroup2") :
		    strcmp(mnt->mnt_type, "cgroup") || !hasmntopt(mnt, "memory"))
			continue;
		if (snprintf(dir, sizeof(dir), "%s%s", mnt->mnt_dir,
			     strcmp(member, "/") ? member : "") >= sizeof(dir))
			continue;
		if (!cgroup_matches(mnt->mnt_dir, dir, v2))
			continue;
		ok = cgroup_hierarchy_available(mnt->mnt_dir, dir, v2, needed);
		break;
	}
	endmntent(mounts);
	return ok;
}

static bool cgroup_memory_available(unsigned long long needed)
{
	char *line = NULL, *controllers, *member;
	size_t len = 0;
	bool ok = true;
	FILE *f;

	f = fopen("/proc/self/cgroup", "r");
	if (!f)
		return errno == ENOENT; /* CONFIG_CGROUPS=n */
	while (getline(&line, &len, f) >= 0) {
		struct mntent opts;

		member = line;
		strsep(&member, ":");
		controllers = strsep(&member, ":");
		if (!member || *member != '/') {
			ok = false;
			break;
		}
		member[strcspn(member, "\n")] = '\0';
		opts.mnt_opts = controllers;
		if (*controllers && !hasmntopt(&opts, "memory"))
			continue;
		if (!strcmp(member, "/..") || !strncmp(member, "/../", 4) ||
		    !cgroup_available(member, !*controllers, needed)) {
			ok = false;
			break;
		}
	}
	ok = ok && feof(f);
	free(line);
	fclose(f);
	return ok;
}

static bool memory_available(unsigned long long needed)
{
	if (system_memory_available(needed) && cgroup_memory_available(needed))
		return true;
	fprintf(stderr, "Cannot confirm enough system and cgroup memory for the receive queue\n");
	return false;
}

static int loopback_listener(void)
{
	struct sockaddr_vm addr = {
		.svm_family = AF_VSOCK,
		.svm_cid = VMADDR_CID_LOCAL,
		.svm_port = VMADDR_PORT_ANY,
	};
	int fd;

	fd = socket(AF_VSOCK, SOCK_STREAM, 0);
	if (fd < 0 && (errno == EAFNOSUPPORT || errno == EPROTONOSUPPORT))
		goto unsupported;
	if (fd < 0) {
		perror("socket");
		exit(EXIT_FAILURE);
	}
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		if (errno == EADDRNOTAVAIL) {
			close(fd);
			goto unsupported;
		}
		perror("bind");
		exit(EXIT_FAILURE);
	}
	if (listen(fd, 1)) {
		perror("listen");
		exit(EXIT_FAILURE);
	}
	return fd;

unsupported:
	fprintf(stderr, "VSOCK loopback is unavailable\n");
	return -1;
}

static void set_large_buffer(int fd)
{
	setsockopt_ull_check(fd, AF_VSOCK, SO_VM_SOCKETS_BUFFER_MAX_SIZE,
			     UINT32_MAX, "SO_VM_SOCKETS_BUFFER_MAX_SIZE");
	setsockopt_ull_check(fd, AF_VSOCK, SO_VM_SOCKETS_BUFFER_SIZE,
			     UINT32_MAX, "SO_VM_SOCKETS_BUFFER_SIZE");
}

static int queued_bytes(int fd)
{
	int bytes;

	if (ioctl(fd, SIOCINQ, &bytes) < 0) {
		perror("SIOCINQ");
		exit(EXIT_FAILURE);
	}
	return bytes;
}

/* A single batch can take longer than the control socket timeout. */
static void report_progress(time_t *last)
{
	struct timespec now;

	if (clock_gettime(CLOCK_MONOTONIC, &now)) {
		perror("clock_gettime");
		exit(EXIT_FAILURE);
	}
	if (now.tv_sec - *last >= TIMEOUT / 3) {
		control_writeln("PROGRESS");
		*last = now.tv_sec;
	}
}

static bool test_stream_large_queue_client(void)
{
	static const char buf[60 * 1024] = { 'A', 'B', 'C' };
	const unsigned int before = INT_MAX - 1;
	struct sockaddr_vm addr;
	socklen_t addrlen = sizeof(addr);
	unsigned int sent = 0;
	int listener, tx, rx, queued;
	unsigned char byte = 0;
	bool passed = false;
	time_t last = 0;
	ssize_t ret;

	if (!memory_available(QUEUE_MEMORY_MIN))
		goto skip;
	listener = loopback_listener();
	if (listener < 0)
		goto skip;
	set_large_buffer(listener);
	if (getsockname(listener, (struct sockaddr *)&addr, &addrlen)) {
		perror("getsockname");
		exit(EXIT_FAILURE);
	}
	tx = socket(AF_VSOCK, SOCK_STREAM, 0);
	if (tx < 0) {
		perror("socket");
		exit(EXIT_FAILURE);
	}
	set_large_buffer(tx);
	if (vsock_connect_fd(tx, VMADDR_CID_LOCAL, addr.svm_port)) {
		perror("connect");
		exit(EXIT_FAILURE);
	}
	rx = accept(listener, NULL, NULL);
	if (rx < 0) {
		perror("accept");
		exit(EXIT_FAILURE);
	}
	close(listener);

	if (!vsock_ioctl_int(rx, SIOCINQ, 0)) {
		fprintf(stderr, "SIOCINQ unavailable on the loopback stream\n");
		goto close_sockets;
	}
	while (sent < before) {
		unsigned int goal = sent + min(before - sent, QUEUE_BATCH);

		if (sent && !memory_available(QUEUE_MEMORY_MIN - sent))
			goto close_sockets;
		while (sent < goal) {
			size_t n = min_t(size_t, goal - sent, sizeof(buf));

			send_buf(tx, buf, n, 0, n);
			sent += n;
			report_progress(&last);
		}
		/* Limit outstanding work on the sender. The last checkpoint
		 * also verifies the exact count just below the boundary.
		 */
		if (!vsock_ioctl_int(rx, SIOCINQ, goal))
			exit(EXIT_FAILURE);
	}
	send_buf(tx, buf, 3, 0, 3);
	if (shutdown(tx, SHUT_WR)) {
		perror("shutdown");
		exit(EXIT_FAILURE);
	}
	/* Loopback delivers the shutdown after the preceding data. The
	 * receiver has not consumed anything, so exactly INT_MAX + 2
	 * bytes are queued even if SIOCINQ reports a saturated count.
	 */
	vsock_wait_remote_close(rx);
	queued = queued_bytes(rx);
	ret = recv(rx, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
	if (ret != 1 || byte != 'A') {
		fprintf(stderr, "MSG_PEEK returned %zd (byte %#x), SIOCINQ %d\n",
			ret, byte, queued);
		exit(EXIT_FAILURE);
	}
	expect_res(queued, INT_MAX, "SIOCINQ above INT_MAX");

	recv_byte(rx, 1, MSG_DONTWAIT);
	expect_res(queued_bytes(rx), INT_MAX, "SIOCINQ after first byte");
	recv_buf(rx, &byte, 1, MSG_DONTWAIT, 1);
	expect_res(byte, 'B', "second byte");
	expect_res(queued_bytes(rx), INT_MAX, "SIOCINQ at INT_MAX");
	recv_buf(rx, &byte, 1, MSG_DONTWAIT, 1);
	expect_res(byte, 'C', "third byte");
	expect_res(queued_bytes(rx), INT_MAX - 1, "SIOCINQ below INT_MAX");

	passed = true;
close_sockets:
	close(tx);
	close(rx);
skip:
	control_writeln(passed ? "DONE" : "SKIP");
	return passed;
}

bool test_stream_large_queue(const struct test_opts *opts)
{
	if (opts->mode == TEST_MODE_CLIENT) {
		if (opts->peer_cid != VMADDR_CID_LOCAL) {
			control_writeln("SKIP");
			return false;
		}
		return test_stream_large_queue_client();
	}

	/* Both data sockets are local to the client. Wait for its result,
	 * keeping the normal per-message timeout on slower clients.
	 */
	for (;;) {
		char *line = control_readln();
		bool more = control_cmpln(line, "PROGRESS", false);
		bool ok = control_cmpln(line, "DONE", false);

		if (!more && !ok)
			control_cmpln(line, "SKIP", true);
		free(line);
		if (!more)
			return ok;
	}
}
