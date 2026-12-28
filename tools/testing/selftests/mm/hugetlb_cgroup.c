// SPDX-License-Identifier: GPL-2.0
/*
 * HugeTLB cgroup reservation and fault accounting selftest.
 *
 * Tests the userspace-facing HugeTLB cgroup interface documented in
 * Documentation/admin-guide/cgroup-v1/hugetlb.rst and
 * Documentation/admin-guide/cgroup-v2.rst across cgroup v1 and v2 and
 * across huge page sizes with enough pool pages.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/mman.h>
#include <mntent.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "cgroup_util.h"
#include "kselftest.h"
#include "vm_util.h"

#define MAX_HUGEPAGE_SIZES 16
#define POOL_PAGES 3
#define GIGANTIC_SIZE (1UL << 30)
#define ROOT_MAX (PATH_MAX - 256)
#define SUB_MAX (PATH_MAX - 128)
#define CGROUP_WAIT_MS 1000

enum alloc_method {
	METHOD_HUGETLBFS,
	METHOD_MMAP_HUGETLB,
	METHOD_SHM,
};

enum single_kind {
	CASE_RESERVE,
	CASE_WRITE,
	CASE_EXCEED_RSVD,
	CASE_EXCEED_FAULT,
};

enum child_stage {
	STAGE_OK = 0,
	STAGE_ENTER_FAIL,
	STAGE_OPEN_FAIL,
	STAGE_MAP_FAIL,
	STAGE_SHMAT_FAIL,
};

struct child_status {
	enum child_stage stage;
	int err;
};

struct cg_files {
	const char *usage;
	const char *limit;
	const char *rsvd_usage;
	const char *rsvd_limit;
};

static const struct cg_files v1_files = {
	.usage = "usage_in_bytes",
	.limit = "limit_in_bytes",
	.rsvd_usage = "rsvd.usage_in_bytes",
	.rsvd_limit = "rsvd.limit_in_bytes",
};

static const struct cg_files v2_files = {
	.usage = "current",
	.limit = "max",
	.rsvd_usage = "rsvd.current",
	.rsvd_limit = "rsvd.max",
};

struct cg_ctx {
	bool is_v2;
	const struct cg_files *files;
	char root[ROOT_MAX];
	bool created_dir;
	bool mounted;
	bool added_subtree_ctrl;
	bool active;
};

struct worker_spec {
	const char *cg_dir;
	const char *file_path;
	unsigned long hsize;
	unsigned long nr_pages;
	enum alloc_method method;
	bool priv;
	bool populate;
	bool noreserve;
	bool do_write;
};

struct worker_proc {
	pid_t pid;
	int p2c_w;
	bool exited;
	int wait_status;
};

struct size_info {
	unsigned long hsize;
	char label[32];
	bool runnable;
	char skip_reason[128];
};

/* Global state for atexit() cleanup (parent process only). */
static pid_t parent_pid;
static pid_t active_pid1;
static pid_t active_pid2;
static int active_fd1 = -1;
static int active_fd2 = -1;
static struct cg_ctx active_cg;
static char active_sub1[SUB_MAX];
static char active_sub2[SUB_MAX];
static char active_mnt[ROOT_MAX];
static bool active_mnt_mounted;

static const char *method_name(enum alloc_method m)
{
	static const char * const names[] = { "hugetlbfs", "mmap", "shm" };

	return names[m];
}

/* Match kernel mem_fmt() in mm/hugetlb_cgroup.c */
static void format_hsize_label(char *buf, size_t len, unsigned long hsize)
{
	if (hsize >= (1UL << 30))
		snprintf(buf, len, "%luGB", hsize >> 30);
	else if (hsize >= (1UL << 20))
		snprintf(buf, len, "%luMB", hsize >> 20);
	else
		snprintf(buf, len, "%luKB", hsize >> 10);
}

/*
 * Block termination signals across any syscall that mutates system state
 * cleaned up by cleanup_all() (fork, mount, +hugetlb write, umount/rmdir,
 * child cgroup create/destroy) until the corresponding global tracking state
 * is updated.
 */
static void block_term_signals(sigset_t *old)
{
	sigset_t blk;

	sigemptyset(&blk);
	sigaddset(&blk, SIGINT);
	sigaddset(&blk, SIGTERM);
	sigaddset(&blk, SIGHUP);
	sigaddset(&blk, SIGQUIT);
	sigprocmask(SIG_BLOCK, &blk, old);
}

static int read_hugetlb_cgroup_info(int *hier_id, int *nr_cgrps)
{
	char line[256], name[64];
	int hier, num, enabled;
	FILE *fp;

	fp = fopen("/proc/cgroups", "r");
	if (!fp)
		return -1;

	while (fgets(line, sizeof(line), fp)) {
		if (sscanf(line, "%63s %d %d %d",
			   name, &hier, &num, &enabled) == 4 &&
		    strcmp(name, "hugetlb") == 0) {
			fclose(fp);
			*hier_id = hier;
			*nr_cgrps = num;
			return 0;
		}
	}

	fclose(fp);
	return -1;
}

/*
 * Wait for async css teardown before unmounting a temporary v1 hierarchy.
 * cgroup_kill_sb() only destroys the v1 root (and rebinds hugetlb back to
 * cgroup v2) if root->cgrp.self.children is empty at umount time. Waiting for
 * /proc/cgroups num_cgroups (root->nr_cgrps, decremented in css_free_rwork_fn)
 * to drop to 1 guarantees all child cgroups are gone before umount().
 */
static void wait_v1_cgrps_drained(void)
{
	int hier = -1, nr = -1;

	for (int i = 0; i < CGROUP_WAIT_MS; i++) {
		if (read_hugetlb_cgroup_info(&hier, &nr) != 0 || nr <= 1)
			return;
		usleep(1000);
	}

	ksft_print_msg("timed out waiting for v1 cgroups to drain (num_cgroups=%d); "
		       "hugetlb v1 hierarchy may outlive the test\n", nr);
}

/*
 * Wait for async cgroup_destroy_root() -> rebind_subsystems(&cgrp_dfl_root)
 * after unmounting a temporary v1 hierarchy so an immediate subsequent v2 run
 * sees hugetlb back on hierarchy 0 (the default v2 hierarchy).
 */
