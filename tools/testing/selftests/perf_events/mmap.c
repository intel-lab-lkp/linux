// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE

#include <dirent.h>
#include <sched.h>
#include <stdbool.h>
#include <stdio.h>
#include <unistd.h>

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/types.h>

#include <linux/perf_event.h>

#include "kselftest_harness.h"

#define RB_PAGES	3
#define AUX_PAGES	16
#define AUX_OFFS_PAGES	4

#define HOLE_PAGES	1

/* Reserve space for rb, aux with space for shrink-beyond-vma testing. */
#define REGION_PAGES		(2 * RB_PAGES + 2 * AUX_PAGES)
#define REGION_AUX_OFFS_PAGES	(2 * RB_PAGES)

#define MAP_BASE	1
#define MAP_AUX		2

#define EVENT_SRC_DIR	"/sys/bus/event_source/devices"

FIXTURE(perf_mmap)
{
	int		fd;
	void		*ptr;
	void		*region;
	unsigned long	page_size;
};

FIXTURE_VARIANT(perf_mmap)
{
	bool		aux;
	unsigned long	ptr_pages;
};

FIXTURE_VARIANT_ADD(perf_mmap, rb)
{
	.aux = false,
	.ptr_pages = RB_PAGES,
};

FIXTURE_VARIANT_ADD(perf_mmap, aux)
{
	.aux = true,
	.ptr_pages = AUX_PAGES,
};

static bool read_event_type(struct dirent *dent, __u32 *type)
{
	char typefn[512];
	FILE *fp;
	int res;

	snprintf(typefn, sizeof(typefn), "%s/%s/type", EVENT_SRC_DIR, dent->d_name);
	fp = fopen(typefn, "r");
	if (!fp)
		return false;

	res = fscanf(fp, "%u", type);
	fclose(fp);
	return res > 0;
}

