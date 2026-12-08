// SPDX-License-Identifier: GPL-2.0-only
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/mount.h>
#include <linux/nsfs.h>
#include <linux/runfd.h>
#include <linux/sched.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../kselftest.h"

#if !defined(__NR_runfd) || !defined(__NR_clone3)
int main(void)
{
	ksft_print_header();
	ksft_exit_skip("runfd() and clone3() are required\n");
}
#else
#define TIMEOUT_MS 5000
#define INIT_EXIT_STATUS 42

struct member {
	pid_t pid;
	int pidfd;
	int socket;
};

struct member_view {
	pid_t pid;
	uid_t uid;
	gid_t gid;
	int marker_error;
};

static int member_main(int socket, bool init)
{
	struct member_view view = { .pid = getpid(), .uid = geteuid(), .gid = getegid() };
	char byte;
	ssize_t n;

	if (access("/mnt/marker", F_OK) < 0)
		view.marker_error = errno;
	if (send(socket, &view, sizeof(view), MSG_NOSIGNAL) != sizeof(view))
		return EXIT_FAILURE;
	if (!init)
		return EXIT_SUCCESS;
	do {
		n = recv(socket, &byte, sizeof(byte), 0);
	} while (n < 0 && errno == EINTR);
	return n == 0 ? INIT_EXIT_STATUS : EXIT_FAILURE;
}

static int member_check(const struct member *m, bool init, bool mounted)
{
	struct pollfd pfd = { .fd = m->socket, .events = POLLIN };
	struct member_view view;
	ssize_t n;
	int ret;

	ret = poll(&pfd, 1, TIMEOUT_MS);
	if (ret <= 0)
		return ret < 0 ? -errno : -ETIMEDOUT;
	n = recv(m->socket, &view, sizeof(view), MSG_DONTWAIT);
	if (n < 0)
		return -errno;
	if (n != sizeof(view))
		return -EPROTO;
	if ((init ? view.pid != 1 : view.pid <= 1) || view.uid || view.gid ||
	    view.marker_error != (mounted ? 0 : ENOENT)) {
		ksft_print_msg("%s in run: pid=%d uid=%u gid=%u /mnt/marker: %s\n",
			       init ? "init" : "joined child", view.pid, view.uid,
			       view.gid, strerror(view.marker_error));
		return -EPROTO;
	}
	return 0;
}

static int member_reap(struct member *m, int *status)
{
	struct pollfd pfd = { .fd = m->pidfd, .events = POLLIN };
	int ret;

	do {
		ret = poll(&pfd, 1, TIMEOUT_MS);
	} while (ret < 0 && errno == EINTR);
	if (ret <= 0)
		return ret < 0 ? -errno : -ETIMEDOUT;
	if (!(pfd.revents & POLLIN))
		return -EPROTO;
	do {
		ret = waitpid(m->pid, status, WNOHANG);
	} while (ret < 0 && errno == EINTR);
	if (ret < 0)
		return -errno;
	if (!ret)
		return -EPROTO;
	m->pid = 0;
	return 0;
}

static int member_destroy(struct member *m)
{
	int ret = 0;
	int status;
	int err;

	if (m->socket >= 0) {
		close(m->socket);
		m->socket = -1;
	}
	if (m->pid) {
		if (syscall(__NR_pidfd_send_signal, m->pidfd, SIGKILL, NULL, 0) < 0 &&
		    errno != ESRCH)
			ret = -errno;
		err = member_reap(m, &status);
		if (!ret)
			ret = err;
	}
	if (m->pidfd >= 0) {
		close(m->pidfd);
		m->pidfd = -1;
	}
	return ret;
}

struct run {
	int fd;
	int uts;
	struct member init;
	struct member child;
};

static int run_create(struct run *r, unsigned int run_flags)
{
	int fd, flags;
	*r = (struct run) {
		.fd = -1,
		.uts = -1,
		.init = { .pidfd = -1, .socket = -1 },
		.child = { .pidfd = -1, .socket = -1 },
	};
	r->fd = syscall(__NR_runfd, run_flags);
	if (r->fd < 0)
		return -errno;
	flags = fcntl(r->fd, F_GETFD);
	if (flags < 0)
		return -errno;
	if (!(flags & FD_CLOEXEC))
		return -EPROTO;

	fd = syscall(__NR_runfd, CLONE_NEWUTS);
	if (fd < 0)
		return errno == EINVAL ? 0 : -errno;
	close(fd);
	return -EPROTO;
}

