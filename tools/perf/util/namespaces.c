// SPDX-License-Identifier: GPL-2.0-only
/*
 *
 * Copyright (C) 2017 Hari Bathini, IBM Corporation
 */

#include "namespaces.h"
#include "event.h"
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <asm/bug.h>
#include <linux/kernel.h>
#include <linux/zalloc.h>

static const char *perf_ns__names[] = {
	[NET_NS_INDEX]		= "net",
	[UTS_NS_INDEX]		= "uts",
	[IPC_NS_INDEX]		= "ipc",
	[PID_NS_INDEX]		= "pid",
	[USER_NS_INDEX]		= "user",
	[MNT_NS_INDEX]		= "mnt",
	[CGROUP_NS_INDEX]	= "cgroup",
};

const char *perf_ns__name(unsigned int id)
{
	if (id >= ARRAY_SIZE(perf_ns__names))
		return "UNKNOWN";
	return perf_ns__names[id];
}

struct namespaces *namespaces__new(struct perf_record_namespaces *event)
{
	struct namespaces *namespaces;
	u64 link_info_size = ((event ? event->nr_namespaces : NR_NAMESPACES) *
			      sizeof(struct perf_ns_link_info));

	namespaces = zalloc(sizeof(struct namespaces) + link_info_size);
	if (!namespaces)
		return NULL;

	namespaces->end_time = -1;

	if (event)
		memcpy(namespaces->link_info, event->link_info, link_info_size);

	return namespaces;
}

void namespaces__free(struct namespaces *namespaces)
{
	free(namespaces);
}

static int nsinfo__get_nspid(pid_t *tgid, pid_t *nstgid, bool *in_pidns, const char *path)
{
	FILE *f = NULL;
	char *statln = NULL;
	size_t linesz = 0;
	char *nspid;
	bool got_tgid = false;

	f = fopen(path, "r");
	if (f == NULL)
		return -1;

	while (getline(&statln, &linesz, f) != -1) {
		/* Use tgid if CONFIG_PID_NS is not defined. */
		if (strstr(statln, "Tgid:") != NULL) {
			*tgid = (pid_t)strtol(strrchr(statln, '\t'), NULL, 10);
			*nstgid = *tgid;
			got_tgid = true;
		}

		if (strstr(statln, "NStgid:") != NULL) {
			nspid = strrchr(statln, '\t');
			*nstgid = (pid_t)strtol(nspid, NULL, 10);
			/*
			 * If innermost tgid is not the first, process is in a different
			 * PID namespace.
			 */
			*in_pidns = (statln + sizeof("NStgid:") - 1) != nspid;
			break;
		}
	}

	fclose(f);
	free(statln);
	return got_tgid ? 0 : -1;
}

int nsinfo__init(struct nsinfo *nsi)
{
	char oldns[PATH_MAX];
	char spath[PATH_MAX];
	char rpath[64];
	char *newns = NULL;
	struct stat old_stat;
	struct stat new_stat;
	int rv = -1;
	ssize_t ret;

	if (!nsi || RC_CHK_ACCESS(nsi)->exited)
		return -1;

	RC_CHK_ACCESS(nsi)->inited = true;

	/*
	 * Verify that the thread (pid, tid) still exists in /proc and its Tgid
	 * matches pid (guarding against PID/TID recycling), while resolving the
	 * innermost tgid if the process is in a different PID namespace.
	 */
	if (snprintf(spath, PATH_MAX, "/proc/%d/task/%d/status",
		     nsinfo__pid(nsi), nsinfo__tid(nsi)) >= PATH_MAX)
		goto out;

	rv = nsinfo__get_nspid(&RC_CHK_ACCESS(nsi)->tgid, &RC_CHK_ACCESS(nsi)->nstgid,
			       &RC_CHK_ACCESS(nsi)->in_pidns, spath);
	if (rv < 0 || RC_CHK_ACCESS(nsi)->tgid != nsinfo__pid(nsi)) {
		nsinfo__set_exited(nsi);
		rv = -1;
		goto out;
	}

	if (snprintf(oldns, PATH_MAX, "/proc/self/ns/mnt") >= PATH_MAX)
		return -1;

	if (asprintf(&newns, "/proc/%d/task/%d/ns/mnt",
		     nsinfo__pid(nsi), nsinfo__tid(nsi)) == -1)
		return -1;

	if (stat(oldns, &old_stat) < 0)
		goto out;

	if (stat(newns, &new_stat) < 0)
		goto out;

	/* Check if the mount namespaces differ, if so then indicate that we
	 * want to switch as part of looking up dso/map data.
	 */
	if (old_stat.st_ino != new_stat.st_ino) {
		RC_CHK_ACCESS(nsi)->need_setns = true;
		RC_CHK_ACCESS(nsi)->mntns_path = newns;
		RC_CHK_ACCESS(nsi)->mntns_ino = new_stat.st_ino;
		newns = NULL;
	}

	/* Check if the task is in a chroot directory. */
	scnprintf(rpath, sizeof(rpath), "/proc/%d/task/%d/root",
		  nsinfo__pid(nsi), nsinfo__tid(nsi));
	ret = readlink(rpath, spath, sizeof(spath) - 1);
	if (ret > 0) {
		spath[ret] = '\0';
		if (strcmp(spath, "/") && !strstr(spath, "(deleted)")) {
			RC_CHK_ACCESS(nsi)->chroot = strdup(spath);
			if (RC_CHK_ACCESS(nsi)->chroot)
				RC_CHK_ACCESS(nsi)->in_chroot = true;
		}
	}

out:
	free(newns);
	return rv;
}

