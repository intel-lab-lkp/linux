// SPDX-License-Identifier: GPL-2.0
/*
 * Selftests for device-dax fallocate() discard (drivers/dax/device.c).
 *
 * Requires a discard-capable device-dax instance (for example, a virtio-pmem
 * backed device-dax instance with VIRTIO_PMEM_F_DISCARD negotiated).
 *
 * The tests overwrite and discard data at the start of the device, so they
 * only run when the device is named explicitly with DAXDEV=/dev/daxX.Y.  They
 * skip when DAXDEV is unset, when the device cannot be opened, or when it
 * reports discard_granularity == 0.
 *
 * Semantics under test:
 *   fallocate(fd, PUNCH_HOLE|KEEP_SIZE, off, len)  discard
 *   madvise(MADV_REMOVE)                           discard through a mapping
 *   close() / munmap()                             preserves data (PMEM)
 */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <linux/falloc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include "../kselftest_harness.h"

#define DISCARD		(FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE)

static const char *daxdev(void)
{
	const char *p = getenv("DAXDEV");

	return p && *p ? p : NULL;
}

static int sysfs_read(int fd, const char *attr, char *buf, size_t len)
{
	struct stat st;
	char path[256];
	ssize_t n;
	int sfd;

	if (fstat(fd, &st) || !S_ISCHR(st.st_mode))
		return -1;
	snprintf(path, sizeof(path), "/sys/dev/char/%u:%u/%s",
		 major(st.st_rdev), minor(st.st_rdev), attr);
	sfd = open(path, O_RDONLY);
	if (sfd < 0)
		return -1;
	n = read(sfd, buf, len - 1);
	close(sfd);
	if (n < 0)
		return -1;
	buf[n] = '\0';
	return 0;
}

static long long sysfs_num(int fd, const char *attr)
{
	char buf[64];

	if (sysfs_read(fd, attr, buf, sizeof(buf)))
		return -1;
	return strtoll(buf, NULL, 0);
}

static int open_dev(void)
{
	return open(daxdev(), O_RDWR | O_CLOEXEC);
}

static int all_bytes(const unsigned char *p, size_t len, unsigned char v)
{
	size_t page = (size_t)sysconf(_SC_PAGESIZE);
	size_t i;

	for (i = 0; i < len; i += page)
		if (p[i] != v || p[i + page - 1] != v)
			return 0;
	return 1;
}

FIXTURE(dax)
{
	int fd;
	uint64_t size;		/* device size */
	size_t align;		/* device mapping alignment */
	size_t granularity;	/* provider discard granularity */
	size_t region;		/* test window: >= align and >= 4 * granularity */
};

FIXTURE_SETUP(dax)
{
	long long gran, sz, al;
	uint64_t region;

	if (!daxdev())
		SKIP(return, "set DAXDEV=/dev/daxX.Y to opt in (overwrites device data)");
	self->fd = open_dev();
	if (self->fd < 0)
		SKIP(return, "cannot open %s: %s", daxdev(), strerror(errno));
	gran = sysfs_num(self->fd, "discard_granularity");
	if (gran <= 0)
		SKIP(return, "%s: discard_granularity <= 0", daxdev());
	sz = sysfs_num(self->fd, "size");
	al = sysfs_num(self->fd, "align");
	ASSERT_GT(sz, 0LL);
	ASSERT_GT(al, 0LL);
	self->size = (uint64_t)sz;
	if ((uint64_t)gran > self->size / 4 || (uint64_t)al > self->size)
		SKIP(return, "%s: device too small for the test", daxdev());
	region = 4 * (uint64_t)gran;
	if (region < (uint64_t)al)
		region = al;
	region = (region + al - 1) / al * al;
	if (region > self->size || (size_t)region != region)
		SKIP(return, "%s: device too small for the test", daxdev());
	self->granularity = (size_t)gran;
	self->align = (size_t)al;
	self->region = (size_t)region;
}

FIXTURE_TEARDOWN(dax)
{
	if (self->fd >= 0) {
		close(self->fd);
		self->fd = -1;
	}
}

TEST_F(dax, invalid_arguments)
{
	size_t g = self->granularity;
	size_t page = (size_t)sysconf(_SC_PAGESIZE);

	EXPECT_EQ(fallocate(self->fd, 0, 0, g), -1);
	EXPECT_EQ(errno, EOPNOTSUPP);
	if (g > page) {
		EXPECT_EQ(fallocate(self->fd, DISCARD, page, g), -1);
		EXPECT_EQ(errno, EINVAL);
		EXPECT_EQ(fallocate(self->fd, DISCARD, 0, g + page), -1);
		EXPECT_EQ(errno, EINVAL);
	}
	EXPECT_EQ(fallocate(self->fd, DISCARD, self->size, g), -1);
	EXPECT_EQ(errno, EINVAL);
	EXPECT_EQ(fallocate(self->fd, DISCARD, self->size - g, 2 * g), -1);
	EXPECT_EQ(errno, EINVAL);
	EXPECT_EQ(fallocate(self->fd, FALLOC_FL_ZERO_RANGE, 0, g), -1);
	EXPECT_EQ(errno, EOPNOTSUPP);
	EXPECT_EQ(fallocate(self->fd, FALLOC_FL_PUNCH_HOLE, 0, g), -1);
	EXPECT_EQ(errno, EOPNOTSUPP);
}