static void wait_v1_rebound_to_v2(void)
{
	int hier = -1, nr = -1;

	for (int i = 0; i < CGROUP_WAIT_MS; i++) {
		if (read_hugetlb_cgroup_info(&hier, &nr) != 0 || hier == 0)
			return;
		usleep(1000);
	}

	ksft_print_msg("timed out waiting for hugetlb to rebind to cgroup v2 (hierarchy=%d)\n",
		       hier);
}

static int find_v1_hugetlb_mount(char *out, size_t outlen)
{
	struct mntent *ent;
	FILE *fp;

	fp = setmntent("/proc/self/mounts", "r");
	if (!fp)
		return -errno;

	while ((ent = getmntent(fp)) != NULL) {
		if (strcmp(ent->mnt_type, "cgroup") != 0 ||
		    !hasmntopt(ent, "hugetlb"))
			continue;
		if (strlen(ent->mnt_dir) >= outlen) {
			endmntent(fp);
			return -ENAMETOOLONG;
		}
		snprintf(out, outlen, "%s", ent->mnt_dir);
		endmntent(fp);
		return 0;
	}

	endmntent(fp);
	return -ENOENT;
}

static bool v2_hugetlb_in_subtree(void)
{
	char v2_root[ROOT_MAX];

	if (cg_find_unified_root(v2_root, sizeof(v2_root), NULL))
		return false;
	return cg_read_strstr(v2_root, "cgroup.subtree_control",
			      "hugetlb") == 0;
}

static int cg_read_hugetlb(const char *cg_dir, const char *size_label,
			   const char *field, unsigned long *val)
{
	char ctrl[96];
	s64 v;

	snprintf(ctrl, sizeof(ctrl), "hugetlb.%s.%s", size_label, field);
	v = cg_read_s64(cg_dir, ctrl);
	if (v < 0)
		return -1;
	*val = (unsigned long)v;
	return 0;
}

static int cg_write_hugetlb(const char *cg_dir, const char *size_label,
			    const char *field, unsigned long val)
{
	char ctrl[96];

	snprintf(ctrl, sizeof(ctrl), "hugetlb.%s.%s", size_label, field);
	return cg_write_numeric(cg_dir, ctrl, (s64)val);
}

static int cg_copy_cpuset_file(const char *parent_dir, const char *child_dir,
			       const char *fname)
{
	char buf[256];
	int ret;

	ret = cg_read(child_dir, fname, buf, sizeof(buf));
	if (ret == -ENOENT)
		return 0;
	if (ret)
		return ret;
	if (buf[0] != '\0' && buf[0] != '\n')
		return 0;

	/*
	 * On pre-existing cgroup v1 hierarchies co-mounted with cpuset, copy
	 * parent cpus/mems instead of hardcoding node 0 so multi-node huge
	 * page pools remain accessible.
	 */
	ret = cg_read(parent_dir, fname, buf, sizeof(buf));
	if (ret)
		return ret;
	return cg_write(child_dir, fname, buf);
}

static int cg_remove_sub(char *path)
{
	sigset_t old;
	int ret = 0;

	block_term_signals(&old);
	if (path[0] != '\0') {
		if (cg_destroy(path))
			ret = -errno;
		path[0] = '\0';
	}
	sigprocmask(SIG_SETMASK, &old, NULL);
	return ret;
}

static int cg_create_limited(const struct cg_ctx *ctx, int idx,
			     const char *size_label, unsigned long usage_lim,
			     unsigned long rsvd_lim, char *out, size_t outlen)
{
	char path[SUB_MAX];
	sigset_t old;
	int ret;

	ret = snprintf(path, sizeof(path), "%s/hugetlb_cg_%d_%d",
		       ctx->root, parent_pid, idx);
	if (ret < 0 || (size_t)ret >= sizeof(path) || (size_t)ret >= outlen)
		return -ENAMETOOLONG;

	block_term_signals(&old);
	if (cg_create(path) && errno != EEXIST) {
		ret = -errno;
		sigprocmask(SIG_SETMASK, &old, NULL);
		return ret;
	}
	memcpy(out, path, (size_t)ret + 1);
	sigprocmask(SIG_SETMASK, &old, NULL);

	if (!ctx->is_v2) {
		ret = cg_copy_cpuset_file(ctx->root, out, "cpuset.cpus");
		if (ret)
			goto err;
		ret = cg_copy_cpuset_file(ctx->root, out, "cpuset.mems");
		if (ret)
			goto err;
	}

	ret = cg_write_hugetlb(out, size_label, ctx->files->limit, usage_lim);
	if (ret)
		goto err;
	ret = cg_write_hugetlb(out, size_label, ctx->files->rsvd_limit,
			       rsvd_lim);
	if (ret)
		goto err;

	return 0;

err:
	cg_remove_sub(out);
	return ret;
}

static void cg_teardown(struct cg_ctx *ctx)
{
	bool wait_rebind = false;
	sigset_t old;

	if (!ctx->active && !ctx->created_dir)
		return;

	cg_remove_sub(active_sub2);
	cg_remove_sub(active_sub1);

	if (ctx->added_subtree_ctrl) {
		block_term_signals(&old);
		cg_write(ctx->root, "cgroup.subtree_control", "-hugetlb");
		ctx->added_subtree_ctrl = false;
		sigprocmask(SIG_SETMASK, &old, NULL);
	}

	if (ctx->mounted) {
		bool detached = false;

		if (!ctx->is_v2)
			wait_v1_cgrps_drained();

		/*
		 * Prefer plain umount() so the superblock is released right
		 * away and, for v1, we can wait for cgroup_destroy_root() to
		 * rebind hugetlb back to cgroup v2 before returning.
		 *
		 * Fall back to MNT_DETACH only if plain umount() fails (e.g.
		 * EBUSY during signal cleanup because hugepage_settings.c's
		 * signal handler called exit() while cg_read()/cg_write()
		 * still held an open control-file fd). On the detach path,
		 * cgroup_kill_sb() will not run until this process exits and
		 * closes that fd, so do not wait for rebind here.
		 */
		block_term_signals(&old);
		if (umount(ctx->root) != 0) {
			umount2(ctx->root, MNT_DETACH);
			detached = true;
		}
		ctx->mounted = false;
		if (ctx->created_dir) {
			rmdir(ctx->root);
			ctx->created_dir = false;
		}
		ctx->active = false;
		ctx->root[0] = '\0';
		sigprocmask(SIG_SETMASK, &old, NULL);

		wait_rebind = (!ctx->is_v2 && !detached);
	} else {
		block_term_signals(&old);
		if (ctx->created_dir) {
			rmdir(ctx->root);
			ctx->created_dir = false;
		}
		ctx->active = false;
		ctx->root[0] = '\0';
		sigprocmask(SIG_SETMASK, &old, NULL);
	}

	if (wait_rebind)
		wait_v1_rebound_to_v2();
}

