// SPDX-License-Identifier: GPL-2.0
/*
 * A uid 0 task that gave up CAP_SETFCAP must not get it back by joining a
 * user namespace whose tasks can write file capabilities for its root user,
 * or by attaching to such a task.  Mapping and file capabilities in the
 * namespaces involved have to keep working.
 *
 * "R" is a task with uid 0 and all capabilities in the initial namespace,
 * "X" one with uid 0 that gave up CAP_SETFCAP and CAP_SYS_PTRACE in its
 * permitted, effective and bounding sets, and "U" is uid 1000.
 *
 * Every test runs in a private mount namespace with a tmpfs on /tmp.
 */
#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <linux/capability.h>
#include <linux/mount.h>

#include "kselftest_harness.h"

#ifndef __NR_pidfd_open
#define __NR_pidfd_open 434
#endif
#ifndef __NR_pidfd_getfd
#define __NR_pidfd_getfd 438
#endif
#ifndef __NR_open_tree
#define __NR_open_tree 428
#endif
#ifndef __NR_move_mount
#define __NR_move_mount 429
#endif
#ifndef __NR_mount_setattr
#define __NR_mount_setattr 442
#endif

/* Exit codes of a copy of this program run with SETFCAP_TEST_CAPS set. */
#define CAPS_HAS_SYS_ADMIN	42
#define CAPS_NO_SYS_ADMIN	43

/* A step that wasn't the one under test went wrong. */
#define SETUP_ERROR		(-1000)

static int capget_v3(struct __user_cap_data_struct d[2])
{
	struct __user_cap_header_struct h = { _LINUX_CAPABILITY_VERSION_3, 0 };

	return syscall(SYS_capget, &h, d);
}

__attribute__((constructor)) static void report_caps(void)
{
	struct __user_cap_data_struct d[2];

	if (!getenv("SETFCAP_TEST_CAPS"))
		return;
	if (capget_v3(d))
		_exit(1);
	_exit(d[0].effective & (1u << CAP_SYS_ADMIN) ?
	      CAPS_HAS_SYS_ADMIN : CAPS_NO_SYS_ADMIN);
}

/* X: uid 0 without CAP_SETFCAP and CAP_SYS_PTRACE */
static void restrict_root(void)
{
	struct __user_cap_header_struct h = { _LINUX_CAPABILITY_VERSION_3, 0 };
	struct __user_cap_data_struct d[2];
	unsigned int drop = (1u << CAP_SETFCAP) | (1u << CAP_SYS_PTRACE);

	if (prctl(PR_CAPBSET_DROP, CAP_SETFCAP) ||
	    prctl(PR_CAPBSET_DROP, CAP_SYS_PTRACE) || capget_v3(d))
		_exit(99);
	d[0].effective &= ~drop;
	d[0].permitted &= ~drop;
	if (syscall(SYS_capset, &h, d))
		_exit(99);
}

/* Give up CAP_SETFCAP only in the permitted and effective set. */
static void drop_setfcap_keep_bset(void)
{
	struct __user_cap_header_struct h = { _LINUX_CAPABILITY_VERSION_3, 0 };
	struct __user_cap_data_struct d[2];

	if (capget_v3(d))
		_exit(99);
	d[0].effective &= ~(1u << CAP_SETFCAP);
	d[0].permitted &= ~(1u << CAP_SETFCAP);
	if (syscall(SYS_capset, &h, d))
		_exit(99);
}

/* Give up CAP_SETFCAP only, keep CAP_SYS_PTRACE. */
static void drop_setfcap(void)
{
	struct __user_cap_header_struct h = { _LINUX_CAPABILITY_VERSION_3, 0 };
	struct __user_cap_data_struct d[2];

	if (prctl(PR_CAPBSET_DROP, CAP_SETFCAP) || capget_v3(d))
		_exit(99);
	d[0].effective &= ~(1u << CAP_SETFCAP);
	d[0].permitted &= ~(1u << CAP_SETFCAP);
	if (syscall(SYS_capset, &h, d))
		_exit(99);
}

static void become_user(void)
{
	if (setresgid(1000, 1000, 1000) || setresuid(1000, 1000, 1000))
		_exit(99);
	prctl(PR_SET_DUMPABLE, 1);
}

static long wr(int fd, const char *s)
{
	long r = write(fd, s, strlen(s));

	return r < 0 ? -errno : 0;
}