static void nsinfo__ensure_init(struct nsinfo *nsi)
{
	if (nsi && !RC_CHK_ACCESS(nsi)->inited && !RC_CHK_ACCESS(nsi)->exited)
		nsinfo__init(nsi);
}

static struct nsinfo *nsinfo__alloc(void)
{
	struct nsinfo *res;
	RC_STRUCT(nsinfo) *nsi;

	nsi = calloc(1, sizeof(*nsi));
	if (ADD_RC_CHK(res, nsi))
		refcount_set(&nsi->refcnt, 1);

	return res;
}

struct nsinfo *nsinfo__new_thread(pid_t pid, pid_t tid)
{
	struct nsinfo *nsi;

	if (pid <= 0 || tid <= 0)
		return NULL;

	nsi = nsinfo__alloc();
	if (!nsi)
		return NULL;

	RC_CHK_ACCESS(nsi)->pid = pid;
	RC_CHK_ACCESS(nsi)->tid = tid;
	RC_CHK_ACCESS(nsi)->tgid = pid;
	RC_CHK_ACCESS(nsi)->nstgid = pid;
	return nsi;
}

struct nsinfo *nsinfo__new(pid_t pid)
{
	return nsinfo__new_thread(pid, pid);
}

static const char *nsinfo__mntns_path(const struct nsinfo *nsi)
{
	return RC_CHK_ACCESS(nsi)->mntns_path;
}

static const char *nsinfo__chroot(const struct nsinfo *nsi)
{
	return RC_CHK_ACCESS(nsi)->chroot;
}

struct nsinfo *nsinfo__copy(const struct nsinfo *nsi)
{
	struct nsinfo *nnsi;

	if (nsi == NULL)
		return NULL;

	nsinfo__ensure_init((struct nsinfo *)nsi);

	nnsi = nsinfo__alloc();
	if (!nnsi)
		return NULL;

	RC_CHK_ACCESS(nnsi)->pid = nsinfo__pid(nsi);
	RC_CHK_ACCESS(nnsi)->tid = nsinfo__tid(nsi);
	RC_CHK_ACCESS(nnsi)->tgid = nsinfo__tgid(nsi);
	RC_CHK_ACCESS(nnsi)->nstgid = nsinfo__nstgid(nsi);
	RC_CHK_ACCESS(nnsi)->mntns_ino = RC_CHK_ACCESS(nsi)->mntns_ino;
	RC_CHK_ACCESS(nnsi)->inited = RC_CHK_ACCESS(nsi)->inited;
	RC_CHK_ACCESS(nnsi)->exited = RC_CHK_ACCESS(nsi)->exited;
	RC_CHK_ACCESS(nnsi)->need_setns = RC_CHK_ACCESS(nsi)->need_setns;
	RC_CHK_ACCESS(nnsi)->in_chroot = RC_CHK_ACCESS(nsi)->in_chroot;
	RC_CHK_ACCESS(nnsi)->in_pidns = nsinfo__in_pidns(nsi);
	if (nsinfo__mntns_path(nsi)) {
		RC_CHK_ACCESS(nnsi)->mntns_path = strdup(nsinfo__mntns_path(nsi));
		if (!RC_CHK_ACCESS(nnsi)->mntns_path) {
			nsinfo__put(nnsi);
			return NULL;
		}
	}
	if (nsinfo__chroot(nsi)) {
		RC_CHK_ACCESS(nnsi)->chroot = strdup(nsinfo__chroot(nsi));
		if (!RC_CHK_ACCESS(nnsi)->chroot) {
			nsinfo__put(nnsi);
			return NULL;
		}
	}

