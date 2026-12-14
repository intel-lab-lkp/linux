// SPDX-License-Identifier: GPL-2.0
/* Test FS_IOC_FIEMAP with extent arrays of different sizes and placements. */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <linux/fiemap.h>
#include <linux/fs.h>

#include "kselftest_harness.h"

/* Enough extents to need the caller's array filled in several rounds. */
#define NR_EXTENTS 300
#define NR_SPARE 16

FIXTURE(fiemap)
{
	struct fiemap_extent *ref;
	unsigned int nr;
	long page_size;
	int fd;
};

/* Place the header and @room extents so that the array ends at a guard page. */
static struct fiemap *fiemap_alloc(long page_size, size_t room)
{
	size_t len = sizeof(struct fiemap) + room * sizeof(struct fiemap_extent);
	size_t map_len = (len + page_size - 1) & ~(page_size - 1);
	char *map;

	map = mmap(NULL, map_len + page_size, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (map == MAP_FAILED)
		return NULL;
	if (mprotect(map + map_len, page_size, PROT_NONE))
		return NULL;
	return (struct fiemap *)(map + map_len - len);
}

/* Place the header at the end of a page and a read-only array behind it. */
static struct fiemap *fiemap_alloc_readonly(long page_size, size_t room)
{
	size_t len = room * sizeof(struct fiemap_extent);
	char *map;

	len = (len + page_size - 1) & ~(page_size - 1);
	map = mmap(NULL, page_size + len, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (map == MAP_FAILED)
		return NULL;
	if (mprotect(map + page_size, len, PROT_READ))
		return NULL;
	return (struct fiemap *)(map + page_size - sizeof(struct fiemap));
}

static int fiemap(int fd, struct fiemap *fm, __u64 start, __u64 length,
		  __u32 flags, __u32 count)
{
	memset(fm, 0, sizeof(*fm));
	fm->fm_start = start;
	fm->fm_length = length;
	fm->fm_flags = flags;
	fm->fm_extent_count = count;
	return ioctl(fd, FS_IOC_FIEMAP, fm);
}

/* Map one extent per call the way userspace does with a small array. */
static int fiemap_walk(int fd, __u64 start, __u64 length,
		       struct fiemap_extent *extents, unsigned int max)
{
	char buf[sizeof(struct fiemap) + sizeof(struct fiemap_extent)];
	struct fiemap *fm = (struct fiemap *)buf;
	unsigned int nr = 0;
	__u64 next;

