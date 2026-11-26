// SPDX-License-Identifier: GPL-2.0
/*
 * BPF monitor support: allows rv to control BPF monitors.
 *
 * Copyright (C) 2026 Red Hat Inc, Gabriele Monaco <gmonaco@redhat.com>
 */

#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <dirent.h>
#include <libgen.h>
#include <errno.h>
#include <bpf/libbpf.h>
#include <bpf/bpf.h>
#include <bpf/btf.h>

#include <bpf_monitor.h>
#include <utils.h>
#include <rv.h>

static char bpf_base_paths[][MAX_PATH] = {
	".",
	"/etc/rv",
	"/usr/local/share/rv",
	"/usr/share/rv",
	"", /* Marker */
};

/* Path used for development, searched first */
#define DEVEL_PATH 0

#define RV_LOCK_DIR "/run/rv"

/*
 * bpf_lock_acquire - take the ownership lock for a monitor
 *
 * The lock is held for the whole monitor lifetime and released by the kernel
 * when the process exits, including on crashes. The lock file is never
 * removed: unlinking it would allow two processes to lock different inodes.
 *
 * Returns the fd if the lock was acquired, -errno on error, -EAGAIN means busy.
 */
static int bpf_lock_acquire(const char *monitor_name)
{
	struct flock fl = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
	char path[MAX_PATH];
	int fd, ret;

	snprintf(path, MAX_PATH, "%s/%s.lock", RV_LOCK_DIR, monitor_name);

	if (mkdir(RV_LOCK_DIR, 0700) && errno != EEXIST)
		return -errno;

	fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0)
		return -errno;

	if (fcntl(fd, F_OFD_SETLK, &fl)) {
		ret = errno;
		close(fd);
		return -ret;
	}

	return fd;
}

/*
 * bpf_lock_is_held - check if a monitor is owned by a running process
 *
 * Use F_OFD_GETLK to query the lock without disturbing the owner.
 *
 * Returns 1 if the monitor is locked, 0 otherwise.
 */
static int bpf_lock_is_held(const char *monitor_name)
{
	struct flock fl = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
	char path[MAX_PATH];
	int fd, ret;

	snprintf(path, MAX_PATH, "%s/%s.lock", RV_LOCK_DIR, monitor_name);

	fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return 0;

	ret = fcntl(fd, F_OFD_GETLK, &fl);
	close(fd);

	return ret ? 0 : fl.l_type != F_UNLCK;
}

/*
 * bpf_read_desc - read monitors' description
 *
 * Return the provided string containing the monitor's description, NULL
 * otherwise.
 */
static char *bpf_read_desc(char *desc, struct bpf_object *obj, const char *monitor_name)
{
	struct bpf_map *map = bpf_object__find_map_by_name(obj, ".rodata.description");
	const char *desc_data;
	size_t desc_size;

	if (!map) {
		debug_msg("bpf: cannot find description for %s\n",
			  monitor_name);
		return NULL;
	}
	desc_data = bpf_map__initial_value(map, &desc_size);
	if (!desc_data || desc_size == 0) {
		debug_msg("bpf: empty description for %s\n", monitor_name);
		*desc = 0;
		return desc;
	}

	if (desc_size >= MAX_DESCRIPTION)
		desc_size = MAX_DESCRIPTION - 1;
	strncpy(desc, desc_data, desc_size);
	desc[desc_size] = '\0';

	return desc;
}

/*
 * bpf_fill_base_paths - fill the path for development builds
 *
 * RV searches for BPF monitors on absolute paths on the system as well
 * as in the same directory of the rv binary. This is useful when running
 * rv from the kernel tree. This function resolves the right location.
 */
static void bpf_fill_base_paths(void)
{
	char tmp_path[MAX_PATH], *dir;
	ssize_t len;

	len = readlink("/proc/self/exe", tmp_path, MAX_PATH);
	if (len > 0 && len != MAX_PATH) {
		tmp_path[len] = '\0';
		dir = dirname(tmp_path);
		snprintf(bpf_base_paths[DEVEL_PATH], MAX_PATH, "%s", dir);
	}
}

static void bpf_object_iterate_path(const char *base_path, const char *subdir,
				    void (*action)(const char *name, struct bpf_object *obj))
{
	char path[MAX_PATH];
	struct dirent *entry;
	DIR *dir;
	char *ext;

	snprintf(path, sizeof(path), "%s/%s", base_path, subdir);
	dir = opendir(path);
	if (!dir) {
		debug_msg("bpf: error opening directory: %s\n", path);
		return;
	}

	while ((entry = readdir(dir)) != NULL) {
		size_t size;
		struct bpf_object *obj;
		char name[MAX_DA_NAME_LEN], obj_path[MAX_PATH];

		if (entry->d_name[0] == '.')
			continue;

		ext = strrchr(entry->d_name, '.');
		if (!ext || strcmp(ext, ".o") != 0)
			continue;

		size = (size_t)(ext - entry->d_name);
		if (size >= MAX_DA_NAME_LEN) {
			err_msg("bpf: name too long, skipping %s/%s\n", path,
				entry->d_name);
			continue;
		}
		memcpy(name, entry->d_name, size);
		name[size] = '\0';

		size = snprintf(obj_path, sizeof(obj_path), "%s/%s", path,
				entry->d_name);
		obj = bpf_object__open_file(obj_path, NULL);
		if (!obj || size >= MAX_PATH) {
			err_msg("bpf: error opening object file %s: %s\n",
				obj_path, strerror(errno));
			continue;
		}

		action(name, obj);

		bpf_object__close(obj);
	}

	closedir(dir);
}

static void list_monitor_action(const char *name, struct bpf_object *obj)
{
	char desc[MAX_DESCRIPTION];

	if (!bpf_read_desc(desc, obj, name)) {
		err_msg("bpf: monitor %s does not have desc map, bug?\n", name);
		return;
	}

	printf("%-*s %s %s\n", MAX_DA_NAME_LEN, name,
	       desc, bpf_lock_is_held(name) ? "[ON]" : "[OFF]");
}

/*
 * list_monitors_from_path - list monitors from a specific base path
 */
static void list_monitors_from_path(const char *base_path)
{
	bpf_object_iterate_path(base_path, "bpf_monitors", list_monitor_action);
}

/*
 * bpf_list_monitors - list available BPF monitors from all sources
 *
 * @container: BPF monitors are not nested, skip listing.
 *
 * Returns 0 on success
 */
int bpf_list_monitors(char *container)
{
	if (container)
		return 0;
	bpf_fill_base_paths();
	for (int i = 0; bpf_base_paths[i][0]; i++)
		list_monitors_from_path(bpf_base_paths[i]);

	return 0;
}