/*
 * Set up cgroup v2 or v1 for the hugetlb controller.
 * Returns 0 on success, or negative errno when unavailable (caller skips).
 */
static int cg_setup(struct cg_ctx *ctx, bool use_v2, char *reason, size_t rlen)
{
	sigset_t old;
	int ret = 0;

	memset(ctx, 0, sizeof(*ctx));
	ctx->is_v2 = use_v2;
	ctx->files = use_v2 ? &v2_files : &v1_files;

	if (use_v2) {
		if (cg_find_unified_root(ctx->root, sizeof(ctx->root), NULL)) {
			block_term_signals(&old);
			snprintf(ctx->root, sizeof(ctx->root),
				 "/tmp/hugetlb-cg2-XXXXXX");
			if (!mkdtemp(ctx->root)) {
				ret = -errno;
				ctx->root[0] = '\0';
				sigprocmask(SIG_SETMASK, &old, NULL);
				snprintf(reason, rlen, "mkdtemp failed: %s",
					 strerror(-ret));
				return ret;
			}
			if (mount("none", ctx->root, "cgroup2", 0, NULL)) {
				ret = -errno;
				rmdir(ctx->root);
				ctx->root[0] = '\0';
				sigprocmask(SIG_SETMASK, &old, NULL);
				snprintf(reason, rlen,
					 "mount cgroup2 failed: %s",
					 strerror(-ret));
				return ret;
			}
			ctx->created_dir = true;
			ctx->mounted = true;
			ctx->active = true;
			sigprocmask(SIG_SETMASK, &old, NULL);
		} else {
			ctx->active = true;
		}

		if (cg_read_strstr(ctx->root, "cgroup.controllers",
				   "hugetlb")) {
			snprintf(reason, rlen,
				 "hugetlb controller not available in cgroup v2");
			cg_teardown(ctx);
			return -ENOENT;
		}
		if (cg_read_strstr(ctx->root, "cgroup.subtree_control",
				   "hugetlb")) {
			block_term_signals(&old);
			ret = cg_write(ctx->root, "cgroup.subtree_control",
				       "+hugetlb");
			if (!ret)
				ctx->added_subtree_ctrl = true;
			sigprocmask(SIG_SETMASK, &old, NULL);
			if (ret) {
				snprintf(reason, rlen,
					 "enabling +hugetlb failed: %s",
					 strerror(-ret));
				cg_teardown(ctx);
				return ret;
			}
		}
		return 0;
	}

	/* cgroup v1: reuse an existing mount, else mount if unused on v2. */
	if (find_v1_hugetlb_mount(ctx->root, sizeof(ctx->root)) == 0) {
		ctx->active = true;
		return 0;
	}
	if (v2_hugetlb_in_subtree()) {
		snprintf(reason, rlen,
			 "hugetlb controller is in use on cgroup v2");
		return -EBUSY;
	}

	block_term_signals(&old);
	snprintf(ctx->root, sizeof(ctx->root), "/tmp/hugetlb-cg1-XXXXXX");
	if (!mkdtemp(ctx->root)) {
		ret = -errno;
		ctx->root[0] = '\0';
		sigprocmask(SIG_SETMASK, &old, NULL);
		snprintf(reason, rlen, "mkdtemp failed: %s", strerror(-ret));
		return ret;
	}
	ctx->created_dir = true;
	sigprocmask(SIG_SETMASK, &old, NULL);

	/*
	 * Retry EBUSY briefly: after v2 disables -hugetlb, rebind_subsystems()
	 * returns EBUSY until async css teardown finishes (~10-15 ms).
	 */
	for (int i = 0; i < CGROUP_WAIT_MS; i++) {
		block_term_signals(&old);
		if (mount("none", ctx->root, "cgroup", 0, "hugetlb") == 0) {
			ctx->mounted = true;
			ctx->active = true;
			sigprocmask(SIG_SETMASK, &old, NULL);
			return 0;
		}
		ret = -errno;
		sigprocmask(SIG_SETMASK, &old, NULL);
		if (ret != -EBUSY)
			break;
		usleep(1000);
	}

	block_term_signals(&old);
	rmdir(ctx->root);
	ctx->created_dir = false;
	ctx->root[0] = '\0';
	sigprocmask(SIG_SETMASK, &old, NULL);
	snprintf(reason, rlen, "mount cgroup v1 hugetlb failed: %s",
		 strerror(-ret));
	return ret;
}

static void unmount_hugetlbfs(void)
{
	sigset_t old;

	block_term_signals(&old);
	if (active_mnt_mounted) {
		umount(active_mnt);
		active_mnt_mounted = false;
	}
	if (active_mnt[0] != '\0') {
		rmdir(active_mnt);
		active_mnt[0] = '\0';
	}
	sigprocmask(SIG_SETMASK, &old, NULL);
}

static int mount_hugetlbfs(unsigned long hsize)
{
	char opts[64];
	sigset_t old;

	unmount_hugetlbfs();
	snprintf(opts, sizeof(opts), "pagesize=%lu", hsize);

	block_term_signals(&old);
	snprintf(active_mnt, sizeof(active_mnt), "/tmp/hugetlb-mnt-XXXXXX");
	if (!mkdtemp(active_mnt)) {
		int err = -errno;

		active_mnt[0] = '\0';
		sigprocmask(SIG_SETMASK, &old, NULL);
		return err;
	}
	if (mount("none", active_mnt, "hugetlbfs", 0, opts)) {
		int err = -errno;

		rmdir(active_mnt);
		active_mnt[0] = '\0';
		sigprocmask(SIG_SETMASK, &old, NULL);
		return err;
	}
	active_mnt_mounted = true;
	sigprocmask(SIG_SETMASK, &old, NULL);
	return 0;
}