	return nnsi;
}

static refcount_t *nsinfo__refcnt(struct nsinfo *nsi)
{
	return &RC_CHK_ACCESS(nsi)->refcnt;
}

static void nsinfo__delete(struct nsinfo *nsi)
{
	if (nsi) {
		WARN_ONCE(refcount_read(nsinfo__refcnt(nsi)) != 0, "nsinfo refcnt unbalanced\n");
		zfree(&RC_CHK_ACCESS(nsi)->mntns_path);
		zfree(&RC_CHK_ACCESS(nsi)->chroot);
		RC_CHK_FREE(nsi);
	}
}

struct nsinfo *nsinfo__get(struct nsinfo *nsi)
{
	struct nsinfo *result;

	if (RC_CHK_GET(result, nsi))
		refcount_inc(nsinfo__refcnt(nsi));

	return result;
}

void nsinfo__put(struct nsinfo *nsi)
{
	if (nsi && refcount_dec_and_test(nsinfo__refcnt(nsi)))
		nsinfo__delete(nsi);
	else
		RC_CHK_PUT(nsi);
}

bool nsinfo__need_setns(const struct nsinfo *nsi)
{
	if (!nsi)
		return false;

	nsinfo__ensure_init((struct nsinfo *)nsi);
	return !RC_CHK_ACCESS(nsi)->exited &&
	       (RC_CHK_ACCESS(nsi)->need_setns || RC_CHK_ACCESS(nsi)->in_chroot);
}

void nsinfo__clear_need_setns(struct nsinfo *nsi)
{
	if (!nsi)
		return;

	RC_CHK_ACCESS(nsi)->inited = true;
	RC_CHK_ACCESS(nsi)->need_setns = false;
	RC_CHK_ACCESS(nsi)->in_chroot = false;
	zfree(&RC_CHK_ACCESS(nsi)->mntns_path);
	zfree(&RC_CHK_ACCESS(nsi)->chroot);
}

void nsinfo__set_exited(struct nsinfo *nsi)
{
	if (!nsi)
		return;

	RC_CHK_ACCESS(nsi)->exited = true;
	nsinfo__clear_need_setns(nsi);
}

void nsinfo__reset_init(struct nsinfo *nsi)
{
	if (!nsi || RC_CHK_ACCESS(nsi)->exited)
		return;

	nsinfo__clear_need_setns(nsi);
	RC_CHK_ACCESS(nsi)->inited = false;
}

bool nsinfo__check_proc(struct nsinfo *nsi)
{
	char spath[64];
	pid_t tgid = 0, nstgid = 0;
	bool in_pidns = false;

	if (!nsi || RC_CHK_ACCESS(nsi)->exited)
		return false;

	scnprintf(spath, sizeof(spath), "/proc/%d/task/%d/status",
		  nsinfo__pid(nsi), nsinfo__tid(nsi));
	if (nsinfo__get_nspid(&tgid, &nstgid, &in_pidns, spath) < 0 ||
	    tgid != nsinfo__pid(nsi)) {
		nsinfo__set_exited(nsi);
		return false;
	}

	return true;
}

pid_t nsinfo__tgid(const struct nsinfo  *nsi)
{
	nsinfo__ensure_init((struct nsinfo *)nsi);
	return RC_CHK_ACCESS(nsi)->tgid;
}

pid_t nsinfo__nstgid(const struct nsinfo  *nsi)
{
	nsinfo__ensure_init((struct nsinfo *)nsi);
	return RC_CHK_ACCESS(nsi)->nstgid;
}

pid_t nsinfo__pid(const struct nsinfo  *nsi)
{
	return RC_CHK_ACCESS(nsi)->pid;
}

