// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#define __EXPORTED_HEADERS__

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <stdbool.h>

#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <linux/memfd.h>
#include <linux/udmabuf.h>
#include "kselftest.h"

#define TEST_PREFIX	"drivers/dma-buf/udmabuf"
#define NUM_PAGES       4
#define NUM_ENTRIES     4
#define MEMFD_SIZE      1024 /* in pages */

static unsigned int page_size;

static int create_memfd_with_seals(off64_t size, bool hpage)
{
	int memfd, ret;
	unsigned int flags = MFD_ALLOW_SEALING;

	if (hpage)
		flags |= MFD_HUGETLB;

	memfd = memfd_create("udmabuf-test", flags);
	if (memfd < 0) {
		ksft_print_msg("%s: [skip,no-memfd]\n", TEST_PREFIX);
		exit(KSFT_SKIP);
	}

	ret = fcntl(memfd, F_ADD_SEALS, F_SEAL_SHRINK);
	if (ret < 0) {
		ksft_print_msg("%s: [skip,fcntl-add-seals]\n", TEST_PREFIX);
		exit(KSFT_SKIP);
	}

	ret = ftruncate(memfd, size);
	if (ret == -1) {
		ksft_print_msg("%s: [FAIL,memfd-truncate]\n", TEST_PREFIX);
		exit(KSFT_FAIL);
	}

	return memfd;
}

static int create_udmabuf_list(int devfd, int memfd, off64_t memfd_size)
{
	struct udmabuf_create_list *list;
	int ubuf_fd, i;

	list = malloc(sizeof(struct udmabuf_create_list) +
		      sizeof(struct udmabuf_create_item) * NUM_ENTRIES);
	if (!list) {
		ksft_print_msg("%s: [FAIL, udmabuf-malloc]\n", TEST_PREFIX);
		exit(KSFT_FAIL);
	}

	for (i = 0; i < NUM_ENTRIES; i++) {
		list->list[i].memfd  = memfd;
		list->list[i].offset = i * (memfd_size / NUM_ENTRIES);
		list->list[i].size   = getpagesize() * NUM_PAGES;
	}

	list->count = NUM_ENTRIES;
	list->flags = UDMABUF_FLAGS_CLOEXEC;
	ubuf_fd = ioctl(devfd, UDMABUF_CREATE_LIST, list);
	free(list);
	if (ubuf_fd < 0) {
		ksft_print_msg("%s: [FAIL, udmabuf-create]\n", TEST_PREFIX);
		exit(KSFT_FAIL);
	}

	return ubuf_fd;
}

static void write_to_memfd(void *addr, off64_t size, char chr)
{
	int i;

	for (i = 0; i < size / page_size; i++) {
		*((char *)addr + (i * page_size)) = chr;
	}
}

static void *mmap_fd(int fd, off64_t size)
{
	void *addr;

	addr = mmap(NULL, size, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);
	if (addr == MAP_FAILED) {
		ksft_print_msg("%s: ubuf_fd mmap fail\n", TEST_PREFIX);
		exit(KSFT_FAIL);
	}

	return addr;
}

static int compare_chunks(void *addr1, void *addr2, off64_t memfd_size)
{
	off64_t off;
	int i = 0, j, k = 0, ret = 0;
	char char1, char2;

	while (i < NUM_ENTRIES) {
		off = i * (memfd_size / NUM_ENTRIES);
		for (j = 0; j < NUM_PAGES; j++, k++) {
			char1 = *((char *)addr1 + off + (j * getpagesize()));
			char2 = *((char *)addr2 + (k * getpagesize()));
			if (char1 != char2) {
				ret = -1;
				goto err;
			}
		}
		i++;
	}
err:
	munmap(addr1, memfd_size);
	munmap(addr2, NUM_ENTRIES * NUM_PAGES * getpagesize());
	return ret;
}

#define HPAGE_SIZE	(2UL << 20)
#define HUGE_BUF_SIZE	(32 * HPAGE_SIZE)

/* Check that @len bytes mapped at @addr match @mem at @off */
static bool check_huge_mapping(char *addr, char *mem, off_t off, size_t len)
{
	size_t i;

	for (i = 0; i < len; i += getpagesize()) {
		if (addr[i] != mem[off + i])
			return false;
	}
	return true;
}

/* Check that @len bytes of @buf at @off read back what was written to @mem */
static bool check_huge_range(int buf, char *mem, off_t off, size_t len)
{
	char *addr;
	bool ok;

	addr = mmap(NULL, len, PROT_READ, MAP_SHARED, buf, off);
	if (addr == MAP_FAILED)
		return false;

	ok = check_huge_mapping(addr, mem, off, len);
	munmap(addr, len);
	return ok;
}