static long write_file(int pid, const char *name, const char *s)
{
	char path[64];
	long r;
	int fd;

	if (pid)
		snprintf(path, sizeof(path), "/proc/%d/%s", pid, name);
	else
		snprintf(path, sizeof(path), "/proc/self/%s", name);
	fd = open(path, O_WRONLY);
	if (fd < 0)
		return -errno;
	r = wr(fd, s);
	close(fd);
	return r;
}

static long write_map(int pid, const char *map)
{
	return write_file(pid, "uid_map", map);
}

/* both maps, as the setup for a test rather than its subject */
static long map_both(int pid, const char *map)
{
	if (write_map(pid, map) || write_file(pid, "setgroups", "deny") ||
	    write_file(pid, "gid_map", map))
		return SETUP_ERROR;
	return 0;
}

/* what an unprivileged user does after unshare(CLONE_NEWUSER) */
static long map_user(void)
{
	return map_both(0, "0 1000 1\n");
}

static long join(int pid)
{
	char path[64];
	int fd, r;

	snprintf(path, sizeof(path), "/proc/%d/ns/user", pid);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return SETUP_ERROR;
	r = setns(fd, CLONE_NEWUSER);
	close(fd);
	return r ? -errno : 0;
}

/* security.capability with CAP_SYS_ADMIN in permitted and effective; v2 if rootid < 0 */
static long set_fcap(const char *path, int rootid)
{
	struct vfs_ns_cap_data d;
	int v3 = rootid >= 0;

	memset(&d, 0, sizeof(d));
	d.magic_etc = htole32((v3 ? VFS_CAP_REVISION_3 : VFS_CAP_REVISION_2) |
			      VFS_CAP_FLAGS_EFFECTIVE);
	d.data[0].permitted = htole32(1u << CAP_SYS_ADMIN);
	d.rootid = htole32(rootid);
	if (setxattr(path, "security.capability", &d,
		     v3 ? XATTR_CAPS_SZ_3 : XATTR_CAPS_SZ_2, 0))
		return -errno;
	return 0;
}

/* a copy of this program, owned by uid */
static int new_file(const char *path, int uid)
{
	char buf[65536];
	int in, out;
	ssize_t n;

	unlink(path);
	in = open("/proc/self/exe", O_RDONLY);
	out = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
	if (in < 0 || out < 0)
		return -1;
	while ((n = read(in, buf, sizeof(buf))) > 0)
		if (write(out, buf, n) != n)
			return -1;
	if (fchown(out, uid, uid) || fchmod(out, 0755))
		return -1;
	close(in);
	close(out);
	return 0;
}

/* Does U get CAP_SYS_ADMIN from the file capabilities of path? */
static int user_gets_sys_admin(const char *path)
{
	int pid, st;

	pid = fork();
	if (pid < 0)
		return 0;
	if (!pid) {
		become_user();
		setenv("SETFCAP_TEST_CAPS", "1", 1);
		execl(path, path, NULL);
		_exit(1);
	}
	if (waitpid(pid, &st, 0) != pid)
		return 0;
	return WIFEXITED(st) && WEXITSTATUS(st) == CAPS_HAS_SYS_ADMIN;
}

/* run fn in a child and return what it returns */
static long in_child(long (*fn)(void *), void *arg)
{
	int p[2], pid;
	long r = SETUP_ERROR;

	if (pipe(p))
		return SETUP_ERROR;
	pid = fork();
	if (!pid) {
		close(p[0]);
		r = fn(arg);
		if (write(p[1], &r, sizeof(r)) != sizeof(r))
			_exit(1);
		_exit(0);
	}
	close(p[1]);
	if (pid < 0 || read(p[0], &r, sizeof(r)) != sizeof(r))
		r = SETUP_ERROR;
	close(p[0]);
	if (pid > 0)
		waitpid(pid, NULL, 0);
	return r;
}

/* A task that unshares a user namespace and waits. */
struct holder {
	int pid, go;
};

enum holder_kind {
	HOLDER_ROOT,		/* R */
	HOLDER_RESTRICTED,	/* X */
	HOLDER_USER,		/* U, maps "0 1000 1" itself */
};

static struct holder spawn_holder(enum holder_kind kind, int map_fd_at)
{
	struct holder h = { -1, -1 };
	int ready[2], go[2];
	char c;