static void reap_active_child(pid_t *pidp, int *fdp)
{
	if (*fdp >= 0) {
		close(*fdp);
		*fdp = -1;
	}
	if (*pidp > 0) {
		while (waitpid(*pidp, NULL, 0) < 0 && errno == EINTR)
			;
		*pidp = 0;
	}
}

/*
 * Registered AFTER hugetlb_save_settings() so LIFO atexit() order tears down
 * workers, hugetlbfs mounts, and cgroups before restoring nr_hugepages.
 */
static void cleanup_all(void)
{
	if (getpid() != parent_pid)
		return;
	/* Reap child2 before child1 in reverse spawn order. */
	reap_active_child(&active_pid2, &active_fd2);
	reap_active_child(&active_pid1, &active_fd1);
	unmount_hugetlbfs();
	cg_teardown(&active_cg);
}

static unsigned long hugetlb_avail_pages(unsigned long hsize)
{
	unsigned long free_pg = hugetlb_free_pages(hsize);
	unsigned long resv_pg = hugetlb_nr_resv_pages(hsize);

	return free_pg > resv_pg ? free_pg - resv_pg : 0;
}

static bool ensure_pool(unsigned long hsize, char *reason, size_t rlen)
{
	unsigned long orig_total, avail;

	if (hsize == 0 || hsize > (unsigned long)LONG_MAX / POOL_PAGES) {
		snprintf(reason, rlen, "unsupported huge page size %lu", hsize);
		return false;
	}

	avail = hugetlb_avail_pages(hsize);
	if (avail >= POOL_PAGES)
		return true;

	/*
	 * Do not dynamically grow gigantic (>= 1GB) pools at runtime:
	 * allocating contiguous gigantic pages is slow and pins GBs of RAM.
	 * Use gigantic pages only when already pre-allocated.
	 */
	if (hsize >= GIGANTIC_SIZE) {
		snprintf(reason, rlen,
			 "need %d pre-allocated free pages, only %lu available",
			 POOL_PAGES, avail);
		return false;
	}

	orig_total = hugetlb_nr_pages(hsize);
	hugetlb_set_nr_pages(hsize, orig_total + (POOL_PAGES - avail));

	avail = hugetlb_avail_pages(hsize);
	if (avail < POOL_PAGES) {
		hugetlb_set_nr_pages(hsize, orig_total);
		snprintf(reason, rlen,
			 "need %d free pages, only %lu available",
			 POOL_PAGES, avail);
		return false;
	}
	return true;
}

static void write_status(int fd, enum child_stage stage, int err)
{
	struct child_status st = { .stage = stage, .err = err };

	while (write(fd, &st, sizeof(st)) < 0 && errno == EINTR)
		;
}

static void touch_page(char *p)
{
	*p = 1;
	asm volatile("" : : "r"(p) : "memory");
}

static void run_worker_child(const struct worker_spec *spec,
			     int c2p_w, int p2c_r)
{
	unsigned long size = spec->nr_pages * spec->hsize;
	unsigned int shift = (unsigned int)__builtin_ctzl(spec->hsize);
	void *addr = MAP_FAILED;
	int fd = -1, shmid = -1;
	sigset_t none;
	char dummy;
	int ret;

	/* Close any inherited sibling pipe write-ends from parent. */
	if (active_fd1 >= 0)
		close(active_fd1);
	if (active_fd2 >= 0)
		close(active_fd2);

	/*
	 * Ignore termination signals in child so Ctrl-C or parent teardown
	 * cannot kill the child between shmget() and shmctl(IPC_RMID); parent
	 * closes p2c_w to drive clean exit.
	 */
	signal(SIGINT, SIG_IGN);
	signal(SIGTERM, SIG_IGN);
	signal(SIGHUP, SIG_IGN);
	signal(SIGQUIT, SIG_IGN);
	signal(SIGBUS, SIG_DFL);
	sigemptyset(&none);
	sigprocmask(SIG_SETMASK, &none, NULL);

	ret = cg_enter_current(spec->cg_dir);
	if (ret) {
		write_status(c2p_w, STAGE_ENTER_FAIL, -ret);
		_exit(0);
	}

	switch (spec->method) {
	case METHOD_HUGETLBFS: {
		int flags = (spec->priv ? MAP_PRIVATE : MAP_SHARED) |
			    (spec->populate ? MAP_POPULATE : 0) |
			    (spec->noreserve ? MAP_NORESERVE : 0);

		fd = open(spec->file_path, O_CREAT | O_RDWR, 0600);
		if (fd < 0) {
			write_status(c2p_w, STAGE_OPEN_FAIL, errno);
			_exit(0);
		}
		addr = mmap(NULL, size, PROT_READ | PROT_WRITE, flags, fd, 0);
		if (addr == MAP_FAILED) {
			write_status(c2p_w, STAGE_MAP_FAIL, errno);
			_exit(0);
		}
		break;
	}
	case METHOD_MMAP_HUGETLB: {
		int flags = (spec->priv ? MAP_PRIVATE : MAP_SHARED) |
			    MAP_ANONYMOUS | MAP_HUGETLB |
			    (int)(shift << HUGETLB_FLAG_ENCODE_SHIFT) |
			    (spec->populate ? MAP_POPULATE : 0) |
			    (spec->noreserve ? MAP_NORESERVE : 0);

		addr = mmap(NULL, size, PROT_READ | PROT_WRITE, flags, -1, 0);
		if (addr == MAP_FAILED) {
			write_status(c2p_w, STAGE_MAP_FAIL, errno);
			_exit(0);
		}
		break;
	}
	case METHOD_SHM: {
		int flags = SHM_HUGETLB |
			    (int)(shift << HUGETLB_FLAG_ENCODE_SHIFT) |
			    IPC_CREAT | 0600;
		int shmat_err;

		shmid = shmget(IPC_PRIVATE, size, flags);
		if (shmid < 0) {
			write_status(c2p_w, STAGE_MAP_FAIL, errno);
			_exit(0);
		}
		addr = shmat(shmid, NULL, 0);
		shmat_err = errno;
		/* Destroy automatically once detached or killed by SIGBUS. */
		shmctl(shmid, IPC_RMID, NULL);
		if (addr == (void *)-1) {
			write_status(c2p_w, STAGE_SHMAT_FAIL, shmat_err);
			_exit(0);
		}
		break;
	}
	}

	if (spec->do_write) {
		for (unsigned long i = 0; i < spec->nr_pages; i++)
			touch_page((char *)addr + i * spec->hsize);
	}

	write_status(c2p_w, STAGE_OK, 0);

	/* Hold mapping until parent closes p2c_w (EOF). */
	while (read(p2c_r, &dummy, 1) < 0 && errno == EINTR)
		;

	if (spec->method == METHOD_SHM)
		shmdt(addr);
	else
		munmap(addr, size);
	if (fd >= 0)
		close(fd);
	_exit(0);
}

