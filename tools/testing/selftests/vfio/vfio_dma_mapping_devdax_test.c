// SPDX-License-Identifier: GPL-2.0-only
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <linux/limits.h>
#include <linux/mman.h>
#include <linux/sizes.h>

#include <libvfio.h>

#include "kselftest_harness.h"

static const char *device_bdf;

static u64 read_vmlck_kb(void)
{
	char line[256];
	u64 val = 0;
	FILE *file;

	file = fopen("/proc/self/status", "r");
	VFIO_ASSERT_NOT_NULL(file, "fopen(/proc/self/status) failed");

	while (fgets(line, sizeof(line), file)) {
		if (!strncmp(line, "VmLck:", 6)) {
			int ret = sscanf(line + 6, "%" SCNu64, &val);

			VFIO_ASSERT_EQ(ret, 1);
			break;
		}
	}

	fclose(file);
	return val;
}

static bool read_foll_pin_stats(u64 *acquired, u64 *released)
{
	bool got_acq = false, got_rel = false;
	char line[256];
	FILE *file;
	int fd;

	fd = open("/proc/sys/vm/stat_refresh", O_WRONLY);
	if (fd != -1) {
		if (write(fd, "1\n", 2) < 0)
			ksft_print_msg("stat_refresh failed: %s\n",
				       strerror(errno));
		close(fd);
	}

	file = fopen("/proc/vmstat", "r");
	if (!file)
		return false;

	while (fgets(line, sizeof(line), file)) {
		if (!strncmp(line, "nr_foll_pin_acquired ", 21)) {
			if (sscanf(line + 21, "%" SCNu64, acquired) == 1)
				got_acq = true;
		} else if (!strncmp(line, "nr_foll_pin_released ", 21)) {
			if (sscanf(line + 21, "%" SCNu64, released) == 1)
				got_rel = true;
		}
		if (got_acq && got_rel)
			break;
	}

	fclose(file);
	return got_acq && got_rel;
}

static bool read_sysfs_u64(const char *path, u64 *val)
{
	FILE *file;
	int ret;

	file = fopen(path, "r");
	if (!file)
		return false;

	ret = fscanf(file, "%" SCNu64, val);
	fclose(file);
	return ret == 1;
}

static u64 read_devdax_align(int fd)
{
	char path[PATH_MAX];
	u64 align = SZ_2M;
	struct stat st;

	if (!fstat(fd, &st) && S_ISCHR(st.st_mode)) {
		snprintf_assert(path, sizeof(path),
				"/sys/dev/char/%u:%u/align",
				major(st.st_rdev), minor(st.st_rdev));
		read_sysfs_u64(path, &align);
	}

	if (align < (u64)getpagesize())
		align = getpagesize();

	return align;
}

/*
 * Verify GUP pinning/unpinning and RLIMIT_MEMLOCK (VmLck) accounting for
 * reserved GUP-pinned memory (DevDax) alone and mixed with VM_PFNMAP (/dev/mem)
 * in a single VFIO Type1 DMA mapping.
 *
 * Set VFIO_SELFTESTS_DEVDAX to the DevDax device path (default: /dev/dax0.0).
 * For the mixed-mapping tests, also set VFIO_SELFTESTS_DEVMEM_OFFSET to the
 * physical address of at least two reserved pages accessible via /dev/mem
 * (e.g. a memmap=4M$0x340000000 hole).
 */
FIXTURE(vfio_dma_mapping_devdax_test) {
	struct iommu *iommu;
	struct vfio_pci_device *device;
	struct iova_allocator *iova_allocator;
	int dax_fd;
	int devmem_fd;
	u64 dax_align;
	u64 dax_size;
	off_t devmem_offset;
};

FIXTURE_VARIANT(vfio_dma_mapping_devdax_test) {
	const char *iommu_mode;
};

FIXTURE_VARIANT_ADD(vfio_dma_mapping_devdax_test, vfio_type1_iommu) {
	.iommu_mode = MODE_VFIO_TYPE1_IOMMU,
};

FIXTURE_VARIANT_ADD(vfio_dma_mapping_devdax_test, vfio_type1v2_iommu) {
	.iommu_mode = MODE_VFIO_TYPE1V2_IOMMU,
};

FIXTURE_SETUP(vfio_dma_mapping_devdax_test)
{
	const char *dax_path;

	self->iommu = NULL;
	self->device = NULL;
	self->iova_allocator = NULL;
	self->dax_fd = -1;
	self->devmem_fd = -1;

	SKIP_IF_IOMMU_MODE_UNAVAILABLE(return, variant->iommu_mode);

	dax_path = getenv("VFIO_SELFTESTS_DEVDAX") ?: "/dev/dax0.0";
	self->dax_fd = open(dax_path, O_RDWR);
	if (self->dax_fd == -1)
		SKIP(return, "open(%s) failed: %s (%d)",
		     dax_path, strerror(errno), errno);

	self->dax_align = read_devdax_align(self->dax_fd);
	self->dax_size = self->dax_align;

	self->iommu = iommu_init(variant->iommu_mode);
	self->device = vfio_pci_device_init(device_bdf, self->iommu);
	self->iova_allocator = iova_allocator_init(self->iommu);
}