	if (pipe(ready) || pipe(go))
		return h;
	h.pid = fork();
	if (!h.pid) {
		close(ready[0]);
		close(go[1]);
		if (kind == HOLDER_RESTRICTED)
			restrict_root();
		if (kind == HOLDER_USER)
			become_user();
		if (unshare(CLONE_NEWUSER))
			_exit(1);
		if (kind == HOLDER_USER && map_user())
			_exit(1);
		if (map_fd_at)
			dup2(open("/proc/self/uid_map", O_WRONLY), map_fd_at);
		if (write(ready[1], "r", 1) != 1)
			_exit(1);
		if (read(go[0], &c, 1) < 0)
			_exit(1);
		_exit(0);
	}
	close(ready[1]);
	close(go[0]);
	if (read(ready[0], &c, 1) != 1)
		h.pid = -1;
	close(ready[0]);
	h.go = go[1];
	return h;
}

static void reap_holder(struct holder h)
{
	if (h.pid <= 0)
		return;
	close(h.go);
	kill(h.pid, SIGKILL);
	waitpid(h.pid, NULL, 0);
}

/* ... whose maps are written from the parent namespace by the caller */
static struct holder spawn_mapped(enum holder_kind kind, const char *map)
{
	struct holder h = spawn_holder(kind, 0);

	if (h.pid > 0 && map_both(h.pid, map)) {
		reap_holder(h);
		h.pid = -1;
	}
	return h;
}

/*
 * ... that joins the user namespace of pid instead, runs prep there and, if
 * new_ns is set, unshares another one
 */
static struct holder spawn_joined(int pid, void (*prep)(void), int new_ns)
{
	struct holder h = { -1, -1 };
	int ready[2], go[2];
	char c;

	if (pipe(ready) || pipe(go))
		return h;
	h.pid = fork();
	if (!h.pid) {
		close(ready[0]);
		close(go[1]);
		if (join(pid))
			_exit(1);
		if (prep)
			prep();
		if (new_ns && unshare(CLONE_NEWUSER))
			_exit(1);
		if (write(ready[1], "r", 1) != 1)
			_exit(1);
		if (read(go[0], &c, 1) < 0)
			_exit(1);
		_exit(0);
	}
	close(ready[1]);
	close(go[0]);
	if (h.pid > 0 && read(ready[0], &c, 1) != 1) {
		kill(h.pid, SIGKILL);
		waitpid(h.pid, NULL, 0);
		h.pid = -1;
	}
	close(ready[0]);
	h.go = go[1];
	return h;
}

#define PID(a) (((struct holder *)(a))->pid)

static long attach_only(int pid)
{
	if (ptrace(PTRACE_ATTACH, pid, 0, 0))
		return -errno;
	waitpid(pid, NULL, 0);
	ptrace(PTRACE_DETACH, pid, 0, 0);
	return 0;
}

/* /tmp idmapped with the user namespace of pid, at /mnt */
static int idmap_tmp(int pid)
{
	struct mount_attr attr = { .attr_set = MOUNT_ATTR_IDMAP };
	char path[64];
	int tfd, nsfd;

	mkdir("/mnt", 0755);
	snprintf(path, sizeof(path), "/proc/%d/ns/user", pid);
	nsfd = open(path, O_RDONLY);
	tfd = syscall(__NR_open_tree, AT_FDCWD, "/tmp",
		      OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC);
	if (nsfd < 0 || tfd < 0)
		return -1;
	attr.userns_fd = nsfd;
	if (syscall(__NR_mount_setattr, tfd, "", AT_EMPTY_PATH, &attr,
		    sizeof(attr)))
		return -1;
	if (syscall(__NR_move_mount, tfd, "", AT_FDCWD, "/mnt",
		    MOVE_MOUNT_F_EMPTY_PATH))
		return -1;
	close(tfd);
	close(nsfd);
	return 0;
}

/* Each test: private mounts, a tmpfs on /tmp with copies of this program */
static void prepare(struct __test_metadata *_metadata)
{
	ASSERT_EQ(unshare(CLONE_NEWNS), 0);
	ASSERT_EQ(mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL), 0);
	ASSERT_EQ(mount("tmpfs", "/tmp", "tmpfs", 0, "mode=1777"), 0);
	ASSERT_EQ(new_file("/tmp/x", 0), 0);
	ASSERT_EQ(new_file("/tmp/u", 1000), 0);
	mkdir("/mnt", 0755);
}

FIXTURE(setfcap) {};

FIXTURE_SETUP(setfcap)
{
	if (geteuid())
		SKIP(return, "needs root");
	prepare(_metadata);
}

FIXTURE_TEARDOWN(setfcap) {}

/* ---------------------------------------------------------------------- */
/* Mapping uid 0 of the parent                                           */