pid_t nsinfo__tid(const struct nsinfo  *nsi)
{
	return RC_CHK_ACCESS(nsi)->tid;
}

bool nsinfo__in_pidns(const struct nsinfo *nsi)
{
	nsinfo__ensure_init((struct nsinfo *)nsi);
	return RC_CHK_ACCESS(nsi)->in_pidns;
}

void nsinfo__set_in_pidns(struct nsinfo *nsi)
{
	RC_CHK_ACCESS(nsi)->in_pidns = true;
}

void nsinfo__mountns_enter(struct nsinfo *nsi,
				  struct nscookie *nc)
{
	char curpath[PATH_MAX];
	int oldns = -1;
	int newns = -1;
	int oldroot = -1;
	char *oldcwd = NULL;

	if (nc == NULL)
		return;

	nc->oldns = -1;
	nc->newns = -1;
	nc->oldroot = -1;
	nc->oldcwd = NULL;

	if (!nsi || !nsinfo__need_setns(nsi))
		return;

	if (!nsinfo__check_proc(nsi))
		return;

	if (!getcwd(curpath, sizeof(curpath)))
		return;

	oldcwd = strdup(curpath);
	if (!oldcwd)
		return;

	if (RC_CHK_ACCESS(nsi)->need_setns) {
		struct stat st;

		oldns = open("/proc/self/ns/mnt", O_RDONLY | O_CLOEXEC);
		if (oldns < 0)
			goto errout;

		newns = open(nsinfo__mntns_path(nsi), O_RDONLY | O_CLOEXEC);
		if (newns < 0)
			goto errout;

		if (fstat(newns, &st) < 0 ||
		    st.st_ino != RC_CHK_ACCESS(nsi)->mntns_ino) {
			nsinfo__set_exited(nsi);
			goto errout;
		}

		if (setns(newns, CLONE_NEWNS) < 0)
			goto errout;
	}

	if (RC_CHK_ACCESS(nsi)->in_chroot) {
		oldroot = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		if (oldroot < 0)
			goto errout_setns;

		if (chroot(nsinfo__chroot(nsi)) < 0)
			goto errout_setns;
	}

	nc->oldcwd = oldcwd;
	nc->oldns = oldns;
	nc->newns = newns;
	nc->oldroot = oldroot;
	return;

errout_setns:
	if (oldns > -1) {
		setns(oldns, CLONE_NEWNS);
		WARN_ON_ONCE(chdir(oldcwd));
	}
errout:
	free(oldcwd);
	if (oldroot > -1)
		close(oldroot);
	if (oldns > -1)
		close(oldns);
	if (newns > -1)
		close(newns);
}

void nsinfo__mountns_exit(struct nscookie *nc)
{
	if (nc == NULL || !nc->oldcwd)
		return;

	if (nc->oldroot > -1) {
		WARN_ON_ONCE(fchdir(nc->oldroot));
		WARN_ON_ONCE(chroot("."));
		close(nc->oldroot);
		nc->oldroot = -1;
	}

	if (nc->oldns > -1) {
		setns(nc->oldns, CLONE_NEWNS);
		close(nc->oldns);
		nc->oldns = -1;
	}

	if (nc->newns > -1) {
		close(nc->newns);
		nc->newns = -1;
	}

	if (nc->oldcwd) {
		WARN_ON_ONCE(chdir(nc->oldcwd));
		zfree(&nc->oldcwd);
	}
}

char *nsinfo__realpath(const char *path, struct nsinfo *nsi)
{
	char *rpath;
	struct nscookie nsc;

	nsinfo__mountns_enter(nsi, &nsc);
	rpath = realpath(path, NULL);
	nsinfo__mountns_exit(&nsc);

	return rpath;
}

int nsinfo__stat(const char *filename, struct stat *st, struct nsinfo *nsi)
{
	int ret;
	struct nscookie nsc;

	nsinfo__mountns_enter(nsi, &nsc);
	ret = stat(filename, st);
	nsinfo__mountns_exit(&nsc);

	return ret;
}

bool nsinfo__is_in_root_namespace(void)
{
	pid_t tgid = 0, nstgid = 0;
	bool in_pidns = false;

	nsinfo__get_nspid(&tgid, &nstgid, &in_pidns, "/proc/self/status");
	return !in_pidns;
}