static void clear_active_slot(pid_t pid, int fd)
{
	if (active_pid1 == pid) {
		active_pid1 = 0;
		if (active_fd1 == fd)
			active_fd1 = -1;
	} else if (active_pid2 == pid) {
		active_pid2 = 0;
		if (active_fd2 == fd)
			active_fd2 = -1;
	}
}

static int worker_spawn(struct worker_proc *wp, const struct worker_spec *spec,
			struct child_status *st, bool *got_status)
{
	int c2p[2], p2c[2];
	sigset_t old;
	ssize_t n;

	memset(wp, 0, sizeof(*wp));
	wp->p2c_w = -1;
	*got_status = false;

	if (pipe(c2p) < 0)
		return -errno;
	if (pipe(p2c) < 0) {
		int err = -errno;

		close(c2p[0]);
		close(c2p[1]);
		return err;
	}

	fflush(stdout);
	fflush(stderr);

	/* Block termination signals across fork + active slot registration. */
	block_term_signals(&old);
	wp->pid = fork();
	if (wp->pid < 0) {
		int err = -errno;

		sigprocmask(SIG_SETMASK, &old, NULL);
		close(c2p[0]);
		close(c2p[1]);
		close(p2c[0]);
		close(p2c[1]);
		return err;
	}
	if (wp->pid == 0) {
		close(c2p[0]);
		close(p2c[1]);
		run_worker_child(spec, c2p[1], p2c[0]);
	}

	close(c2p[1]);
	close(p2c[0]);
	wp->p2c_w = p2c[1];
	if (active_pid1 == 0) {
		active_pid1 = wp->pid;
		active_fd1 = wp->p2c_w;
	} else {
		active_pid2 = wp->pid;
		active_fd2 = wp->p2c_w;
	}
	sigprocmask(SIG_SETMASK, &old, NULL);

	/* struct child_status is tiny (< PIPE_BUF), so read() is atomic. */
	do {
		n = read(c2p[0], st, sizeof(*st));
	} while (n < 0 && errno == EINTR);
	close(c2p[0]);
	if (n == (ssize_t)sizeof(*st)) {
		*got_status = true;
		return 0;
	}

	/* EOF before status: child died (e.g. SIGBUS). Reap immediately. */
	block_term_signals(&old);
	clear_active_slot(wp->pid, wp->p2c_w);
	close(wp->p2c_w);
	wp->p2c_w = -1;
	while (waitpid(wp->pid, &wp->wait_status, 0) < 0 && errno == EINTR)
		;
	wp->exited = true;
	sigprocmask(SIG_SETMASK, &old, NULL);
	return 0;
}

static void worker_finish(struct worker_proc *wp)
{
	sigset_t old;

	block_term_signals(&old);
	clear_active_slot(wp->pid, wp->p2c_w);
	if (wp->p2c_w >= 0) {
		close(wp->p2c_w);
		wp->p2c_w = -1;
	}
	if (!wp->exited && wp->pid > 0) {
		while (waitpid(wp->pid, &wp->wait_status, 0) < 0 &&
		       errno == EINTR)
			;
		wp->exited = true;
	}
	sigprocmask(SIG_SETMASK, &old, NULL);
}

/*
 * Contract (hugetlb.rst): fault usage charges on fault or MAP_POPULATE;
 * rsvd charges on reservation (unless MAP_NORESERVE) and on no-reserve faults.
 */
static void expected_charges(unsigned long size, bool populate, bool noreserve,
			     bool do_write, unsigned long *exp_u,
			     unsigned long *exp_r)
{
	*exp_u = (populate || do_write) ? size : 0;
	*exp_r = (!noreserve || populate || do_write) ? size : 0;
}

static bool verify_zero(const struct cg_ctx *ctx, const char *cg_dir,
			const char *size_label, const char *desc)
{
	unsigned long usage = ULONG_MAX, rsvd = ULONG_MAX;

	if (cg_read_hugetlb(cg_dir, size_label, ctx->files->usage, &usage) ||
	    cg_read_hugetlb(cg_dir, size_label, ctx->files->rsvd_usage,
			    &rsvd)) {
		ksft_print_msg("%s: failed to read final counters\n", desc);
		return false;
	}
	/* Contract (hugetlb.rst): unreserving/freeing uncharges to 0. */
	if (usage != 0 || rsvd != 0) {
		ksft_print_msg("%s: non-zero after cleanup (usage=%lu rsvd=%lu)\n",
			       desc, usage, rsvd);
		return false;
	}
	return true;
}

static void format_desc(char *buf, size_t len, const struct cg_ctx *ctx,
			const struct size_info *si, const char *scenario,
			enum alloc_method method, bool priv, bool populate,
			bool noreserve)
{
	snprintf(buf, len, "%s %s %s %s %s %s %s",
		 ctx->is_v2 ? "v2" : "v1", si->label, scenario,
		 method_name(method), priv ? "priv" : "shared",
		 populate ? "pop" : "nopop", noreserve ? "noresv" : "resv");
}