static long x_maps_from_parent(void *a)
{
	restrict_root();
	return write_map(PID(a), "0 0 1\n");
}

TEST_F(setfcap, map_from_parent_without_setfcap)
{
	struct holder h;

	h = spawn_holder(HOLDER_ROOT, 0);
	ASSERT_GT(h.pid, 0);
	EXPECT_EQ(in_child(x_maps_from_parent, &h), -EPERM);
	reap_holder(h);
}

static long x_maps_own(void *a)
{
	restrict_root();
	if (unshare(CLONE_NEWUSER))
		return SETUP_ERROR;
	return write_map(0, "0 0 1\n");
}

TEST_F(setfcap, map_own_without_setfcap)
{
	EXPECT_EQ(in_child(x_maps_own, NULL), -EPERM);
}

/* What has to keep working. */

static long r_maps_own(void *a)
{
	if (unshare(CLONE_NEWUSER))
		return SETUP_ERROR;
	return write_map(0, "0 0 1\n");
}

TEST_F(setfcap, map_own)
{
	EXPECT_EQ(in_child(r_maps_own, NULL), 0);
}

static long r_maps_from_parent(void *a)
{
	return write_map(PID(a), "0 0 1000\n");
}

TEST_F(setfcap, map_from_parent)
{
	struct holder h;

	h = spawn_holder(HOLDER_ROOT, 0);
	ASSERT_GT(h.pid, 0);
	EXPECT_EQ(in_child(r_maps_from_parent, &h), 0);
	reap_holder(h);
}

static long child_maps(void *a)
{
	return write_map(0, "0 0 1\n");
}

static long r_child_maps(void *a)
{
	if (unshare(CLONE_NEWUSER))
		return SETUP_ERROR;
	return in_child(child_maps, NULL);
}

TEST_F(setfcap, map_by_child_of_creator)
{
	EXPECT_EQ(in_child(r_child_maps, NULL), 0);
}

static long r_joins_and_maps(void *a)
{
	long r = join(PID(a));

	if (r)
		return r;
	return write_map(0, "0 0 1\n");
}

TEST_F(setfcap, map_after_setns_with_setfcap)
{
	struct holder h;

	h = spawn_holder(HOLDER_ROOT, 0);
	ASSERT_GT(h.pid, 0);
	EXPECT_EQ(in_child(r_joins_and_maps, &h), 0);
	reap_holder(h);
}

static long r_joins_writes_fd(void *a)
{
	void **v = a;
	long r = join(PID(v[0]));

	if (r)
		return r;
	return wr(*(int *)v[1], "0 0 1\n");
}

TEST_F(setfcap, map_opened_in_parent_written_inside)
{
	struct holder h;
	char path[64];
	void *v[2];
	int fd;

	h = spawn_holder(HOLDER_ROOT, 0);
	ASSERT_GT(h.pid, 0);
	snprintf(path, sizeof(path), "/proc/%d/uid_map", h.pid);
	fd = open(path, O_WRONLY);
	ASSERT_GE(fd, 0);
	v[0] = &h;
	v[1] = &fd;
	EXPECT_EQ(in_child(r_joins_writes_fd, v), 0);
	close(fd);
	reap_holder(h);
}

static long u_nested_maps_own(void *a)
{
	become_user();
	if (unshare(CLONE_NEWUSER) || map_user())
		return SETUP_ERROR;
	return in_child(r_maps_own, NULL);
}

TEST_F(setfcap, map_unprivileged_nested)
{
	EXPECT_EQ(in_child(u_nested_maps_own, NULL), 0);
}

static long u_nested_maps_child(void *a)
{
	struct holder h;
	long r;

	become_user();
	if (unshare(CLONE_NEWUSER) || map_user())
		return SETUP_ERROR;
	h = spawn_holder(HOLDER_ROOT, 0);
	if (h.pid <= 0)
		return SETUP_ERROR;
	r = write_map(h.pid, "0 0 1\n");
	reap_holder(h);
	return r;
}

TEST_F(setfcap, map_unprivileged_nested_from_parent)
{
	EXPECT_EQ(in_child(u_nested_maps_child, NULL), 0);
}

/* ---------------------------------------------------------------------- */
/* File capabilities                                                       */

/* What has to keep working. */

static long r_maps_sets_fcap(void *a)
{
	if (unshare(CLONE_NEWUSER) || map_both(0, "0 0 1\n"))
		return SETUP_ERROR;
	return set_fcap("/tmp/x", -1);
}