static int run_destroy(struct run *r)
{
	int child;
	int init;

	if (r->fd >= 0) {
		close(r->fd);
		r->fd = -1;
	}
	if (r->uts >= 0) {
		close(r->uts);
		r->uts = -1;
	}
	child = member_destroy(&r->child);
	init = member_destroy(&r->init);
	return child ? child : init;
}

static int run_map_ids(const struct run *r)
{
	struct userns_idmap_extent uid = { .lower_first = geteuid(), .count = 1 };
	struct userns_idmap_extent gid = { .lower_first = getegid() };
	struct userns_idmap ids = {
		.nr_uid_extents = 1,
		.nr_gid_extents = 1,
		.uid_extents = (uintptr_t)&uid,
		.gid_extents = (uintptr_t)&gid,
	};
	int ret = -EPROTO;
	int fd;

	fd = ioctl(r->fd, RUNFD_GET_NSFD, CLONE_NEWUSER);
	if (fd < 0)
		return -errno;
	if (ioctl(fd, NS_SET_IDMAP, &ids) != -1 || errno != EINVAL) {
		ksft_print_msg("NS_SET_IDMAP accepted a bad extent or did not return EINVAL\n");
		goto out;
	}
	gid.count = 1;
	if (ioctl(fd, NS_SET_IDMAP, &ids) < 0) {
		ret = -errno;
		ksft_print_msg("NS_SET_IDMAP retry: %s\n", strerror(-ret));
		goto out;
	}
	if (ioctl(fd, NS_SET_IDMAP, &ids) == -1 && errno == EPERM)
		ret = 0;
	else
		ksft_print_msg("NS_SET_IDMAP on an installed map did not return EPERM\n");
out:
	close(fd);
	return ret;
}

static int run_check_uts(const struct run *r, bool shared)
{
	struct stat target;
	struct stat host;
	int ret = 0;
	int fd;

	fd = ioctl(r->fd, RUNFD_GET_NSFD, CLONE_NEWUTS);
	if (fd < 0)
		return -errno;
	if (fstat(r->uts, &host) < 0 || fstat(fd, &target) < 0)
		ret = -errno;
	else if (shared != (host.st_dev == target.st_dev &&
			    host.st_ino == target.st_ino))
		ret = -EPROTO;
	close(fd);
	return ret;
}

static int run_setup(struct run *r)
{
	int ret = run_map_ids(r);

	if (ret)
		return ret;
	r->uts = open("/proc/self/ns/uts", O_RDONLY | O_CLOEXEC);
	if (r->uts < 0)
		return -errno;
	ret = run_check_uts(r, false);
	if (ret)
		return ret;
	if (ioctl(r->fd, RUNFD_SHARE_NSFD, r->uts) < 0)
		return -errno;
	return run_check_uts(r, true);
}

static int run_spawn(struct run *r, struct member *m, int *error)
{
	struct clone_args args = {
		.flags = CLONE_INTO_RUNFD | CLONE_PIDFD,
		.pidfd = (uintptr_t)&m->pidfd,
		.exit_signal = SIGCHLD,
		.runfd = r->fd,
	};
	int sockets[2];
	int ret;

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets) < 0)
		return -errno;
	ret = syscall(__NR_clone3, &args, sizeof(args));
	if (!ret) {
		close(sockets[0]);
		if (r->init.socket >= 0)
			close(r->init.socket);
		if (r->init.pidfd >= 0)
			close(r->init.pidfd);
		close(r->uts);
		close(r->fd);
		_exit(member_main(sockets[1], m == &r->init));
	}
	if (ret > 0) {
		m->pid = ret;
		m->socket = sockets[0];
	} else {
		*error = errno;
		m->pidfd = -1;
		close(sockets[0]);
	}
	close(sockets[1]);
	return 0;
}