static void run_single_case(const struct cg_ctx *ctx,
			    const struct size_info *si, enum single_kind kind,
			    enum alloc_method method, bool priv, bool populate,
			    bool noreserve)
{
	static const char * const kname[] = {
		"reserve", "write", "exceed_rsvd", "exceed_fault"
	};
	const unsigned long nr = 2, size = nr * si->hsize;
	unsigned long usage_lim = POOL_PAGES * si->hsize;
	unsigned long rsvd_lim = POOL_PAGES * si->hsize;
	unsigned long exp_u = 0, exp_r = 0;
	char desc[128], fpath[PATH_MAX];
	struct worker_spec spec = {
		.file_path = fpath,
		.hsize = si->hsize,
		.nr_pages = nr,
		.method = method,
		.priv = priv,
		.populate = populate,
		.noreserve = noreserve,
		.do_write = (kind == CASE_WRITE || kind == CASE_EXCEED_FAULT),
	};
	struct worker_proc wp = { .p2c_w = -1 };
	struct child_status st = { 0 };
	bool got_status = false, pass = false;

	if (kind == CASE_WRITE) {
		usage_lim = size;
		rsvd_lim = size;
	} else if (kind == CASE_EXCEED_FAULT) {
		usage_lim = si->hsize;
	} else if (kind == CASE_EXCEED_RSVD) {
		rsvd_lim = si->hsize;
	}

	format_desc(desc, sizeof(desc), ctx, si, kname[kind],
		    method, priv, populate, noreserve);

	if (cg_create_limited(ctx, 1, si->label, usage_lim, rsvd_lim,
			      active_sub1, sizeof(active_sub1))) {
		ksft_test_result_fail("%s (setup_cgroup failed)\n", desc);
		return;
	}

	snprintf(fpath, sizeof(fpath), "%s/single", active_mnt);
	unlink(fpath);
	spec.cg_dir = active_sub1;

	if (worker_spawn(&wp, &spec, &st, &got_status)) {
		ksft_print_msg("%s: worker_spawn failed\n", desc);
		goto cleanup;
	}

	if (kind == CASE_EXCEED_RSVD) {
		/* Contract (hugetlb.rst): rsvd limit returns ENOMEM, no SIGBUS. */
		if (!got_status || st.stage != STAGE_MAP_FAIL ||
		    st.err != ENOMEM) {
			ksft_print_msg("%s: expected ENOMEM, got=%d stage=%d err=%d st=0x%x\n",
				       desc, got_status, st.stage, st.err,
				       wp.wait_status);
			goto cleanup;
		}
	} else if (kind == CASE_EXCEED_FAULT) {
		/* Contract (hugetlb.rst): fault limit delivers SIGBUS. */
		if (got_status || !WIFSIGNALED(wp.wait_status) ||
		    WTERMSIG(wp.wait_status) != SIGBUS) {
			ksft_print_msg("%s: expected SIGBUS, got=%d stage=%d err=%d st=0x%x\n",
				       desc, got_status, st.stage, st.err,
				       wp.wait_status);
			goto cleanup;
		}
	} else {
		unsigned long usage = 0, rsvd = 0;

		expected_charges(size, populate, noreserve, spec.do_write,
				 &exp_u, &exp_r);
		if (!got_status || st.stage != STAGE_OK) {
			ksft_print_msg("%s: worker failed got=%d stage=%d err=%d st=0x%x\n",
				       desc, got_status, st.stage, st.err,
				       wp.wait_status);
			goto cleanup;
		}
		if (cg_read_hugetlb(active_sub1, si->label, ctx->files->usage,
				    &usage) ||
		    cg_read_hugetlb(active_sub1, si->label,
				    ctx->files->rsvd_usage, &rsvd)) {
			ksft_print_msg("%s: failed to read counters\n", desc);
			goto cleanup;
		}
		if (usage != exp_u || rsvd != exp_r) {
			ksft_print_msg("%s: usage=%lu (exp %lu) rsvd=%lu (exp %lu)\n",
				       desc, usage, exp_u, rsvd, exp_r);
			goto cleanup;
		}
	}
	pass = true;

cleanup:
	worker_finish(&wp);
	if (pass && method == METHOD_HUGETLBFS && !priv &&
	    (kind == CASE_RESERVE || kind == CASE_WRITE)) {
		unsigned long usage = 0, rsvd = 0;

		/*
		 * Contract (hugetlb.rst): shared hugetlbfs charges persist
		 * after the allocating task exits until the file is unlinked.
		 */
		if (cg_read_hugetlb(active_sub1, si->label, ctx->files->usage,
				    &usage) ||
		    cg_read_hugetlb(active_sub1, si->label,
				    ctx->files->rsvd_usage, &rsvd)) {
			ksft_print_msg("%s: failed to read post-exit counters\n",
				       desc);
			pass = false;
		} else if (usage != exp_u || rsvd != exp_r) {
			ksft_print_msg("%s: post-exit usage=%lu (exp %lu) rsvd=%lu (exp %lu)\n",
				       desc, usage, exp_u, rsvd, exp_r);
			pass = false;
		}
	}
	if (method == METHOD_HUGETLBFS)
		unlink(fpath);
	if (pass)
		pass = verify_zero(ctx, active_sub1, si->label, desc);
	if (cg_remove_sub(active_sub1) && pass) {
		ksft_print_msg("%s: rmdir cgroup failed\n", desc);
		pass = false;
	}
	if (pass)
		ksft_test_result_pass("%s\n", desc);
	else
		ksft_test_result_fail("%s\n", desc);
}

