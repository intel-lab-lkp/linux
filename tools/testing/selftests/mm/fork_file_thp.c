// SPDX-License-Identifier: GPL-2.0
/*
 * fork() must copy the PMDs that map file THPs in a VMA whose page tables it
 * copies, so that the child finds them mapped without faulting.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <sched.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/wait.h>

#include "kselftest_harness.h"
#include "vm_util.h"

FIXTURE(fork_file_thp)
{
	size_t pmdsize;
	size_t size;
	char *mem;
};

FIXTURE_SETUP(fork_file_thp)
{
	int fd;

	self->pmdsize = pmd_psize();
	if (!self->pmdsize)
		SKIP(return, "Transparent Hugepages not available\n");
	self->size = 2 * self->pmdsize;

	/* A private tmpfs leaves the host's THP settings and mounts alone. */
	if (unshare(CLONE_NEWNS) ||
	    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) ||
	    mount("tmpfs", "/tmp", "tmpfs", 0, "huge=always"))
		SKIP(return, "Cannot mount tmpfs with huge=always\n");

	fd = open("/tmp/fork_file_thp", O_RDWR | O_CREAT | O_EXCL, 0600);
	ASSERT_GE(fd, 0);
	ASSERT_EQ(ftruncate(fd, self->size), 0);
	self->mem = mmap(NULL, self->size, PROT_READ | PROT_WRITE, MAP_PRIVATE,
			 fd, 0);
	ASSERT_NE(self->mem, MAP_FAILED);
	close(fd);

	FORCE_READ(self->mem[0]);
	/* The CoW gives the VMA an anon_vma, so fork copies its page tables. */
	self->mem[self->size - 1] = 1;

	if (!check_huge_file(self->mem, self->pmdsize, 1, self->pmdsize))
		SKIP(return, "No PMD-mapped THP\n");
}

FIXTURE_TEARDOWN(fork_file_thp)
{
	munmap(self->mem, self->size);
}

TEST_F(fork_file_thp, child_has_pmd)
{
	int status;
	pid_t pid;

	pid = fork();
	ASSERT_GE(pid, 0);
	if (!pid)
		_exit(!check_huge_file(self->mem, self->pmdsize, 1,
				       self->pmdsize));

	ASSERT_EQ(waitpid(pid, &status, 0), pid);
	ASSERT_TRUE(WIFEXITED(status));
	/* Reclaim or migration may have taken the PMD from both processes. */
	if (WEXITSTATUS(status) &&
	    !check_huge_file(self->mem, self->pmdsize, 1, self->pmdsize))
		SKIP(return, "PMD lost while the test ran\n");
	ASSERT_EQ(WEXITSTATUS(status), 0);
}

TEST_HARNESS_MAIN