static int run_tmpfs(const struct run *r)
{
	int tree;
	int fs;

	fs = syscall(__NR_fsopen, "tmpfs", FSOPEN_CLOEXEC);
	if (fs < 0)
		return -errno;
	if (syscall(__NR_fsconfig, fs, FSCONFIG_SET_RUNFD, NULL, NULL, r->fd) < 0 ||
	    syscall(__NR_fsconfig, fs, FSCONFIG_CMD_CREATE, NULL, NULL, 0) < 0) {
		tree = -errno;
	} else {
		tree = syscall(__NR_fsmount, fs, FSMOUNT_CLOEXEC, 0);
		if (tree < 0)
			tree = -errno;
	}
	close(fs);
	return tree;
}

static int run_mount(const struct run *r, bool root, int *error)
{
	unsigned int flags = MOVE_MOUNT_F_EMPTY_PATH | MOVE_MOUNT_T_MNTNS;
	const char *target = root ? "/" : "mnt";
	int ret = 0;
	int marker;
	int tree;
	int ns;

	tree = run_tmpfs(r);
	if (tree < 0)
		return tree;
	if (root) {
		if (mkdirat(tree, "mnt", 0755) < 0)
			ret = -errno;
	} else {
		marker = openat(tree, "marker", O_CREAT | O_EXCL | O_WRONLY, 0644);
		if (marker < 0)
			ret = -errno;
		else
			close(marker);
	}
	if (ret)
		goto out;
	ns = ioctl(r->fd, RUNFD_GET_NSFD, CLONE_NEWNS);
	if (ns < 0) {
		ret = -errno;
		goto out;
	}
	if (syscall(__NR_move_mount, tree, "", ns, target, flags) < 0)
		*error = errno;
	close(ns);
out:
	close(tree);
	return ret;
}

static int run_stop(struct run *r, bool force)
{
	struct pollfd pfd = { .fd = r->fd };
	int ret;

	if (force) {
		if (syscall(__NR_pidfd_send_signal, r->fd, SIGKILL, NULL, 0) < 0)
			return -errno;
	} else {
		ret = close(r->init.socket);
		r->init.socket = -1;
		if (ret < 0)
			return -errno;
	}
	ret = poll(&pfd, 1, TIMEOUT_MS);
	if (ret <= 0)
		return ret < 0 ? -errno : -ETIMEDOUT;
	return pfd.revents & POLLHUP ? 0 : -EPROTO;
}

static int run_check_autokill(void)
{
	struct run r;
	int cleanup, dupfd, error = 0, ret, status;

	ret = run_create(&r, RUNFD_AUTOKILL);
	if (!ret)
		ret = run_setup(&r);
	if (!ret)
		ret = run_mount(&r, true, &error);
	if (!ret && !error)
		ret = run_spawn(&r, &r.init, &error);
	if (!ret && error)
		ret = -error;
	if (ret)
		goto out;
	ret = member_check(&r.init, true, false);
	if (ret)
		goto out;

	dupfd = dup(r.fd);
	if (dupfd < 0) {
		ret = -errno;
		goto out;
	}
	close(r.fd);
	r.fd = dupfd;
	if (syscall(__NR_pidfd_send_signal, r.fd, 0, NULL, 0) < 0) {
		ret = -errno;
		goto out;
	}
	close(r.fd);
	r.fd = -1;
	ret = member_reap(&r.init, &status);
	if (!ret && (!WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL))
		ret = -EPROTO;
out:
	cleanup = run_destroy(&r);
	return ret ? ret : cleanup;
}

enum phase {
	NO_ROOT, ROOT_READY, ROOT_WITH_CHILD_MOUNT, LIVE, LIVE_WITH_CHILD_MOUNT,
	EXITED, KILLED,
};

enum action {
	INSTALL_ROOT, MOUNT_CHILD, CLONE, SHARE_UTS, JOIN, EXIT_INIT, KILL_INIT,
};

struct transition {
	enum phase from;
	enum phase to;
	enum action action;
	int error;
};