/*
 * Map a udmabuf backed by 2MB huge pages, which can be mapped with PMDs, and
 * read it back from a PMD-aligned address, a sub-range at an unaligned offset
 * and a forked child that inherits the mapping.
 */
static void test_huge_mapping(int devfd)
{
	struct udmabuf_create create = {};
	int memfd, buf, status;
	bool thp, aligned, ok;
	char *mem, *addr;
	pid_t pid;
	size_t i;

	memfd = create_memfd_with_seals(HUGE_BUF_SIZE, true);
	mem = mmap_fd(memfd, HUGE_BUF_SIZE);
	/* Give each huge page its own pattern */
	for (i = 0; i < HUGE_BUF_SIZE; i += getpagesize())
		mem[i] = (char)(i / getpagesize() + i / HPAGE_SIZE);

	create.memfd = memfd;
	create.size = HUGE_BUF_SIZE;
	buf = ioctl(devfd, UDMABUF_CREATE, &create);
	if (buf < 0) {
		ksft_test_result_fail("%s: [FAIL,test-8]\n", TEST_PREFIX);
		ksft_test_result_skip("%s: [SKIP,test-9]\n", TEST_PREFIX);
		goto out;
	}

	/* The address is only aligned for 64-bit tasks with THP support */
	thp = sizeof(long) == 8 &&
	      !access("/sys/kernel/mm/transparent_hugepage", F_OK);
	addr = mmap(NULL, HUGE_BUF_SIZE, PROT_READ, MAP_SHARED, buf, 0);
	aligned = addr != MAP_FAILED &&
		  (!thp || !((unsigned long)addr % HPAGE_SIZE));
	ok = aligned && check_huge_mapping(addr, mem, 0, HUGE_BUF_SIZE);
	if (ok)
		ksft_test_result_pass("%s: [PASS,test-8]\n", TEST_PREFIX);
	else
		ksft_test_result_fail("%s: [FAIL,test-8]\n", TEST_PREFIX);

	ok = check_huge_range(buf, mem, HPAGE_SIZE + getpagesize(),
			      5 * HPAGE_SIZE + 3 * getpagesize());
	pid = addr == MAP_FAILED ? -1 : fork();
	if (!pid)
		_exit(check_huge_mapping(addr, mem, 0, HUGE_BUF_SIZE) ? 0 : 1);
	if (pid < 0 || waitpid(pid, &status, 0) != pid ||
	    !WIFEXITED(status) || WEXITSTATUS(status))
		ok = false;
	if (addr != MAP_FAILED)
		munmap(addr, HUGE_BUF_SIZE);
	if (ok)
		ksft_test_result_pass("%s: [PASS,test-9]\n", TEST_PREFIX);
	else
		ksft_test_result_fail("%s: [FAIL,test-9]\n", TEST_PREFIX);

	close(buf);
out:
	munmap(mem, HUGE_BUF_SIZE);
	close(memfd);
}