FIXTURE_TEARDOWN(vfio_dma_mapping_devdax_test)
{
	if (self->iova_allocator)
		iova_allocator_cleanup(self->iova_allocator);
	if (self->device)
		vfio_pci_device_cleanup(self->device);
	if (self->iommu)
		iommu_cleanup(self->iommu);
	if (self->devmem_fd != -1)
		close(self->devmem_fd);
	if (self->dax_fd != -1)
		close(self->dax_fd);
}

static bool setup_devmem(struct __test_metadata *_metadata,
			 FIXTURE_DATA(vfio_dma_mapping_devdax_test) *self)
{
	const char *env = getenv("VFIO_SELFTESTS_DEVMEM_OFFSET");

	if (!env)
		SKIP(return false, "VFIO_SELFTESTS_DEVMEM_OFFSET not set");
	self->devmem_offset = strtoull(env, NULL, 0);

	self->devmem_fd = open("/dev/mem", O_RDWR);
	if (self->devmem_fd == -1)
		SKIP(return false, "open(/dev/mem) failed: %s (%d)",
		     strerror(errno), errno);

	return true;
}

static void run_devdax_map_unmap(struct __test_metadata *_metadata,
				 FIXTURE_DATA(vfio_dma_mapping_devdax_test) *self,
				 void *vaddr, u64 total_size,
				 u64 expected_gup_bytes)
{
	const u64 expected_gup_pages = expected_gup_bytes / getpagesize();
	struct dma_region region = {
		.vaddr = vaddr,
		.iova = iova_allocator_alloc(self->iova_allocator, total_size),
		.size = total_size,
	};

	for (int i = 0; i < 3; i++) {
		u64 acq0 = 0, rel0 = 0, acq1 = 0, rel1 = 0, acq2 = 0, rel2 = 0;
		u64 vmlck_before, vmlck_mapped, vmlck_after;
		bool have_vmstat;
		u64 unmapped;
		int rc;

		vmlck_before = read_vmlck_kb();
		have_vmstat = read_foll_pin_stats(&acq0, &rel0);

		iommu_map(self->iommu, &region);
		vmlck_mapped = read_vmlck_kb();
		if (have_vmstat)
			read_foll_pin_stats(&acq1, &rel1);

		ASSERT_EQ(region.iova, to_iova(self->device, region.vaddr));

		rc = __iommu_unmap(self->iommu, &region, &unmapped);
		ASSERT_EQ(rc, 0);
		ASSERT_EQ(unmapped, region.size);
		ASSERT_NE(0, __to_iova(self->device, region.vaddr, NULL));

		vmlck_after = read_vmlck_kb();
		if (have_vmstat)
			read_foll_pin_stats(&acq2, &rel2);

		printf("[iter %d] VmLck (kB): before=%" PRIu64 " mapped=%" PRIu64
		       " after=%" PRIu64 " (expected_delta=%" PRIu64 ")\n",
		       i, vmlck_before, vmlck_mapped, vmlck_after,
		       expected_gup_bytes / SZ_1K);
		if (have_vmstat)
			printf("[iter %d] foll_pin: acquired=+%" PRIu64
			       " released=+%" PRIu64 " (expected>=%" PRIu64 ")\n",
			       i, acq2 - acq0, rel2 - rel0,
			       expected_gup_pages);

		ASSERT_EQ(vmlck_mapped,
			  vmlck_before + expected_gup_bytes / SZ_1K);
		ASSERT_EQ(vmlck_after, vmlck_before);
		if (have_vmstat) {
			ASSERT_GE(acq1 - acq0, expected_gup_pages);
			ASSERT_GE(rel2 - rel0, expected_gup_pages);
		}
	}
}

TEST_F(vfio_dma_mapping_devdax_test, devdax)
{
	void *vaddr;

	/* DevDax (reserved GUP-pinned) */
	vaddr = mmap(NULL, self->dax_size, PROT_READ | PROT_WRITE,
		     MAP_SYNC | MAP_SHARED_VALIDATE, self->dax_fd, 0);
	ASSERT_NE(vaddr, MAP_FAILED);

	run_devdax_map_unmap(_metadata, self, vaddr, self->dax_size,
			     self->dax_size);

	ASSERT_EQ(munmap(vaddr, self->dax_size), 0);
}