TEST_F(setfcap, fcap_own_ns)
{
	EXPECT_EQ(in_child(r_maps_sets_fcap, NULL), 0);
	EXPECT_TRUE(user_gets_sys_admin("/tmp/x"));
}

static long r_joins_sets_fcap(void *a)
{
	long r = join(PID(a));

	if (r)
		return r;
	return set_fcap("/tmp/x", -1);
}

TEST_F(setfcap, fcap_after_setns_with_setfcap)
{
	struct holder h;

	h = spawn_mapped(HOLDER_ROOT, "0 0 1\n");
	ASSERT_GT(h.pid, 0);
	EXPECT_EQ(in_child(r_joins_sets_fcap, &h), 0);
	reap_holder(h);
}

static long u_sets_fcap(void *a)
{
	become_user();
	if (unshare(CLONE_NEWUSER) || map_user())
		return SETUP_ERROR;
	return set_fcap("/tmp/u", -1);
}

TEST_F(setfcap, fcap_unprivileged)
{
	EXPECT_EQ(in_child(u_sets_fcap, NULL), 0);
}

static long u_nested_sets_fcap_inner(void *a)
{
	if (unshare(CLONE_NEWUSER) || map_both(0, "0 0 1\n"))
		return SETUP_ERROR;
	return set_fcap("/tmp/u", -1);
}

static long u_nested_sets_fcap(void *a)
{
	become_user();
	if (unshare(CLONE_NEWUSER) || map_user())
		return SETUP_ERROR;
	return in_child(u_nested_sets_fcap_inner, NULL);
}

TEST_F(setfcap, fcap_unprivileged_nested)
{
	EXPECT_EQ(in_child(u_nested_sets_fcap, NULL), 0);
}

static long u_joins_own_sets_fcap(void *a)
{
	long r;

	become_user();
	r = join(PID(a));
	if (r)
		return r;
	return set_fcap("/tmp/u", -1);
}

TEST_F(setfcap, fcap_unprivileged_after_setns)
{
	struct holder h;

	h = spawn_holder(HOLDER_USER, 0);
	ASSERT_GT(h.pid, 0);
	EXPECT_EQ(in_child(u_joins_own_sets_fcap, &h), 0);
	reap_holder(h);
}

/* ---------------------------------------------------------------------- */
/* Idmapped mounts: a container's rootfs can make its root host uid 0.     */
/* That is up to whoever sets up the mount, so X may still join.           */

struct idmap_case {
	const char *ns_map, *idmap_map;
	int file_uid, restricted;
};

struct idmap_join {
	int pid, restricted;
};

/* join the namespace from a sibling of its holder and write the xattr */
static long idmap_joins_sets_fcap(void *a)
{
	const struct idmap_join *j = a;

	if (j->restricted)
		restrict_root();
	return join(j->pid) ? SETUP_ERROR : set_fcap("/mnt/x", 0);
}

/* returns 1 to skip: no idmapped mounts on tmpfs */
static int idmap_case(const struct idmap_case *c, long *r)
{
	struct holder ns, im = { -1, -1 };
	struct idmap_join j;
	int ret = -1;

	ns = spawn_mapped(HOLDER_ROOT, c->ns_map);
	if (ns.pid <= 0)
		return -1;
	if (c->idmap_map) {
		im = spawn_mapped(HOLDER_ROOT, c->idmap_map);
		if (im.pid <= 0)
			goto out;
	}
	if (new_file("/tmp/x", c->file_uid))
		goto out;
	if (idmap_tmp(c->idmap_map ? im.pid : ns.pid)) {
		ret = 1;
		goto out;
	}
	j.pid = ns.pid;
	j.restricted = c->restricted;
	*r = in_child(idmap_joins_sets_fcap, &j);
	umount2("/mnt", MNT_DETACH);
	ret = 0;
out:
	reap_holder(ns);
	reap_holder(im);
	return ret;
}

FIXTURE(idmap) {};

FIXTURE_VARIANT(idmap) {
	struct idmap_case c;
	long expect;
};

/* R in its container writes through the container's own idmapped rootfs */
FIXTURE_VARIANT_ADD(idmap, container_root) {
	.c = { "0 100000 1000\n", NULL, 0, 0 },
	.expect = 0,
};

/* left to the admin: the container doesn't map host uid 0 */
FIXTURE_VARIANT_ADD(idmap, container_without_host_root) {
	.c = { "0 100000 1000\n", NULL, 0, 1 },
	.expect = 0,
};

