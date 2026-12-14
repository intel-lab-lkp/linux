// SPDX-License-Identifier: GPL-2.0
/*
 * Real-kernel syscall counterparts for HugeTLB reservation and allocation
 * accounting tests.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <mm/file_utils.h>
#include <mm/hugepage_settings.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/uio.h>
#include <unistd.h>

#include "hugetlb_accounting_kernel.h"

int read_hugetlb_sysfs(unsigned long hpage_size, const char *attr,
		       unsigned long *val)
{
	char path[128];

	snprintf(path, sizeof(path),
		 "/sys/kernel/mm/hugepages/hugepages-%lukB/%s",
		 hpage_size / 1024, attr);
	return read_num(path, val);
}

int write_hugetlb_sysfs(unsigned long hpage_size, const char *attr,
			unsigned long val)
{
	char path[128];

	snprintf(path, sizeof(path),
		 "/sys/kernel/mm/hugepages/hugepages-%lukB/%s",
		 hpage_size / 1024, attr);
	return write_num(path, val);
}

int kernel_init_system_state(struct kernel_system_state *ksys,
			     unsigned long hpage_size, long nr_hugepages)
{
	unsigned long surplus;
	int err;

	memset(ksys, 0, sizeof(*ksys));

	err = write_hugetlb_sysfs(hpage_size, "nr_overcommit_hugepages", 0);
	if (err)
		return err;

	hugetlb_set_nr_pages(hpage_size, nr_hugepages);

	if (read_hugetlb_sysfs(hpage_size, "surplus_hugepages", &surplus) ||
	    hugetlb_nr_pages(hpage_size) != (unsigned long)nr_hugepages ||
	    hugetlb_free_pages(hpage_size) != (unsigned long)nr_hugepages ||
	    hugetlb_nr_resv_pages(hpage_size) != 0 ||
	    surplus != 0)
		return -EBUSY;

	ksys->h = calloc(1, sizeof(*ksys->h));
	if (!ksys->h)
		return -ENOMEM;

	ksys->h->hpage_size = hpage_size;
	for (err = 0; err < MAX_PIN_PAGES; err++) {
		ksys->h->detached_pin_pipes[err][0] = -1;
		ksys->h->detached_pin_pipes[err][1] = -1;
	}
	return 0;
}

static void init_pin_pipes(int pipes[MAX_PIN_PAGES][2])
{
	int i;

	for (i = 0; i < MAX_PIN_PAGES; i++) {
		pipes[i][0] = -1;
		pipes[i][1] = -1;
	}
}

static void close_pin_pipes(int pipes[MAX_PIN_PAGES][2], long *count,
			    long nr_pages)
{
	long i;

	for (i = 0; i < nr_pages; i++) {
		int *p = pipes[*count - 1 - i];

		if (p[0] >= 0)
			close(p[0]);
		if (p[1] >= 0)
			close(p[1]);
		p[0] = -1;
		p[1] = -1;
	}
	*count -= nr_pages;
}

static void maybe_free_kernel_subpool(struct kernel_system_state *ksys,
				      struct kernel_subpool *spool)
{
	if (!spool || spool->mounted || spool->detached_pinned > 0)
		return;

	if (ksys->spool == spool)
		ksys->spool = NULL;
	free(spool);
}

void kernel_cleanup_system_state(struct kernel_system_state *ksys)
{
	if (ksys->rm) {
		if (ksys->rm->pinned_pages > 0)
			kernel_unpin_pages(ksys, ksys->rm->pinned_pages);
		kernel_destroy_resv_map(ksys);
	}
	if (ksys->spool) {
		if (ksys->spool->mounted)
			kernel_umount_subpool(ksys);
		if (ksys->spool && ksys->spool->detached_pinned > 0) {
			long nr = ksys->spool->detached_pinned;

			kernel_unpin_detached_pages(ksys, nr);
		}
	}
	if (ksys->h && ksys->h->detached_pinned > 0)
		kernel_unpin_detached_pages(ksys, ksys->h->detached_pinned);
	free(ksys->h);
	ksys->h = NULL;
}

int kernel_mount_subpool(struct kernel_system_state *ksys,
			 long min_hpages, long max_hpages)
{
	struct kernel_subpool *spool;
	unsigned long hpage_size;
	char opts[128];
	int len;

	if (!ksys->h || ksys->spool)
		return -EINVAL;

	spool = calloc(1, sizeof(*spool));
	if (!spool)
		return -ENOMEM;
	init_pin_pipes(spool->detached_pin_pipes);

	strcpy(spool->mount_dir, "/tmp/hugetlb_acct_XXXXXX");
	if (!mkdtemp(spool->mount_dir)) {
		int err = -errno;

		free(spool);
		return err;
	}

	hpage_size = ksys->h->hpage_size;
	len = snprintf(opts, sizeof(opts), "pagesize=%lu", hpage_size);
	if (min_hpages != -1)
		len += snprintf(opts + len, sizeof(opts) - len, ",min_size=%lu",
				(unsigned long)min_hpages * hpage_size);
	if (max_hpages != -1)
		snprintf(opts + len, sizeof(opts) - len, ",size=%lu",
			 (unsigned long)max_hpages * hpage_size);

	if (mount("none", spool->mount_dir, "hugetlbfs", 0, opts) < 0) {
		int err = -errno;

		rmdir(spool->mount_dir);
		free(spool);
		return err;
	}

	spool->mounted = true;
	ksys->spool = spool;
	return 0;
}

int kernel_umount_subpool(struct kernel_system_state *ksys)
{
	struct kernel_subpool *spool = ksys->spool;

	if (!spool)
		return 0;

	if (spool->mounted) {
		if (umount(spool->mount_dir) < 0)
			return -errno;
		rmdir(spool->mount_dir);
		spool->mounted = false;
	}

	maybe_free_kernel_subpool(ksys, spool);
	return 0;
}

static int __kernel_create_resv_map(struct kernel_system_state *ksys,
				    bool shared)
{
	struct kernel_resv_map *rm;

	if (ksys->rm || (shared && (!ksys->spool || !ksys->spool->mounted)))
		return -EINVAL;

	rm = calloc(1, sizeof(*rm));
	if (!rm)
		return -ENOMEM;
	init_pin_pipes(rm->pin_pipes);
	rm->shared = shared;
	rm->fd = -1;

	if (ksys->spool && ksys->spool->mounted) {
		snprintf(rm->file_path, sizeof(rm->file_path), "%s/testfile",
			 ksys->spool->mount_dir);
		rm->fd = open(rm->file_path, O_CREAT | O_RDWR, 0600);
		if (rm->fd < 0) {
			int err = -errno;

			free(rm);
			return err;
		}
	}

	rm->mapped_addr = MAP_FAILED;
	ksys->rm = rm;
	return 0;
}

int kernel_create_resv_map(struct kernel_system_state *ksys)
{
	return __kernel_create_resv_map(ksys, true);
}

int kernel_create_resv_map_private(struct kernel_system_state *ksys)
{
	return __kernel_create_resv_map(ksys, false);
}

int kernel_destroy_resv_map(struct kernel_system_state *ksys)
{
	struct kernel_resv_map *rm = ksys->rm;
	int err = 0;

	if (!rm)
		return -EINVAL;

	if (rm->mapped_addr != MAP_FAILED) {
		if (munmap(rm->mapped_addr, rm->mapped_size) < 0)
			err = -errno;
		rm->mapped_addr = MAP_FAILED;
		rm->mapped_size = 0;
	}

	if (rm->file_path[0]) {
		if (unlink(rm->file_path) < 0 && !err)
			err = -errno;
		rm->file_path[0] = '\0';
	}

	if (rm->fd >= 0) {
		if (close(rm->fd) < 0 && !err)
			err = -errno;
		rm->fd = -1;
	}

	if (rm->pinned_pages > 0) {
		int (*dst)[2] = ksys->spool ? ksys->spool->detached_pin_pipes :
				ksys->h->detached_pin_pipes;
		long *dst_cnt = ksys->spool ? &ksys->spool->detached_pinned :
				&ksys->h->detached_pinned;
		long i;

		for (i = 0; i < rm->pinned_pages; i++) {
			dst[*dst_cnt][0] = rm->pin_pipes[i][0];
			dst[*dst_cnt][1] = rm->pin_pipes[i][1];
			(*dst_cnt)++;
		}
	}

	ksys->rm = NULL;
	free(rm);
	return err;
}

int kernel_reserve_pages(struct kernel_system_state *ksys, long nr_pages)
{
	struct kernel_resv_map *rm = ksys->rm;
	size_t new_size;
	void *addr;
	int flags;

	if (!ksys->h || !rm || (rm->shared && rm->fd < 0) || nr_pages < 0)
		return -EINVAL;
	if (nr_pages == 0)
		return 0;

	flags = rm->shared ? MAP_SHARED : MAP_PRIVATE;
	if (rm->fd < 0)
		flags |= MAP_ANONYMOUS | MAP_HUGETLB;

	new_size = rm->file_size + (size_t)nr_pages * ksys->h->hpage_size;
	addr = mmap(NULL, new_size, PROT_READ | PROT_WRITE, flags, rm->fd, 0);
	if (addr == MAP_FAILED)
		return -errno;

	if (rm->mapped_addr != MAP_FAILED)
		munmap(rm->mapped_addr, rm->mapped_size);

	rm->mapped_addr = addr;
	rm->mapped_size = new_size;
	rm->file_size = new_size;
	return 0;
}

int kernel_unreserve_pages(struct kernel_system_state *ksys, long nr_pages)
{
	struct kernel_resv_map *rm = ksys->rm;
	size_t drop_size;
	size_t new_size;

	if (!ksys->h || !rm || rm->fd < 0 || nr_pages < 0)
		return -EINVAL;
	if (nr_pages == 0)
		return 0;

	drop_size = (size_t)nr_pages * ksys->h->hpage_size;
	if (drop_size > rm->file_size -
	    (size_t)rm->allocated_pages * ksys->h->hpage_size)
		return -EINVAL;

	new_size = rm->file_size - drop_size;
	if (ftruncate(rm->fd, (off_t)new_size) < 0)
		return -errno;

	if (rm->mapped_addr != MAP_FAILED && rm->mapped_size > new_size) {
		if (munmap((char *)rm->mapped_addr + new_size,
			   rm->mapped_size - new_size) < 0)
			return -errno;
		rm->mapped_size = new_size;
		if (!new_size)
			rm->mapped_addr = MAP_FAILED;
	}

	rm->file_size = new_size;
	return 0;
}

int kernel_allocate_reserved_pages(struct kernel_system_state *ksys,
				   long nr_pages)
{
	struct kernel_resv_map *rm = ksys->rm;
	unsigned long hpage_size;
	long total_pages;
	long i;

	if (!ksys->h || !rm || rm->mapped_addr == MAP_FAILED || nr_pages < 0)
		return -EINVAL;
	if (nr_pages == 0)
		return 0;

	hpage_size = ksys->h->hpage_size;
	total_pages = rm->mapped_size / hpage_size;
	if (rm->allocated_pages + nr_pages > total_pages)
		return -EINVAL;

	for (i = 0; i < nr_pages; i++) {
		size_t off = (rm->allocated_pages + i) * hpage_size;

		memset((char *)rm->mapped_addr + off, 1, 1);
	}

	rm->allocated_pages += nr_pages;
	return 0;
}

int kernel_allocate_unreserved_pages(struct kernel_system_state *ksys,
				     long nr_pages)
{
	struct kernel_resv_map *rm = ksys->rm;
	size_t len;

	if (!ksys->h || !rm || rm->fd < 0 || nr_pages < 0)
		return -EINVAL;
	if (nr_pages == 0)
		return 0;

	len = (size_t)nr_pages * ksys->h->hpage_size;
	if (fallocate(rm->fd, 0, (off_t)rm->file_size, (off_t)len) < 0)
		return -errno;

	rm->allocated_pages += nr_pages;
	rm->file_size += len;
	return 0;
}

int kernel_free_pages(struct kernel_system_state *ksys, long nr_pages)
{
	struct kernel_resv_map *rm = ksys->rm;
	unsigned long hpage_size;
	size_t alloc_size;
	size_t new_size;

	if (!ksys->h || !rm || rm->fd < 0 || nr_pages < 0 ||
	    nr_pages > rm->allocated_pages)
		return -EINVAL;
	if (nr_pages == 0)
		return 0;

	hpage_size = ksys->h->hpage_size;
	alloc_size = (size_t)rm->allocated_pages * hpage_size;
	new_size = alloc_size - (size_t)nr_pages * hpage_size;
	if (alloc_size == rm->file_size) {
		if (ftruncate(rm->fd, (off_t)new_size) < 0)
			return -errno;
		if (rm->mapped_addr != MAP_FAILED &&
		    rm->mapped_size > new_size) {
			if (munmap((char *)rm->mapped_addr + new_size,
				   rm->mapped_size - new_size) < 0)
				return -errno;
			rm->mapped_size = new_size;
			if (!new_size)
				rm->mapped_addr = MAP_FAILED;
		}
		rm->file_size = new_size;
	} else {
		if (fallocate(rm->fd,
			      FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
			      (off_t)new_size,
			      (off_t)((size_t)nr_pages * hpage_size)) < 0)
			return -errno;
	}

	rm->allocated_pages -= nr_pages;
	return 0;
}

int kernel_pin_pages(struct kernel_system_state *ksys, long nr_pages)
{
	long base_page_size = sysconf(_SC_PAGESIZE);
	struct kernel_resv_map *rm = ksys->rm;
	long i;

	if (!ksys->h || !rm || rm->mapped_addr == MAP_FAILED || nr_pages < 0)
		return -EINVAL;
	if (nr_pages > rm->allocated_pages - rm->pinned_pages)
		return -EINVAL;
	if (rm->pinned_pages + nr_pages > MAX_PIN_PAGES)
		return -ENOSPC;

	for (i = 0; i < nr_pages; i++) {
		size_t off = (rm->pinned_pages + i) * ksys->h->hpage_size;
		struct iovec iov = {
			.iov_base = (char *)rm->mapped_addr + off,
			.iov_len = (size_t)base_page_size,
		};
		int *p = rm->pin_pipes[rm->pinned_pages + i];

		if (pipe(p) < 0)
			return -errno;
		if (vmsplice(p[1], &iov, 1, 0) < 0) {
			int err = -errno;

			close(p[0]);
			close(p[1]);
			p[0] = -1;
			p[1] = -1;
			return err;
		}
	}

	rm->pinned_pages += nr_pages;
	return 0;
}

int kernel_unpin_pages(struct kernel_system_state *ksys, long nr_pages)
{
	struct kernel_resv_map *rm = ksys->rm;

	if (!rm || nr_pages < 0 || nr_pages > rm->pinned_pages)
		return -EINVAL;

	close_pin_pipes(rm->pin_pipes, &rm->pinned_pages, nr_pages);
	return 0;
}

int kernel_unpin_detached_pages(struct kernel_system_state *ksys, long nr_pages)
{
	if (nr_pages < 0)
		return -EINVAL;
	if (nr_pages == 0)
		return 0;

	if (ksys->spool) {
		if (nr_pages > ksys->spool->detached_pinned)
			return -EINVAL;
		close_pin_pipes(ksys->spool->detached_pin_pipes,
				&ksys->spool->detached_pinned, nr_pages);
		maybe_free_kernel_subpool(ksys, ksys->spool);
	} else if (ksys->h) {
		if (nr_pages > ksys->h->detached_pinned)
			return -EINVAL;
		close_pin_pipes(ksys->h->detached_pin_pipes,
				&ksys->h->detached_pinned, nr_pages);
	} else {
		return -EINVAL;
	}

	return 0;
}

int kernel_unallocate_to_reserve(struct kernel_system_state *ksys,
				 long nr_pages)
{
	struct kernel_resv_map *rm = ksys->rm;
	long unpinned;
	long release;
	size_t len;
	size_t off;

	if (!ksys->h || !rm || rm->shared || rm->mapped_addr == MAP_FAILED ||
	    nr_pages < 0 || nr_pages > rm->allocated_pages)
		return -EINVAL;
	if (nr_pages == 0)
		return 0;

	off = (size_t)(rm->allocated_pages - nr_pages) * ksys->h->hpage_size;
	len = (size_t)nr_pages * ksys->h->hpage_size;
	if (madvise((char *)rm->mapped_addr + off, len, MADV_DONTNEED) < 0)
		return -errno;

	unpinned = rm->allocated_pages - rm->pinned_pages;
	release = nr_pages < unpinned ? nr_pages : unpinned;
	rm->allocated_pages -= release;
	return 0;
}