TEST_F(vfio_dma_mapping_devdax_test, devdax_then_devmem)
{
	const u64 pg = getpagesize();
	const u64 total = self->dax_size + pg;
	char *base;
	void *p;

	if (!setup_devmem(_metadata, self))
		return;

	/* Reserve VA range aligned for DevDax at offset 0 */
	base = mmap_reserve(total, self->dax_align, 0);

	/* DevDax (reserved GUP-pinned) */
	p = mmap(base, self->dax_size, PROT_READ | PROT_WRITE,
		 MAP_SYNC | MAP_SHARED_VALIDATE | MAP_FIXED, self->dax_fd, 0);
	ASSERT_EQ(p, base);

	/* /dev/mem (VM_PFNMAP) following DevDax */
	p = mmap(base + self->dax_size, pg, PROT_READ | PROT_WRITE,
		 MAP_SHARED | MAP_FIXED, self->devmem_fd, self->devmem_offset);
	ASSERT_EQ(p, base + self->dax_size);

	run_devdax_map_unmap(_metadata, self, base, total, self->dax_size);

	ASSERT_EQ(munmap(base, total), 0);
}

TEST_F(vfio_dma_mapping_devdax_test, devmem_then_devdax)
{
	const u64 pg = getpagesize();
	const u64 total = pg + self->dax_size;
	const u64 va_off = (self->dax_align - pg) % self->dax_align;
	char *base;
	void *p;

	if (!setup_devmem(_metadata, self))
		return;

	/* Reserve VA range so base + pg is aligned for DevDax */
	base = mmap_reserve(total, self->dax_align, va_off);

	/* /dev/mem (VM_PFNMAP) at start */
	p = mmap(base, pg, PROT_READ | PROT_WRITE,
		 MAP_SHARED | MAP_FIXED, self->devmem_fd, self->devmem_offset);
	ASSERT_EQ(p, base);

	/* DevDax (reserved GUP-pinned) following /dev/mem */
	p = mmap(base + pg, self->dax_size, PROT_READ | PROT_WRITE,
		 MAP_SYNC | MAP_SHARED_VALIDATE | MAP_FIXED, self->dax_fd, 0);
	ASSERT_EQ(p, base + pg);

	run_devdax_map_unmap(_metadata, self, base, total, self->dax_size);

	ASSERT_EQ(munmap(base, total), 0);
}