static const struct transition lifecycle[] = {
	{ NO_ROOT, NO_ROOT, CLONE, ENOENT },
	{ NO_ROOT, NO_ROOT, MOUNT_CHILD, ENOENT },
	{ NO_ROOT, ROOT_READY, INSTALL_ROOT, 0 },
	{ ROOT_READY, ROOT_READY, INSTALL_ROOT, EBUSY },
	{ ROOT_READY, ROOT_WITH_CHILD_MOUNT, MOUNT_CHILD, 0 },
	{ ROOT_READY, LIVE, CLONE, 0 },
	{ ROOT_WITH_CHILD_MOUNT, LIVE_WITH_CHILD_MOUNT, CLONE, 0 },
	{ LIVE, LIVE, SHARE_UTS, EBUSY },
	{ LIVE, LIVE, JOIN, 0 },
	{ LIVE, LIVE_WITH_CHILD_MOUNT, MOUNT_CHILD, 0 },
	{ LIVE_WITH_CHILD_MOUNT, LIVE_WITH_CHILD_MOUNT, SHARE_UTS, EBUSY },
	{ LIVE_WITH_CHILD_MOUNT, LIVE_WITH_CHILD_MOUNT, JOIN, 0 },
	{ LIVE_WITH_CHILD_MOUNT, EXITED, EXIT_INIT, 0 },
	{ LIVE_WITH_CHILD_MOUNT, KILLED, KILL_INIT, 0 },
	{ EXITED, EXITED, CLONE, ESRCH },
	{ EXITED, EXITED, SHARE_UTS, EBUSY },
	{ KILLED, KILLED, CLONE, ESRCH },
	{ KILLED, KILLED, SHARE_UTS, EBUSY },
};

static const char * const phase_name[] = {
	[NO_ROOT] = "no root",
	[ROOT_READY] = "root ready",
	[ROOT_WITH_CHILD_MOUNT] = "root and child mount ready",
	[LIVE] = "init live",
	[LIVE_WITH_CHILD_MOUNT] = "init live with child mount",
	[EXITED] = "init exited",
	[KILLED] = "init killed",
};

static const char * const action_name[] = {
	[INSTALL_ROOT] = "mount(/)",
	[MOUNT_CHILD] = "mount(/mnt)",
	[CLONE] = "clone3(CLONE_INTO_RUNFD)",
	[SHARE_UTS] = "share_ns(UTS)",
	[JOIN] = "join",
	[EXIT_INIT] = "exit(init)",
	[KILL_INIT] = "signal(SIGKILL)",
};

struct run_view {
	int pidns_error;
	int signal_error;
	int status_error;
	short events;
	uint32_t status;
};

static int run_observe(const struct run *r, struct run_view *view)
{
	struct pollfd pfd = { .fd = r->fd, .events = POLLIN };
	int ns;

	*view = (struct run_view) {};
	ns = ioctl(r->fd, RUNFD_GET_NSFD, CLONE_NEWPID);
	if (ns < 0)
		view->pidns_error = errno;
	else
		close(ns);
	if (syscall(__NR_pidfd_send_signal, r->fd, 0, NULL, 0) < 0)
		view->signal_error = errno;
	if (ioctl(r->fd, RUNFD_GET_EXIT_STATUS, &view->status) < 0)
		view->status_error = errno;
	if (poll(&pfd, 1, 0) < 0)
		return -errno;
	view->events = pfd.revents;
	return 0;
}

static int run_check(const struct run *r, enum phase phase)
{
	uint32_t status = phase == KILLED ? SIGKILL : INIT_EXIT_STATUS << 8;
	bool live = phase == LIVE || phase == LIVE_WITH_CHILD_MOUNT;
	bool dead = phase == EXITED || phase == KILLED;
	int status_error = dead ? 0 : EAGAIN;
	int ns_error = live ? 0 : ESRCH;
	struct run_view view;
	int ret;

	ret = run_check_uts(r, true);
	if (ret) {
		ksft_print_msg("%s: shared UTS lookup: %s\n",
			       phase_name[phase], strerror(-ret));
		return ret;
	}
	ret = run_observe(r, &view);
	if (ret)
		return ret;
	if (view.pidns_error != ns_error || view.signal_error != ns_error ||
	    view.status_error != status_error || view.events != (dead ? POLLHUP : 0) ||
	    (dead && view.status != status)) {
		ksft_print_msg("%s: pidns=%s signal(0)=%s poll=%#x status=%s (%#x)\n",
			       phase_name[phase], strerror(view.pidns_error),
			       strerror(view.signal_error), view.events,
			       strerror(view.status_error), view.status);
		return -EPROTO;
	}
	return 0;
}