static void run_multi_case(const struct cg_ctx *ctx, const struct size_info *si,
			   enum alloc_method method, bool priv, bool populate,
			   bool noreserve, bool do_write)
{
	const unsigned long lim = POOL_PAGES * si->hsize;
	unsigned long exp_u1, exp_r1, exp_u2, exp_r2;
	unsigned long u1 = 0, r1 = 0, u1_after = 0, r1_after = 0;
	unsigned long u2 = 0, r2 = 0;
	char desc[128], fpath1[PATH_MAX], fpath2[PATH_MAX];
	struct worker_spec spec1 = {
		.file_path = fpath1,
		.hsize = si->hsize,
		.nr_pages = 1,
		.method = method,
		.priv = priv,
		.populate = populate,
		.noreserve = noreserve,
		.do_write = do_write,
	}, spec2;
	struct worker_proc wp1 = { .p2c_w = -1 }, wp2 = { .p2c_w = -1 };
	struct child_status st1 = { 0 }, st2 = { 0 };
	bool got1 = false, got2 = false, pass = false;
	int rm1, rm2;

	fpath1[0] = '\0';
	fpath2[0] = '\0';

	expected_charges(1 * si->hsize, populate, noreserve, do_write,
			 &exp_u1, &exp_r1);
	expected_charges(2 * si->hsize, populate, noreserve, do_write,
			 &exp_u2, &exp_r2);
	format_desc(desc, sizeof(desc), ctx, si,
		    do_write ? "multi_write" : "multi_reserve",
		    method, priv, populate, noreserve);

	if (cg_create_limited(ctx, 1, si->label, lim, lim,
			      active_sub1, sizeof(active_sub1)) ||
	    cg_create_limited(ctx, 2, si->label, lim, lim,
			      active_sub2, sizeof(active_sub2))) {
		ksft_print_msg("%s: setup_cgroup failed\n", desc);
		goto cleanup;
	}

	snprintf(fpath1, sizeof(fpath1), "%s/cg1", active_mnt);
	snprintf(fpath2, sizeof(fpath2), "%s/cg2", active_mnt);
	unlink(fpath1);
	unlink(fpath2);

	spec1.cg_dir = active_sub1;
	spec2 = spec1;
	spec2.cg_dir = active_sub2;
	spec2.file_path = fpath2;
	spec2.nr_pages = 2;

	if (worker_spawn(&wp1, &spec1, &st1, &got1) ||
	    !got1 || st1.stage != STAGE_OK ||
	    cg_read_hugetlb(active_sub1, si->label, ctx->files->usage, &u1) ||
	    cg_read_hugetlb(active_sub1, si->label, ctx->files->rsvd_usage,
			    &r1)) {
		ksft_print_msg("%s: worker1 failed (got=%d stage=%d err=%d)\n",
			       desc, got1, st1.stage, st1.err);
		goto cleanup;
	}

	if (worker_spawn(&wp2, &spec2, &st2, &got2) ||
	    !got2 || st2.stage != STAGE_OK ||
	    cg_read_hugetlb(active_sub1, si->label, ctx->files->usage,
			    &u1_after) ||
	    cg_read_hugetlb(active_sub1, si->label, ctx->files->rsvd_usage,
			    &r1_after) ||
	    cg_read_hugetlb(active_sub2, si->label, ctx->files->usage, &u2) ||
	    cg_read_hugetlb(active_sub2, si->label, ctx->files->rsvd_usage,
			    &r2)) {
		ksft_print_msg("%s: worker2 failed (got=%d stage=%d err=%d)\n",
			       desc, got2, st2.stage, st2.err);
		goto cleanup;
	}

	/* Contract: independent cgroups are charged separately. */
	if (u1 != exp_u1 || r1 != exp_r1 || u1_after != u1 || r1_after != r1 ||
	    u2 != exp_u2 || r2 != exp_r2) {
		ksft_print_msg("%s: cg1=(%lu->%lu rsvd %lu->%lu exp %lu/%lu)\n",
			       desc, u1, u1_after, r1, r1_after,
			       exp_u1, exp_r1);
		ksft_print_msg("%s: cg2=(%lu rsvd %lu exp %lu/%lu)\n",
			       desc, u2, r2, exp_u2, exp_r2);
		goto cleanup;
	}
	pass = true;

cleanup:
	worker_finish(&wp2);
	worker_finish(&wp1);
	if (method == METHOD_HUGETLBFS) {
		if (fpath2[0] != '\0')
			unlink(fpath2);
		if (fpath1[0] != '\0')
			unlink(fpath1);
	}
	if (pass)
		pass = verify_zero(ctx, active_sub1, si->label, desc) &&
		       verify_zero(ctx, active_sub2, si->label, desc);
	rm2 = cg_remove_sub(active_sub2);
	rm1 = cg_remove_sub(active_sub1);
	if ((rm2 || rm1) && pass) {
		ksft_print_msg("%s: rmdir cgroup failed\n", desc);
		pass = false;
	}
	if (pass)
		ksft_test_result_pass("%s\n", desc);
	else
		ksft_test_result_fail("%s\n", desc);
}

/*
 * Iterate the test matrix. When @ctx is NULL, only count tests so the TAP plan
 * always stays in sync with the loop.
 */
static unsigned int run_or_count_matrix(const struct cg_ctx *ctx,
					const struct size_info *si)
{
	unsigned int count = 0;

	for (int m = 0; m <= METHOD_SHM; m++) {
		enum alloc_method method = (enum alloc_method)m;

		for (int priv = 0; priv <= 1; priv++) {
			if (method == METHOD_MMAP_HUGETLB && !priv)
				continue;
			if (method == METHOD_SHM && priv)
				continue;

			for (int pop = 0; pop <= 1; pop++) {
				if (method == METHOD_SHM && pop)
					continue;

				for (int noresv = 0; noresv <= 1; noresv++) {
					if (method == METHOD_SHM && noresv)
						continue;

					count += 4 + (!noresv) +
						 (method != METHOD_SHM);
					if (!ctx)
						continue;

					run_single_case(ctx, si, CASE_RESERVE,
							method, priv, pop,
							noresv);
					run_single_case(ctx, si, CASE_WRITE,
							method, priv, pop,
							noresv);
					if (!noresv)
						run_single_case(ctx, si,
								CASE_EXCEED_RSVD,
								method, priv,
								pop, false);
					if (method != METHOD_SHM)
						run_single_case(ctx, si,
								CASE_EXCEED_FAULT,
								method, priv,
								pop, noresv);
					run_multi_case(ctx, si, method, priv,
						       pop, noresv, false);
					run_multi_case(ctx, si, method, priv,
						       pop, noresv, true);
				}
			}
		}
	}
	return count;
}

static void run_all_sizes(const struct cg_ctx *ctx,
			  const struct size_info *sizes, int nr_sizes,
			  unsigned int per_matrix)
{
	const char *vname = ctx->is_v2 ? "v2" : "v1";

	for (int i = 0; i < nr_sizes; i++) {
		int ret;

		if (!sizes[i].runnable) {
			ksft_test_result_skip("%s %s: %s\n", vname,
					      sizes[i].label,
					      sizes[i].skip_reason);
			continue;
		}
		ret = mount_hugetlbfs(sizes[i].hsize);
		if (ret) {
			for (unsigned int t = 0; t < per_matrix; t++)
				ksft_test_result_fail("%s %s mount hugetlbfs: %s\n",
						      vname, sizes[i].label,
						      strerror(-ret));
			continue;
		}
		run_or_count_matrix(ctx, &sizes[i]);
		unmount_hugetlbfs();
	}
}