FIXTURE_SETUP(perf_mmap)
{
	struct perf_event_attr attr = {
		.size		= sizeof(attr),
		.disabled	= 1,
		.exclude_kernel	= 1,
		.exclude_hv	= 1,
	};
	unsigned long region_size, region_aux_offs;
	unsigned long rb_size, aux_size, aux_offs;
	struct perf_event_attr attr_ok = {};
	unsigned int eacces = 0, map = 0;
	struct perf_event_mmap_page *rb;
	struct dirent *dent;
	void *aux, *region;
	long page_size;
	DIR *dir;

	self->ptr = NULL;

	page_size = sysconf(_SC_PAGESIZE);
	ASSERT_GT(page_size, 0);

	self->page_size = page_size;
	rb_size = RB_PAGES * self->page_size;
	aux_size = AUX_PAGES * self->page_size;
	aux_offs = AUX_OFFS_PAGES * self->page_size;
	region_size = REGION_PAGES * self->page_size;
	region_aux_offs = REGION_AUX_OFFS_PAGES * self->page_size;

	dir = opendir(EVENT_SRC_DIR);
	if (!dir)
		SKIP(return, "perf not available.");

	region = mmap(NULL, region_size, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
	ASSERT_NE(region, MAP_FAILED);
	self->region = region;

	// Try to find a suitable event on this system
	while ((dent = readdir(dir))) {
		int fd;

		if (!read_event_type(dent, &attr.type))
			continue;

		fd = syscall(SYS_perf_event_open, &attr, 0, -1, -1, 0);
		if (fd < 0) {
			if (errno == EACCES)
				eacces++;
			continue;
		}

		// Check whether the event supports mmap()
		rb = mmap(region, rb_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
		if (rb == MAP_FAILED) {
			close(fd);
			continue;
		}

		if (!map) {
			// Save the event in case that no AUX capable event is found
			attr_ok = attr;
			map = MAP_BASE;
		}

		if (!variant->aux)
			continue;

		rb->aux_offset = aux_offs;
		rb->aux_size = aux_size;

		// Check whether it supports a AUX buffer
		aux = mmap(region + region_aux_offs, aux_size, PROT_READ | PROT_WRITE,
			   MAP_SHARED | MAP_FIXED, fd, aux_offs);
		if (aux == MAP_FAILED) {
			munmap(rb, rb_size);
			close(fd);
			continue;
		}

		attr_ok = attr;
		map = MAP_AUX;
		munmap(aux, aux_size);
		munmap(rb, rb_size);
		close(fd);
		break;
	}
	closedir(dir);

	if (!map) {
		if (!eacces)
			SKIP(return, "No mappable perf event found.");
		else
			SKIP(return, "No permissions for perf_event_open()");
	}

	self->fd = syscall(SYS_perf_event_open, &attr_ok, 0, -1, -1, 0);
	ASSERT_NE(self->fd, -1);

	rb = mmap(region, rb_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, self->fd, 0);
	ASSERT_NE(rb, MAP_FAILED);

	if (!variant->aux) {
		self->ptr = rb;
		return;
	}

	if (map != MAP_AUX)
		SKIP(return, "No AUX event found.");

	rb->aux_offset = aux_offs;
	rb->aux_size = aux_size;
	aux = mmap(region + region_aux_offs, aux_size, PROT_READ | PROT_WRITE,
		   MAP_SHARED | MAP_FIXED, self->fd, aux_offs);
	ASSERT_NE(aux, MAP_FAILED);
	self->ptr = aux;
}

FIXTURE_TEARDOWN(perf_mmap)
{
	ASSERT_EQ(munmap(self->region, REGION_PAGES * self->page_size), 0);
	if (self->fd != -1)
		ASSERT_EQ(close(self->fd), 0);
}

TEST_F(perf_mmap, remap)
{
	unsigned long size = variant->ptr_pages * self->page_size;
	unsigned long hole_size = HOLE_PAGES * self->page_size;
	void *tmp, *ptr = self->ptr;

	// Test the invalid remaps
	ASSERT_EQ(mremap(ptr, size, hole_size, MREMAP_MAYMOVE), MAP_FAILED);
	ASSERT_EQ(mremap(ptr + hole_size, size, hole_size, MREMAP_MAYMOVE), MAP_FAILED);
	ASSERT_EQ(mremap(ptr + size - hole_size, hole_size, size, MREMAP_MAYMOVE), MAP_FAILED);
	// Shrink the end of the mapping such that we only unmap past end of the VMA,
	// which should succeed and poke a hole into the PROT_NONE region
	ASSERT_NE(mremap(ptr + size - hole_size, size, hole_size, MREMAP_MAYMOVE), MAP_FAILED);

	// Remap the whole buffer to a new address
	tmp = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	ASSERT_NE(tmp, MAP_FAILED);

	// Try splitting offset 1 hole size into VMA, this should fail
	ASSERT_EQ(mremap(ptr + hole_size, size - hole_size, size - hole_size,
			 MREMAP_MAYMOVE | MREMAP_FIXED, tmp), MAP_FAILED);
	// Remapping the whole thing should succeed fine
	ptr = mremap(ptr, size, size, MREMAP_MAYMOVE | MREMAP_FIXED, tmp);
	ASSERT_EQ(ptr, tmp);
	ASSERT_EQ(munmap(tmp, size), 0);
}

TEST_F(perf_mmap, unmap)
{
	unsigned long size = variant->ptr_pages * self->page_size;
	unsigned long hole_size = HOLE_PAGES * self->page_size;

	// Try to poke holes into the mappings
	ASSERT_NE(munmap(self->ptr, hole_size), 0);
	ASSERT_NE(munmap(self->ptr + hole_size, hole_size), 0);
	ASSERT_NE(munmap(self->ptr + size - hole_size, hole_size), 0);
}

TEST_F(perf_mmap, map)
{
	unsigned long size = variant->ptr_pages * self->page_size;
	unsigned long hole_size = HOLE_PAGES * self->page_size;

	// Try to poke holes into the mappings by mapping anonymous memory over it
	ASSERT_EQ(mmap(self->ptr, hole_size, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0), MAP_FAILED);
	ASSERT_EQ(mmap(self->ptr + hole_size, hole_size, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0), MAP_FAILED);
	ASSERT_EQ(mmap(self->ptr + size - hole_size, hole_size, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0), MAP_FAILED);
}

TEST_HARNESS_MAIN