static int run_join(struct run *r, bool mounted)
{
	int error = 0;
	int status;
	int ret;

	ret = run_spawn(r, &r->child, &error);
	if (ret || error)
		return ret ? ret : -error;
	ret = member_check(&r->child, false, mounted);
	if (ret)
		return ret;
	ret = member_reap(&r->child, &status);
	if (ret)
		return ret;
	if (!WIFEXITED(status) || WEXITSTATUS(status))
		return -EPROTO;
	return member_destroy(&r->child);
}

/* Keep fixture errors separate from the syscall result the edge checks. */
static int run_apply(struct run *r, const struct transition *edge, int *error)
{
	switch (edge->action) {
	case INSTALL_ROOT:
	case MOUNT_CHILD:
		return run_mount(r, edge->action == INSTALL_ROOT, error);
	case CLONE:
		return run_spawn(r, r->init.pid ? &r->child : &r->init, error);
	case SHARE_UTS:
		if (ioctl(r->fd, RUNFD_SHARE_NSFD, r->uts) < 0)
			*error = errno;
		return 0;
	case JOIN:
		return run_join(r, edge->from == LIVE_WITH_CHILD_MOUNT);
	case EXIT_INIT:
	case KILL_INIT:
		return run_stop(r, edge->action == KILL_INIT);
	}
	return -EINVAL;
}

struct model {
	enum phase phase;
	unsigned int seed;
	const struct transition *trace[ARRAY_SIZE(lifecycle)];
	unsigned int count;
};

static int model_step(struct model *m, struct run *r, const struct transition *edge)
{
	bool mounted = edge->to == LIVE_WITH_CHILD_MOUNT;
	int error = 0;
	int ret;

	if (m->count == ARRAY_SIZE(m->trace))
		return -ELOOP;
	m->trace[m->count++] = edge;
	ret = run_apply(r, edge, &error);
	if (ret) {
		ksft_print_msg("%s: %s\n", action_name[edge->action], strerror(-ret));
		return ret;
	}
	if (error != edge->error) {
		ksft_print_msg("%s: expected %s, got %s\n", action_name[edge->action],
			       strerror(edge->error), strerror(error));
		return error ? -error : -EPROTO;
	}
	ret = run_check(r, edge->to);
	if (ret || edge->error)
		return ret;
	if (edge->action == CLONE) {
		ret = member_check(&r->init, true, mounted);
		if (ret) {
			ksft_print_msg("read init report: %s\n", strerror(-ret));
			return ret;
		}
	}
	m->phase = edge->to;
	return 0;
}

static int model_walk(struct model *m, struct run *r)
{
	unsigned int loop_seed = m->seed;
	int ret;

	ret = run_check(r, m->phase);
	while (!ret) {
		const struct transition *loops[ARRAY_SIZE(lifecycle)];
		const struct transition *next[ARRAY_SIZE(lifecycle)];
		unsigned int nr_loops = 0;
		unsigned int nr_next = 0;
		unsigned int i;

		for (i = 0; i < ARRAY_SIZE(lifecycle); i++) {
			const struct transition *edge = &lifecycle[i];

			if (edge->from != m->phase)
				continue;
			if (edge->from == edge->to)
				loops[nr_loops++] = edge;
			else
				next[nr_next++] = edge;
		}

		/* Exercise every self-loop in random order before advancing. */
		while (nr_loops) {
			i = nr_loops > 1 ? rand_r(&loop_seed) % nr_loops : 0;
			ret = model_step(m, r, loops[i]);
			if (ret)
				return ret;
			loops[i] = loops[--nr_loops];
		}
		if (!nr_next)
			break;
		ret = model_step(m, r, next[rand_r(&m->seed) % nr_next]);
	}
	return ret;
}