TEST_F(vfio_dma_mapping_devdax_test, devdax_devmem_anon)
{
	const u64 pg = getpagesize();
	const u64 total = self->dax_size + 2 * pg;
	char *base;
	void *p;

	if (!setup_devmem(_metadata, self))
		return;

	/* Reserve VA range aligned for DevDax at offset 0 */
	base = mmap_reserve(total, self->dax_align, 0);

	/* DevDax (reserved GUP-pinned) */
	p = mmap(base, self->dax_size, PROT_READ | PROT_WRITE,
		 MAP_SYNC | MAP_SHARED_VALIDATE | MAP_FIXED, self->dax_fd, 0);
	ASSERT_EQ(p, base);

	/* /dev/mem (VM_PFNMAP) in the middle */
	p = mmap(base + self->dax_size, pg, PROT_READ | PROT_WRITE,
		 MAP_SHARED | MAP_FIXED, self->devmem_fd, self->devmem_offset);
	ASSERT_EQ(p, base + self->dax_size);

	/* Anonymous RAM (normal GUP-pinned) at end */
	p = mmap(base + self->dax_size + pg, pg, PROT_READ | PROT_WRITE,
		 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	ASSERT_EQ(p, base + self->dax_size + pg);

	run_devdax_map_unmap(_metadata, self, base, total, self->dax_size + pg);

	ASSERT_EQ(munmap(base, total), 0);
}

TEST_F(vfio_dma_mapping_devdax_test, devdax_devmem_devdax)
{
	const u64 pg = getpagesize();
	const u64 pad = self->dax_align - pg;
	const u64 total = 2 * self->dax_size + self->dax_align;
	char *base;
	void *p;

	if (!setup_devmem(_metadata, self))
		return;

	if (pad > SZ_64M)
		SKIP(return, "DevDax alignment (0x%" PRIx64 ") too large for anon pad",
		     self->dax_align);

	/* Reserve VA range aligned for both DevDax mappings */
	base = mmap_reserve(total, self->dax_align, 0);

	/* First DevDax (reserved GUP-pinned) */
	p = mmap(base, self->dax_size, PROT_READ | PROT_WRITE,
		 MAP_SYNC | MAP_SHARED_VALIDATE | MAP_FIXED, self->dax_fd, 0);
	ASSERT_EQ(p, base);

	/* /dev/mem (VM_PFNMAP) between the two DevDax chunks */
	p = mmap(base + self->dax_size, pg, PROT_READ | PROT_WRITE,
		 MAP_SHARED | MAP_FIXED, self->devmem_fd, self->devmem_offset);
	ASSERT_EQ(p, base + self->dax_size);

	/* Anonymous padding to align the second DevDax mapping to dax_align */
	if (pad) {
		p = mmap(base + self->dax_size + pg, pad,
			 PROT_READ | PROT_WRITE,
			 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
		ASSERT_EQ(p, base + self->dax_size + pg);
	}

	/* Second DevDax (reserved GUP-pinned) */
	p = mmap(base + self->dax_size + self->dax_align, self->dax_size,
		 PROT_READ | PROT_WRITE,
		 MAP_SYNC | MAP_SHARED_VALIDATE | MAP_FIXED, self->dax_fd, 0);
	ASSERT_EQ(p, base + self->dax_size + self->dax_align);

	run_devdax_map_unmap(_metadata, self, base, total,
			     2 * self->dax_size + pad);

	ASSERT_EQ(munmap(base, total), 0);
}

TEST_F(vfio_dma_mapping_devdax_test, devmem_coalesce_then_devdax)
{
	const u64 pg = getpagesize();
	const u64 total = 2 * pg + self->dax_size;
	const u64 va_off = (self->dax_align - (2 * pg) % self->dax_align) %
			   self->dax_align;
	char *base;
	void *p;

	if (!setup_devmem(_metadata, self))
		return;

	/* Reserve VA range so base + 2*pg is aligned for DevDax */
	base = mmap_reserve(total, self->dax_align, va_off);

	/*
	 * Map two /dev/mem pages in reverse physical order so they are
	 * physically discontiguous and force two vfio_pin_pages_remote()
	 * calls, exercising adjacent PFNMAP range coalescing.
	 */
	/* First /dev/mem page (VM_PFNMAP, higher PFN) */
	p = mmap(base, pg, PROT_READ | PROT_WRITE,
		 MAP_SHARED | MAP_FIXED, self->devmem_fd,
		 self->devmem_offset + pg);
	ASSERT_EQ(p, base);

	/* Second /dev/mem page (VM_PFNMAP, lower PFN) */
	p = mmap(base + pg, pg, PROT_READ | PROT_WRITE,
		 MAP_SHARED | MAP_FIXED, self->devmem_fd, self->devmem_offset);
	ASSERT_EQ(p, base + pg);

	/* DevDax (reserved GUP-pinned) following the coalesced PFNMAP range */
	p = mmap(base + 2 * pg, self->dax_size, PROT_READ | PROT_WRITE,
		 MAP_SYNC | MAP_SHARED_VALIDATE | MAP_FIXED, self->dax_fd, 0);
	ASSERT_EQ(p, base + 2 * pg);

	run_devdax_map_unmap(_metadata, self, base, total, self->dax_size);

	ASSERT_EQ(munmap(base, total), 0);
}

TEST_F(vfio_dma_mapping_devdax_test, devmem_devdax_devmem)
{
	const u64 pg = getpagesize();
	const u64 total = 2 * pg + self->dax_size;
	const u64 va_off = (self->dax_align - pg) % self->dax_align;
	char *base;
	void *p;

	if (!setup_devmem(_metadata, self))
		return;

	/* Reserve VA range so base + pg is aligned for DevDax */
	base = mmap_reserve(total, self->dax_align, va_off);

	/* First /dev/mem (VM_PFNMAP) at start */
	p = mmap(base, pg, PROT_READ | PROT_WRITE,
		 MAP_SHARED | MAP_FIXED, self->devmem_fd, self->devmem_offset);
	ASSERT_EQ(p, base);

	/* DevDax (reserved GUP-pinned) in the middle */
	p = mmap(base + pg, self->dax_size, PROT_READ | PROT_WRITE,
		 MAP_SYNC | MAP_SHARED_VALIDATE | MAP_FIXED, self->dax_fd, 0);
	ASSERT_EQ(p, base + pg);

	/* Second /dev/mem (VM_PFNMAP) at end, separate from the first */
	p = mmap(base + pg + self->dax_size, pg, PROT_READ | PROT_WRITE,
		 MAP_SHARED | MAP_FIXED, self->devmem_fd,
		 self->devmem_offset + pg);
	ASSERT_EQ(p, base + pg + self->dax_size);

	run_devdax_map_unmap(_metadata, self, base, total, self->dax_size);

	ASSERT_EQ(munmap(base, total), 0);
}

int main(int argc, char *argv[])
{
	device_bdf = vfio_selftests_get_bdf(&argc, argv);
	return test_harness_run(argc, argv);
}