	while (nr < max) {
		if (fiemap(fd, fm, start, length, 0, 1))
			return -1;
		if (!fm->fm_mapped_extents)
			break;
		extents[nr++] = fm->fm_extents[0];
		if (fm->fm_extents[0].fe_flags & FIEMAP_EXTENT_LAST)
			break;
		next = fm->fm_extents[0].fe_logical + fm->fm_extents[0].fe_length;
		if (next <= start || next - start >= length)
			break;
		length -= next - start;
		start = next;
	}
	return nr;
}

FIXTURE_SETUP(fiemap)
{
	char path[] = "fiemap_test.XXXXXX";
	struct fiemap fm;
	struct stat st;
	char *buf;
	int ret;

	self->page_size = sysconf(_SC_PAGESIZE);
	self->fd = mkstemp(path);
	ASSERT_GE(self->fd, 0);
	ASSERT_EQ(unlink(path), 0);
	ASSERT_EQ(fstat(self->fd, &st), 0);

	/* A block of data, a hole of the same size, and so on. */
	buf = malloc(st.st_blksize);
	ASSERT_NE(buf, NULL);
	memset(buf, 'f', st.st_blksize);
	for (int i = 0; i < NR_EXTENTS; i++)
		ASSERT_EQ(pwrite(self->fd, buf, st.st_blksize,
				 (off_t)i * 2 * st.st_blksize), st.st_blksize);
	free(buf);
	ASSERT_EQ(fsync(self->fd), 0);

	ret = fiemap(self->fd, &fm, 0, FIEMAP_MAX_OFFSET, 0, 0);
	if (ret && (errno == EOPNOTSUPP || errno == ENOTTY)) {
		close(self->fd);
		SKIP(return, "FS_IOC_FIEMAP not supported by filesystem");
	}
	ASSERT_EQ(ret, 0);
	self->nr = fm.fm_mapped_extents;
	if (self->nr < NR_EXTENTS) {
		close(self->fd);
		SKIP(return, "filesystem maps the file with %u extents", self->nr);
	}

	self->ref = calloc(self->nr + NR_SPARE, sizeof(*self->ref));
	ASSERT_NE(self->ref, NULL);
	ASSERT_EQ(fiemap_walk(self->fd, 0, FIEMAP_MAX_OFFSET, self->ref,
			      self->nr + NR_SPARE), self->nr);
}

FIXTURE_TEARDOWN(fiemap)
{
	free(self->ref);
	close(self->fd);
}

/* Counting doesn't touch the extent array. */
TEST_F(fiemap, count)
{
	struct fiemap *fm;

	fm = fiemap_alloc(self->page_size, 0);
	ASSERT_NE(fm, NULL);
	ASSERT_EQ(fiemap(self->fd, fm, 0, FIEMAP_MAX_OFFSET, 0, 0), 0);
	ASSERT_EQ(fm->fm_mapped_extents, self->nr);
}

/* One call with a large array returns what the walk returns. */
TEST_F(fiemap, large_array)
{
	struct fiemap *fm;

	fm = fiemap_alloc(self->page_size, self->nr + NR_SPARE);
	ASSERT_NE(fm, NULL);
	ASSERT_EQ(fiemap(self->fd, fm, 0, FIEMAP_MAX_OFFSET, 0,
			 self->nr + NR_SPARE), 0);
	ASSERT_EQ(fm->fm_mapped_extents, self->nr);
	ASSERT_EQ(memcmp(fm->fm_extents, self->ref,
			 self->nr * sizeof(*self->ref)), 0);
	ASSERT_TRUE(fm->fm_extents[self->nr - 1].fe_flags & FIEMAP_EXTENT_LAST);
	for (unsigned int i = 1; i < self->nr; i++)
		ASSERT_GE(fm->fm_extents[i].fe_logical,
			  fm->fm_extents[i - 1].fe_logical +
			  fm->fm_extents[i - 1].fe_length);
}

/* Every array size up to the number of extents, each ending at the guard page. */
TEST_F(fiemap, array_sizes)
{
	struct fiemap *fm;
	char *end;

	fm = fiemap_alloc(self->page_size, self->nr);
	ASSERT_NE(fm, NULL);
	end = (char *)&fm->fm_extents[self->nr];

	for (unsigned int count = 1; count <= self->nr; count++) {
		fm = (struct fiemap *)(end - count * sizeof(struct fiemap_extent) -
				       sizeof(struct fiemap));
		ASSERT_EQ(fiemap(self->fd, fm, 0, FIEMAP_MAX_OFFSET, 0, count), 0);
		ASSERT_EQ(fm->fm_mapped_extents, count);
		ASSERT_EQ(memcmp(fm->fm_extents, self->ref,
				 count * sizeof(*self->ref)), 0);
		ASSERT_EQ(!!(fm->fm_extents[count - 1].fe_flags & FIEMAP_EXTENT_LAST),
			  count == self->nr);
	}
}

/* A range that starts and ends inside extents. */
TEST_F(fiemap, range)
{
	struct fiemap_extent *first = &self->ref[self->nr / 10];
	struct fiemap_extent *last = &self->ref[self->nr - self->nr / 10];
	__u64 start = first->fe_logical + 1;
	__u64 length = last->fe_logical + 1 - start;
	struct fiemap_extent *ref;
	struct fiemap *fm;
	int nr;

	ref = calloc(self->nr, sizeof(*ref));
	ASSERT_NE(ref, NULL);
	nr = fiemap_walk(self->fd, start, length, ref, self->nr);
	ASSERT_GT(nr, 1);

	fm = fiemap_alloc(self->page_size, self->nr);
	ASSERT_NE(fm, NULL);
	ASSERT_EQ(fiemap(self->fd, fm, start, length, 0, self->nr), 0);
	ASSERT_EQ(fm->fm_mapped_extents, nr);
	ASSERT_EQ(memcmp(fm->fm_extents, ref, nr * sizeof(*ref)), 0);
	free(ref);
}

/* FIEMAP_FLAG_SYNC is reported back and changes nothing for a clean file. */
TEST_F(fiemap, sync)
{
	struct fiemap *fm;

	fm = fiemap_alloc(self->page_size, self->nr);
	ASSERT_NE(fm, NULL);
	ASSERT_EQ(fiemap(self->fd, fm, 0, FIEMAP_MAX_OFFSET, FIEMAP_FLAG_SYNC,
			 self->nr), 0);
	ASSERT_EQ(fm->fm_flags, FIEMAP_FLAG_SYNC);
	ASSERT_EQ(fm->fm_mapped_extents, self->nr);
	ASSERT_EQ(memcmp(fm->fm_extents, self->ref,
			 self->nr * sizeof(*self->ref)), 0);
}

/* The array is shorter than fm_extent_count says. */
TEST_F(fiemap, short_array)
{
	struct fiemap *fm;

	fm = fiemap_alloc(self->page_size, NR_SPARE);
	ASSERT_NE(fm, NULL);
	ASSERT_EQ(fiemap(self->fd, fm, 0, FIEMAP_MAX_OFFSET, 0, self->nr), -1);
	ASSERT_EQ(errno, EFAULT);
}

/* The array can't be written to. */
TEST_F(fiemap, readonly_array)
{
	struct fiemap *fm;

	fm = fiemap_alloc_readonly(self->page_size, self->nr);
	ASSERT_NE(fm, NULL);
	ASSERT_EQ(fiemap(self->fd, fm, 0, FIEMAP_MAX_OFFSET, 0, self->nr), -1);
	ASSERT_EQ(errno, EFAULT);
}

/* The array is a mapping of the file that is being mapped. */
TEST_F(fiemap, array_in_file)
{
	size_t len = (self->nr + NR_SPARE) * sizeof(struct fiemap_extent);
	struct fiemap_extent *extents, *ref;
	struct fiemap *fm;
	struct stat st;
	off_t off;
	char *buf;
	int nr;

	/* Append the blocks for the array and drop them from the page cache. */
	ASSERT_EQ(fstat(self->fd, &st), 0);
	len = (len + self->page_size - 1) & ~(self->page_size - 1);
	len += self->page_size;
	off = (st.st_size + self->page_size - 1) & ~(self->page_size - 1);
	buf = calloc(1, len);
	ASSERT_NE(buf, NULL);
	ASSERT_EQ(pwrite(self->fd, buf, len, off), len);
	free(buf);
	ASSERT_EQ(fsync(self->fd), 0);
	ASSERT_EQ(posix_fadvise(self->fd, off, len, POSIX_FADV_DONTNEED), 0);

	ref = calloc(self->nr + NR_SPARE, sizeof(*ref));
	ASSERT_NE(ref, NULL);
	nr = fiemap_walk(self->fd, 0, off, ref, self->nr + NR_SPARE);
	ASSERT_GT(nr, 1);

	fm = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, self->fd, off);
	ASSERT_NE(fm, MAP_FAILED);
	extents = (struct fiemap_extent *)((char *)fm + self->page_size);
	fm = (struct fiemap *)((char *)extents - sizeof(*fm));

	ASSERT_EQ(fiemap(self->fd, fm, 0, off, 0, self->nr + NR_SPARE), 0);
	ASSERT_EQ(fm->fm_mapped_extents, nr);
	ASSERT_EQ(memcmp(extents, ref, nr * sizeof(*ref)), 0);
	free(ref);
}

TEST_HARNESS_MAIN