FIXTURE_VARIANT_ADD(idmap, unrelated_idmap) {
	.c = { "0 100000 1000\n", "200000 100000 1\n", 200000, 1 },
	.expect = 0,
};

FIXTURE_SETUP(idmap)
{
	if (geteuid())
		SKIP(return, "needs root");
	prepare(_metadata);
}

FIXTURE_TEARDOWN(idmap) {}

TEST_F(idmap, fcap)
{
	long r = SETUP_ERROR;
	int ret;

	ret = idmap_case(&variant->c, &r);
	ASSERT_GE(ret, 0);
	if (ret == 1)
		SKIP(return, "no idmapped mounts on tmpfs");
	EXPECT_EQ(r, variant->expect);
}

/* ---------------------------------------------------------------------- */
/* setns()                                                                 */
/*                                                                         */
/* A task that joins gets a full capability set in the namespace, so      */
/* mapping uid 0 or writing file capabilities afterwards has no check of  */
/* its own: setns() is the one.                                           */

static long x_joins(void *a)
{
	restrict_root();
	return join(PID(a));
}

static long r_joins(void *a)
{
	return join(PID(a));
}

TEST_F(setfcap, setns_ns_mapping_host_root)
{
	struct holder h;

	h = spawn_mapped(HOLDER_ROOT, "0 0 1\n");
	ASSERT_GT(h.pid, 0);
	EXPECT_EQ(in_child(x_joins, &h), -EPERM);
	reap_holder(h);
}

/* the root user can be mapped at any uid */
TEST_F(setfcap, setns_ns_mapping_host_root_at_nonzero_uid)
{
	struct holder h;

	h = spawn_mapped(HOLDER_ROOT, "5 0 1\n");
	ASSERT_GT(h.pid, 0);
	EXPECT_EQ(in_child(x_joins, &h), -EPERM);
	reap_holder(h);
}

TEST_F(setfcap, setns_ns_without_map_yet)
{
	struct holder h;

	h = spawn_holder(HOLDER_ROOT, 0);
	ASSERT_GT(h.pid, 0);
	EXPECT_EQ(in_child(x_joins, &h), -EPERM);
	reap_holder(h);
}

/* the same one level down, among tasks of an unprivileged user */
static long u_nested_x_joins(void *a)
{
	struct holder h;
	long r;

	become_user();
	if (unshare(CLONE_NEWUSER) || map_user())
		return SETUP_ERROR;
	/* R-like: full set in the user's namespace */
	h = spawn_holder(HOLDER_ROOT, 0);
	if (h.pid <= 0)
		return SETUP_ERROR;
	r = in_child(x_joins, &h);
	reap_holder(h);
	return r;
}

TEST_F(setfcap, setns_nested_unprivileged)
{
	EXPECT_EQ(in_child(u_nested_x_joins, NULL), -EPERM);
}

/* host uid 0 is uid 5 of the parent, which the owner may map without it */
static long x_joins_unmapped_under_nonzero_root(void *a)
{
	struct holder p, n;
	long r;

	p = spawn_mapped(HOLDER_ROOT, "5 0 1\n");
	if (p.pid <= 0)
		return SETUP_ERROR;
	n = spawn_joined(p.pid, restrict_root, 1);
	r = n.pid > 0 ? in_child(x_joins, &n) : SETUP_ERROR;
	reap_holder(n);
	reap_holder(p);
	return r;
}

TEST_F(setfcap, setns_ns_without_map_yet_root_at_nonzero_uid)
{
	EXPECT_EQ(in_child(x_joins_unmapped_under_nonzero_root, NULL), -EPERM);
}

/* X moves its euid away from 0 and takes back its other capabilities */
static long x_with_other_euid_joins(void *a)
{
	struct __user_cap_header_struct h = { _LINUX_CAPABILITY_VERSION_3, 0 };
	struct __user_cap_data_struct d[2];
	char path[64];
	int fd, r;

	restrict_root();
	snprintf(path, sizeof(path), "/proc/%d/ns/user", PID(a));
	fd = open(path, O_RDONLY);
	if (fd < 0 || setresuid(-1, 1000, -1) || capget_v3(d))
		return SETUP_ERROR;
	d[0].effective = d[0].permitted;
	d[1].effective = d[1].permitted;
	if (syscall(SYS_capset, &h, d))
		return SETUP_ERROR;
	r = setns(fd, CLONE_NEWUSER);
	close(fd);
	return r ? -errno : 0;
}