static int model_run(struct model *m, struct run *r)
{
	uint32_t observed;
	int status;
	int ret;

	ret = model_walk(m, r);
	if (!ret) {
		if (m->phase != EXITED && m->phase != KILLED)
			ret = -EPROTO;
		else
			ret = member_reap(&r->init, &status);
		if (!ret && m->phase == EXITED &&
		    (!WIFEXITED(status) || WEXITSTATUS(status) != INIT_EXIT_STATUS))
			ret = -EPROTO;
		if (!ret && m->phase == KILLED &&
		    (!WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL))
			ret = -EPROTO;
		if (!ret && ioctl(r->fd, RUNFD_GET_EXIT_STATUS, &observed) < 0)
			ret = -errno;
		if (!ret && observed != (uint32_t)status)
			ret = -EPROTO;
		if (ret)
			ksft_print_msg("reap init: %s\n", strerror(-ret));
	}
	return ret;
}

static void model_print_trace(const struct model *m, unsigned int seed)
{
	unsigned int i;

	if (!m->count)
		return;
	ksft_print_msg("seed %u: ", seed);
	for (i = 0; i < m->count; i++) {
		const struct transition *edge = m->trace[i];

		printf("%s%s", i ? ", " : "", action_name[edge->action]);
		if (edge->action == JOIN)
			printf("(marker=%s)", edge->from == LIVE_WITH_CHILD_MOUNT ?
			       "present" : "absent");
		if (edge->error)
			printf(" [expect %s]", strerror(edge->error));
	}
	putchar('\n');
}

int main(int argc, char **argv)
{
	unsigned int seeds[32] = { 0, 4 };
	unsigned int count;
	unsigned int i;
	int autokill;

	ksft_print_header();
	if (argc > 2) {
		ksft_print_msg("usage: %s [seed]\n", argv[0]);
		return KSFT_FAIL;
	}

	if (argc == 2) {
		unsigned long seed;
		char *end;

		errno = 0;
		seed = strtoul(argv[1], &end, 0);
		if (errno || end == argv[1] || *end || argv[1][0] == '-' || seed > UINT_MAX) {
			ksft_print_msg("invalid seed: %s\n", argv[1]);
			return KSFT_FAIL;
		}
		seeds[0] = seed;
		count = 1;
	} else {
		ssize_t bytes = sizeof(seeds) - 2 * sizeof(*seeds);

		if (getrandom(&seeds[2], bytes, 0) != bytes) {
			ksft_print_msg("could not read random seeds\n");
			return KSFT_FAIL;
		}
		count = ARRAY_SIZE(seeds);
	}

	for (i = 0; i < count; i++) {
		struct model model = { .phase = NO_ROOT, .seed = seeds[i] };
		struct run run;
		int cleanup;
		int ret;

		ret = run_create(&run, 0);
		if (!i && ret == -ENOSYS)
			ksft_exit_skip("runfd is not available\n");
		if (!i)
			ksft_set_plan(count + 1);
		ksft_print_msg("seed %u\n", seeds[i]);
		fflush(stdout);
		if (!ret) {
			ret = run_setup(&run);
			if (ret)
				ksft_print_msg("set up IDs and UTS: %s\n", strerror(-ret));
		}
		if (!ret)
			ret = model_run(&model, &run);
		cleanup = run_destroy(&run);
		model_print_trace(&model, seeds[i]);
		if (ret)
			ksft_print_msg("run failed: %s\n", strerror(-ret));
		if (cleanup)
			ksft_print_msg("cleanup failed: %s\n", strerror(-cleanup));
		ksft_test_result(!ret && !cleanup, "runfd seed %u\n", seeds[i]);
		if (cleanup)
			break;
	}
	if (i == count) {
		autokill = run_check_autokill();
		ksft_test_result(!autokill, "RUNFD_AUTOKILL final close: %s\n",
				 strerror(-autokill));
	}
	ksft_finished();
}
#endif