TEST_F(dax, mmap_rejects_unaligned_offset)
{
	size_t page = (size_t)sysconf(_SC_PAGESIZE);
	void *res, *hint, *p;

	if (self->align <= page || self->size < self->align + self->granularity)
		SKIP(return, "device align/size too small for unaligned offset test");

	/* Obtain an align-aligned VA hint without relying on kernel placement. */
	res = mmap(NULL, 2 * self->align, PROT_NONE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	ASSERT_NE(res, MAP_FAILED);
	hint = (void *)(((uintptr_t)res + self->align - 1) &
			~(self->align - 1));
	ASSERT_EQ(munmap(res, 2 * self->align), 0);

	/* Page-aligned but sub-align offset must fail even with aligned VA. */
	p = mmap(hint, self->align, PROT_READ | PROT_WRITE, MAP_SHARED,
		 self->fd, page);
	EXPECT_EQ(p, MAP_FAILED);
	EXPECT_EQ(errno, EINVAL);
	if (p != MAP_FAILED)
		munmap(p, self->align);

	/*
	 * On align > granularity (e.g. 1 GiB align with 2 MiB discard),
	 * a granularity-aligned offset is still unaligned for the device's
	 * compound folio size and must fail.
	 */
	if (self->align > self->granularity) {
		p = mmap(hint, self->align, PROT_READ | PROT_WRITE, MAP_SHARED,
			 self->fd, self->granularity);
		EXPECT_EQ(p, MAP_FAILED);
		EXPECT_EQ(errno, EINVAL);
		if (p != MAP_FAILED)
			munmap(p, self->align);
	}
}

TEST_F(dax, discard_reads_zero)
{
	size_t g = self->granularity;
	unsigned char *p;

	p = mmap(NULL, self->region, PROT_READ | PROT_WRITE, MAP_SHARED,
		 self->fd, 0);
	ASSERT_NE(p, MAP_FAILED);

	memset(p, 0xa5, 3 * g);
	ASSERT_TRUE(all_bytes(p, 3 * g, 0xa5));

	/* explicit discard of the first granularity unit */
	ASSERT_EQ(fallocate(self->fd, DISCARD, 0, g), 0);
	EXPECT_TRUE(all_bytes(p, g, 0));
	EXPECT_TRUE(all_bytes(p + g, 2 * g, 0xa5));

	/* madvise(MADV_REMOVE) of the second unit goes through the same path */
	ASSERT_EQ(madvise(p + g, g, MADV_REMOVE), 0);
	EXPECT_TRUE(all_bytes(p + g, g, 0));
	EXPECT_TRUE(all_bytes(p + 2 * g, g, 0xa5));

	/* the discarded range is still usable afterwards */
	memset(p, 0x3c, g);
	EXPECT_TRUE(all_bytes(p, g, 0x3c));

	EXPECT_EQ(munmap(p, self->region), 0);
}

TEST_F(dax, close_preserves_data)
{
	size_t g = self->granularity;
	unsigned char *p;
	int fd2;

	p = mmap(NULL, self->region, PROT_READ | PROT_WRITE, MAP_SHARED,
		 self->fd, 0);
	ASSERT_NE(p, MAP_FAILED);
	memset(p + 2 * g, 0xee, g);

	ASSERT_EQ(munmap(p, self->region), 0);
	ASSERT_EQ(close(self->fd), 0);
	self->fd = -1;

	/* Reopening must observe previously written data until discarded. */
	fd2 = open_dev();
	ASSERT_GE(fd2, 0);
	p = mmap(NULL, self->region, PROT_READ | PROT_WRITE, MAP_SHARED, fd2,
		 0);
	ASSERT_NE(p, MAP_FAILED);
	EXPECT_TRUE(all_bytes(p + 2 * g, g, 0xee));

	/* Clean up with an explicit discard. */
	EXPECT_EQ(fallocate(fd2, DISCARD, 2 * g, g), 0);
	EXPECT_TRUE(all_bytes(p + 2 * g, g, 0));
	EXPECT_EQ(munmap(p, self->region), 0);
	EXPECT_EQ(close(fd2), 0);
}

TEST_HARNESS_MAIN