TEST_F(setfcap, setns_with_other_euid)
{
	struct holder h;

	h = spawn_mapped(HOLDER_ROOT, "0 0 1\n");
	ASSERT_GT(h.pid, 0);
	EXPECT_EQ(in_child(x_with_other_euid_joins, &h), -EPERM);
	reap_holder(h);
}

/* its creator had no CAP_SETFCAP, so nobody in there can map uid 0 */
TEST_F(setfcap, setns_ns_created_without_setfcap)
{
	struct holder h;

	h = spawn_holder(HOLDER_RESTRICTED, 0);
	ASSERT_GT(h.pid, 0);
	EXPECT_EQ(in_child(x_joins, &h), 0);
	reap_holder(h);
}

/* a container that doesn't map host uid 0 */
TEST_F(setfcap, setns_container)
{
	struct holder h;

	h = spawn_mapped(HOLDER_ROOT, "0 100000 1000\n");
	ASSERT_GT(h.pid, 0);
	EXPECT_EQ(in_child(x_joins, &h), 0);
	reap_holder(h);
}

TEST_F(setfcap, setns_unprivileged_ns)
{
	struct holder h;

	h = spawn_holder(HOLDER_USER, 0);
	ASSERT_GT(h.pid, 0);
	EXPECT_EQ(in_child(r_joins, &h), 0);
	reap_holder(h);
}

/* ---------------------------------------------------------------------- */
/* ptrace                                                                  */

static long x_attaches(void *a)
{
	restrict_root();
	return attach_only(PID(a));
}

static long r_attaches(void *a)
{
	return attach_only(PID(a));
}

TEST_F(setfcap, ptrace_into_ns_without_map_yet)
{
	struct holder h;

	h = spawn_holder(HOLDER_ROOT, 0);
	ASSERT_GT(h.pid, 0);
	EXPECT_EQ(in_child(x_attaches, &h), -EPERM);
	reap_holder(h);
}

static long x_takes_fd(void *a)
{
	int pfd, fd;

	restrict_root();
	pfd = syscall(__NR_pidfd_open, PID(a), 0);
	if (pfd < 0)
		return SETUP_ERROR;
	fd = syscall(__NR_pidfd_getfd, pfd, 100, 0);
	if (fd < 0)
		return -errno;
	close(fd);
	return 0;
}

/* pidfd_getfd() checks for PTRACE_MODE_ATTACH */
TEST_F(setfcap, ptrace_pidfd_getfd)
{
	struct holder h;

	h = spawn_holder(HOLDER_ROOT, 100);
	ASSERT_GT(h.pid, 0);
	EXPECT_EQ(in_child(x_takes_fd, &h), -EPERM);
	reap_holder(h);
}

TEST_F(setfcap, ptrace_into_ns_mapping_host_root)
{
	struct holder h;

	h = spawn_mapped(HOLDER_ROOT, "0 0 1\n");
	ASSERT_GT(h.pid, 0);
	EXPECT_EQ(in_child(x_attaches, &h), -EPERM);
	reap_holder(h);
}

/* X attaches to a task that joined the namespace and ran prep there */
struct joined_target {
	int pid;
	void (*prep)(void);
};

static long x_attaches_joiner(void *a)
{
	const struct joined_target *j = a;
	struct holder t;
	long r;

	t = spawn_joined(j->pid, j->prep, 0);
	if (t.pid <= 0)
		return SETUP_ERROR;
	r = in_child(x_attaches, &t);
	reap_holder(t);
	return r;
}

/* an execve() as uid 0 gives the target CAP_SETFCAP back from its bset */
TEST_F(setfcap, ptrace_target_with_setfcap_in_bset)
{
	struct joined_target j = { 0, drop_setfcap_keep_bset };
	struct holder h;

	h = spawn_mapped(HOLDER_ROOT, "0 0 1\n");
	ASSERT_GT(h.pid, 0);
	j.pid = h.pid;
	EXPECT_EQ(in_child(x_attaches_joiner, &j), -EPERM);
	reap_holder(h);
}

/* a target that gave CAP_SETFCAP up for good */
TEST_F(setfcap, ptrace_target_without_setfcap)
{
	struct joined_target j = { 0, restrict_root };
	struct holder h;

	h = spawn_mapped(HOLDER_ROOT, "0 0 1\n");
	ASSERT_GT(h.pid, 0);
	j.pid = h.pid;
	EXPECT_EQ(in_child(x_attaches_joiner, &j), 0);
	reap_holder(h);
}

/*
 * PTRACE_TRACEME from a child that joined a namespace mapping host uid 0,
 * with a parent that gave up CAP_SETFCAP and CAP_SYS_PTRACE after the fork
 */