int main(int argc, char *argv[])
{
	struct udmabuf_create create;
	int devfd, memfd, buf, ret;
	off64_t size;
	void *addr1, *addr2;

	ksft_print_header();
	ksft_set_plan(9);

	devfd = open("/dev/udmabuf", O_RDWR);
	if (devfd < 0) {
		ksft_print_msg(
			"%s: [skip,no-udmabuf: Unable to access DMA buffer device file]\n",
			TEST_PREFIX);
		exit(KSFT_SKIP);
	}

	memfd = memfd_create("udmabuf-test", MFD_ALLOW_SEALING);
	if (memfd < 0) {
		ksft_print_msg("%s: [skip,no-memfd]\n", TEST_PREFIX);
		exit(KSFT_SKIP);
	}

	ret = fcntl(memfd, F_ADD_SEALS, F_SEAL_SHRINK);
	if (ret < 0) {
		ksft_print_msg("%s: [skip,fcntl-add-seals]\n", TEST_PREFIX);
		exit(KSFT_SKIP);
	}

	size = getpagesize() * NUM_PAGES;
	ret = ftruncate(memfd, size);
	if (ret == -1) {
		ksft_print_msg("%s: [FAIL,memfd-truncate]\n", TEST_PREFIX);
		exit(KSFT_FAIL);
	}

	memset(&create, 0, sizeof(create));

	/* should fail (offset not page aligned) */
	create.memfd  = memfd;
	create.offset = getpagesize()/2;
	create.size   = getpagesize();
	buf = ioctl(devfd, UDMABUF_CREATE, &create);
	if (buf >= 0)
		ksft_test_result_fail("%s: [FAIL,test-1]\n", TEST_PREFIX);
	else
		ksft_test_result_pass("%s: [PASS,test-1]\n", TEST_PREFIX);

	/* should fail (size not multiple of page) */
	create.memfd  = memfd;
	create.offset = 0;
	create.size   = getpagesize()/2;
	buf = ioctl(devfd, UDMABUF_CREATE, &create);
	if (buf >= 0)
		ksft_test_result_fail("%s: [FAIL,test-2]\n", TEST_PREFIX);
	else
		ksft_test_result_pass("%s: [PASS,test-2]\n", TEST_PREFIX);

	/* should fail (not memfd) */
	create.memfd  = 0; /* stdin */
	create.offset = 0;
	create.size   = size;
	buf = ioctl(devfd, UDMABUF_CREATE, &create);
	if (buf >= 0)
		ksft_test_result_fail("%s: [FAIL,test-3]\n", TEST_PREFIX);
	else
		ksft_test_result_pass("%s: [PASS,test-3]\n", TEST_PREFIX);

	/* should work */
	page_size = getpagesize();
	addr1 = mmap_fd(memfd, size);
	write_to_memfd(addr1, size, 'a');
	create.memfd  = memfd;
	create.offset = 0;
	create.size   = size;
	buf = ioctl(devfd, UDMABUF_CREATE, &create);
	if (buf < 0)
		ksft_test_result_fail("%s: [FAIL,test-4]\n", TEST_PREFIX);
	else
		ksft_test_result_pass("%s: [PASS,test-4]\n", TEST_PREFIX);

	munmap(addr1, size);
	close(buf);
	close(memfd);

	/* should work (migration of 4k size pages)*/
	size = MEMFD_SIZE * page_size;
	memfd = create_memfd_with_seals(size, false);
	addr1 = mmap_fd(memfd, size);
	write_to_memfd(addr1, size, 'a');
	buf = create_udmabuf_list(devfd, memfd, size);
	addr2 = mmap_fd(buf, NUM_PAGES * NUM_ENTRIES * getpagesize());
	write_to_memfd(addr1, size, 'b');
	ret = compare_chunks(addr1, addr2, size);
	if (ret < 0)
		ksft_test_result_fail("%s: [FAIL,test-5]\n", TEST_PREFIX);
	else
		ksft_test_result_pass("%s: [PASS,test-5]\n", TEST_PREFIX);

	close(buf);
	close(memfd);

	/* should work (migration of 2MB size huge pages)*/
	page_size = getpagesize() * 512; /* 2 MB */
	size = MEMFD_SIZE * page_size;
	memfd = create_memfd_with_seals(size, true);
	addr1 = mmap_fd(memfd, size);
	write_to_memfd(addr1, size, 'a');
	buf = create_udmabuf_list(devfd, memfd, size);
	addr2 = mmap_fd(buf, NUM_PAGES * NUM_ENTRIES * getpagesize());
	write_to_memfd(addr1, size, 'b');
	ret = compare_chunks(addr1, addr2, size);
	if (ret < 0)
		ksft_test_result_fail("%s: [FAIL,test-6]\n", TEST_PREFIX);
	else
		ksft_test_result_pass("%s: [PASS,test-6]\n", TEST_PREFIX);

	close(buf);
	close(memfd);

	/* same test as above but we pin first before writing to memfd */
	page_size = getpagesize() * 512; /* 2 MB */
	size = MEMFD_SIZE * page_size;
	memfd = create_memfd_with_seals(size, true);
	buf = create_udmabuf_list(devfd, memfd, size);
	addr2 = mmap_fd(buf, NUM_PAGES * NUM_ENTRIES * getpagesize());
	addr1 = mmap_fd(memfd, size);
	write_to_memfd(addr1, size, 'a');
	write_to_memfd(addr1, size, 'b');
	ret = compare_chunks(addr1, addr2, size);
	if (ret < 0)
		ksft_test_result_fail("%s: [FAIL,test-7]\n", TEST_PREFIX);
	else
		ksft_test_result_pass("%s: [PASS,test-7]\n", TEST_PREFIX);

	close(buf);
	close(memfd);

	test_huge_mapping(devfd);
	close(devfd);

	ksft_print_msg("%s: ok\n", TEST_PREFIX);
	ksft_print_cnts();

	return 0;
}