static unsigned long parse_size_arg(const char *arg)
{
	unsigned long val;
	char *end;

	errno = 0;
	val = strtoul(arg, &end, 10);
	if (errno || end == arg || val == 0)
		return 0;

	if (*end == '\0')
		return val;
	if (!strcasecmp(end, "k") || !strcasecmp(end, "kb"))
		return val <= (ULONG_MAX >> 10) ? val << 10 : 0;
	if (!strcasecmp(end, "m") || !strcasecmp(end, "mb"))
		return val <= (ULONG_MAX >> 20) ? val << 20 : 0;
	if (!strcasecmp(end, "g") || !strcasecmp(end, "gb"))
		return val <= (ULONG_MAX >> 30) ? val << 30 : 0;
	return 0;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [-cgroup-v1] [-cgroup-v2] [-s <size>]\n"
		"  -cgroup-v1  Run cgroup v1 tests only\n"
		"  -cgroup-v2  Run cgroup v2 tests only\n"
		"  -s <size>   Test only the given huge page size (e.g. 2M, 1G)\n",
		prog);
}

int main(int argc, char **argv)
{
	bool req_v1 = false, req_v2 = false;
	bool v2_ready = false, v1_ready = false, v1_after_v2 = false;
	char v1_skip[128] = "", v2_skip[128] = "";
	unsigned long req_hsize = 0, max_hsize = 0;
	unsigned long detected[MAX_HUGEPAGE_SIZES];
	struct size_info sizes[MAX_HUGEPAGE_SIZES];
	int nr_sizes, nr_runnable = 0;
	unsigned int per_matrix, per_ver, plan = 0;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-cgroup-v1") == 0) {
			req_v1 = true;
			continue;
		}
		if (strcmp(argv[i], "-cgroup-v2") == 0) {
			req_v2 = true;
			continue;
		}
		if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
			req_hsize = parse_size_arg(argv[++i]);
			if (!req_hsize) {
				fprintf(stderr, "Invalid size: %s\n", argv[i]);
				return EXIT_FAILURE;
			}
			continue;
		}
		if (strcmp(argv[i], "-h") == 0 ||
		    strcmp(argv[i], "--help") == 0) {
			usage(argv[0]);
			return EXIT_SUCCESS;
		}
		usage(argv[0]);
		return EXIT_FAILURE;
	}

	if (!req_v1 && !req_v2) {
		req_v2 = true;
		req_v1 = true;
	}

	ksft_print_header();

	if (geteuid() != 0)
		ksft_exit_skip("This test must be run as root\n");

	parent_pid = getpid();
	signal(SIGPIPE, SIG_IGN);

	/*
	 * Register hugetlb_save_settings() before cleanup_all() so LIFO
	 * atexit() tears down mounts and cgroups before restoring pools.
	 */
	hugetlb_save_settings();
	atexit(cleanup_all);

	nr_sizes = detect_hugetlb_page_sizes(detected, ARRAY_SIZE(detected));
	if (nr_sizes <= 0)
		ksft_exit_skip("No HugeTLB page sizes supported\n");

	if (req_hsize) {
		bool found = false;

		for (int i = 0; i < nr_sizes; i++) {
			if (detected[i] == req_hsize) {
				found = true;
				break;
			}
		}
		if (!found)
			ksft_exit_skip("Requested huge page size %lu not supported\n",
				       req_hsize);
		detected[0] = req_hsize;
		nr_sizes = 1;
	}

	for (int i = 0; i < nr_sizes; i++) {
		memset(&sizes[i], 0, sizeof(sizes[i]));
		sizes[i].hsize = detected[i];
		format_hsize_label(sizes[i].label, sizeof(sizes[i].label),
				   sizes[i].hsize);
		sizes[i].runnable = ensure_pool(sizes[i].hsize,
						sizes[i].skip_reason,
						sizeof(sizes[i].skip_reason));
		if (sizes[i].runnable) {
			nr_runnable++;
			if (sizes[i].hsize > max_hsize)
				max_hsize = sizes[i].hsize;
		}
	}

	if (nr_runnable == 0) {
		if (nr_sizes == 1)
			ksft_exit_skip("%s: %s\n", sizes[0].label,
				       sizes[0].skip_reason);
		for (int i = 0; i < nr_sizes; i++)
			ksft_print_msg("%s: %s\n", sizes[i].label,
				       sizes[i].skip_reason);
		ksft_exit_skip("No huge page size has %d free pages\n",
			       POOL_PAGES);
	}

	per_matrix = run_or_count_matrix(NULL, NULL);
	per_ver = nr_runnable * per_matrix + (nr_sizes - nr_runnable);

	if (req_v2)
		v2_ready = (cg_setup(&active_cg, true, v2_skip,
				     sizeof(v2_skip)) == 0);
	if (req_v1) {
		if (!v2_ready) {
			v1_ready = (cg_setup(&active_cg, false, v1_skip,
					     sizeof(v1_skip)) == 0);
		} else if (!active_cg.added_subtree_ctrl) {
			snprintf(v1_skip, sizeof(v1_skip),
				 "hugetlb controller is in use on cgroup v2");
		} else {
			v1_after_v2 = true;
		}
	}

	if (!v2_ready && !v1_ready && !v1_after_v2)
		ksft_exit_skip("hugetlb cgroup controller unavailable (v2: %s; v1: %s)\n",
			       v2_skip[0] ? v2_skip : "not requested",
			       v1_skip[0] ? v1_skip : "not requested");

	shm_limits_prepare(POOL_PAGES * max_hsize);

	if (req_v2)
		plan += v2_ready ? per_ver : 1;
	if (req_v1)
		plan += (v1_ready || v1_after_v2) ? per_ver : 1;

	ksft_set_plan(plan);

	if (req_v2) {
		if (!v2_ready) {
			ksft_test_result_skip("v2: %s\n", v2_skip);
		} else {
			run_all_sizes(&active_cg, sizes, nr_sizes, per_matrix);
			cg_teardown(&active_cg);
		}
	}

	if (req_v1) {
		if (v1_after_v2)
			v1_ready = (cg_setup(&active_cg, false, v1_skip,
					     sizeof(v1_skip)) == 0);
		if (!v1_ready) {
			for (unsigned int t = 0; t < (v1_after_v2 ? per_ver : 1);
			     t++)
				ksft_test_result_skip("v1: %s\n", v1_skip);
		} else {
			run_all_sizes(&active_cg, sizes, nr_sizes, per_matrix);
			cg_teardown(&active_cg);
		}
	}

	ksft_finished();
}

SHM_LIMITS_RESTORE()