struct traceme {
	int pid, restricted;
};

static long parent_of_traceme(void *a)
{
	const struct traceme *t = a;
	int p[2], go[2], pid;
	long r = SETUP_ERROR;
	char c;

	if (pipe(p) || pipe(go))
		return SETUP_ERROR;
	pid = fork();
	if (!pid) {
		close(p[0]);
		close(go[1]);
		if (read(go[0], &c, 1) != 1)
			_exit(1);
		if (join(t->pid))
			r = SETUP_ERROR;
		else
			r = ptrace(PTRACE_TRACEME, 0, 0, 0) ? -errno : 0;
		if (write(p[1], &r, sizeof(r)) != sizeof(r))
			_exit(1);
		_exit(0);
	}
	close(p[1]);
	close(go[0]);
	if (pid < 0) {
		r = SETUP_ERROR;
	} else {
		if (t->restricted)
			restrict_root();
		if (write(go[1], "g", 1) != 1 ||
		    read(p[0], &r, sizeof(r)) != sizeof(r))
			r = SETUP_ERROR;
	}
	close(go[1]);
	close(p[0]);
	if (pid > 0) {
		kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);
	}
	return r;
}

TEST_F(setfcap, ptrace_traceme_by_restricted_parent)
{
	struct traceme t = { 0, 1 };
	struct holder h;

	h = spawn_mapped(HOLDER_ROOT, "0 0 1\n");
	ASSERT_GT(h.pid, 0);
	t.pid = h.pid;
	EXPECT_EQ(in_child(parent_of_traceme, &t), -EPERM);
	reap_holder(h);
}

TEST_F(setfcap, ptrace_traceme_by_parent_with_setfcap)
{
	struct traceme t = { 0, 0 };
	struct holder h;

	h = spawn_mapped(HOLDER_ROOT, "0 0 1\n");
	ASSERT_GT(h.pid, 0);
	t.pid = h.pid;
	EXPECT_EQ(in_child(parent_of_traceme, &t), 0);
	reap_holder(h);
}

TEST_F(setfcap, ptrace_into_container)
{
	struct holder h;

	h = spawn_mapped(HOLDER_ROOT, "0 100000 1000\n");
	ASSERT_GT(h.pid, 0);
	EXPECT_EQ(in_child(x_attaches, &h), 0);
	reap_holder(h);
}

TEST_F(setfcap, ptrace_ns_mapping_only_user)
{
	struct holder h;

	h = spawn_mapped(HOLDER_ROOT, "0 1000 1\n");
	ASSERT_GT(h.pid, 0);
	EXPECT_EQ(in_child(x_attaches, &h), 0);
	reap_holder(h);
}

TEST_F(setfcap, ptrace_between_restricted)
{
	struct holder h;

	h = spawn_holder(HOLDER_RESTRICTED, 0);
	ASSERT_GT(h.pid, 0);
	EXPECT_EQ(in_child(x_attaches, &h), 0);
	reap_holder(h);
}

TEST_F(setfcap, ptrace_with_setfcap)
{
	struct holder h;

	h = spawn_holder(HOLDER_ROOT, 0);
	ASSERT_GT(h.pid, 0);
	EXPECT_EQ(in_child(r_attaches, &h), 0);
	reap_holder(h);
}

/* CAP_SYS_PTRACE gives control of tasks with CAP_SETFCAP anyway */
static long ptracer_attaches(void *a)
{
	drop_setfcap();
	return attach_only(PID(a));
}

TEST_F(setfcap, ptrace_with_sys_ptrace)
{
	struct holder h;

	h = spawn_mapped(HOLDER_ROOT, "0 0 1\n");
	ASSERT_GT(h.pid, 0);
	EXPECT_EQ(in_child(ptracer_attaches, &h), 0);
	reap_holder(h);
}

static long x_reads_environ(void *a)
{
	char path[64];
	int fd;

	restrict_root();
	snprintf(path, sizeof(path), "/proc/%d/environ", PID(a));
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -errno;
	close(fd);
	return 0;
}

/* PTRACE_MODE_READ is unchanged */
TEST_F(setfcap, ptrace_read_mode_unchanged)
{
	struct holder h;

	h = spawn_holder(HOLDER_ROOT, 0);
	ASSERT_GT(h.pid, 0);
	EXPECT_EQ(in_child(x_reads_environ, &h), 0);
	reap_holder(h);
}

TEST_HARNESS_MAIN
