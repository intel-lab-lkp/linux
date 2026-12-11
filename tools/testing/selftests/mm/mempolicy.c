// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <linux/mempolicy.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "../kselftest_harness.h"

#define BITS_PER_LONG (sizeof(unsigned long) * CHAR_BIT)

FIXTURE(mempolicy)
{
	unsigned long page_size;
	unsigned long *mask;
};

FIXTURE_SETUP(mempolicy)
{
	int ret;

	self->page_size = sysconf(_SC_PAGESIZE);
	self->mask = mmap(NULL, self->page_size * 2, PROT_READ | PROT_WRITE,
			  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	ASSERT_NE(MAP_FAILED, self->mask);
	ASSERT_EQ(0, mprotect((char *)self->mask + self->page_size,
			      self->page_size, PROT_NONE));

	ret = syscall(SYS_set_mempolicy, MPOL_LOCAL, self->mask, 2);
	if (ret && (errno == ENOSYS || errno == EPERM))
		SKIP(return, "NUMA policy syscalls unavailable");
	ASSERT_EQ(0, ret);
}

FIXTURE_TEARDOWN(mempolicy)
{
	munmap(self->mask, self->page_size * 2);
}

TEST_F(mempolicy, input_padding)
{
	unsigned long bits, limit = self->page_size * CHAR_BIT;

	/* The input ABI uses maxnode - 1 significant bits. */
	for (bits = 1; bits < limit; bits++) {
		self->mask[bits / BITS_PER_LONG] =
			1UL << (bits % BITS_PER_LONG);
		ASSERT_EQ(0, syscall(SYS_set_mempolicy, MPOL_LOCAL,
				     self->mask, bits + 1)) {
			TH_LOG("padding at bit %lu was not ignored", bits);
		}
		self->mask[bits / BITS_PER_LONG] = 0;
	}
}

TEST_F(mempolicy, input_significant_bits)
{
	unsigned long bit, bits, limit = self->page_size * CHAR_BIT;

	/* MPOL_LOCAL rejects every nonempty mask, supported nodes or not. */
	for (bit = 0; bit < limit - 64; bit++) {
		bits = (bit / 64 + 1) * 64 + 1;
		self->mask[bit / BITS_PER_LONG] =
			1UL << (bit % BITS_PER_LONG);
		errno = 0;
		ASSERT_EQ(-1, syscall(SYS_set_mempolicy, MPOL_LOCAL,
				      self->mask, bits + 1)) {
			TH_LOG("significant bit %lu was ignored", bit);
		}
		ASSERT_EQ(EINVAL, errno);
		self->mask[bit / BITS_PER_LONG] = 0;
	}
}

TEST_F(mempolicy, input_guard_page)
{
	unsigned long words, *mask;
	char *end = (char *)self->mask + self->page_size;

	/* Also exercise an odd number of compat words in a 32-bit build. */
	for (words = 1; words <= self->page_size / sizeof(long); words += 2) {
		mask = (unsigned long *)end - words;
		ASSERT_EQ(0, syscall(SYS_set_mempolicy, MPOL_LOCAL, mask,
				     words * BITS_PER_LONG + 1)) {
			TH_LOG("read beyond %lu words", words);
		}
	}
}

TEST_F(mempolicy, output_bounds)
{
	unsigned long limit = self->page_size * CHAR_BIT;
	unsigned long invalid[] = { limit + 2, ULONG_MAX - 61, ULONG_MAX };
	unsigned int i;

	memset(self->mask, 0xff, self->page_size);
	ASSERT_EQ(0, syscall(SYS_get_mempolicy, NULL, self->mask,
			     limit + 1, NULL, 0));
	for (i = 0; i < self->page_size / sizeof(long); i++)
		ASSERT_EQ(0UL, self->mask[i]);

	for (i = 0; i < ARRAY_SIZE(invalid); i++) {
		errno = 0;
		ASSERT_EQ(-1, syscall(SYS_get_mempolicy, NULL, self->mask,
				      invalid[i], NULL, 0));
		ASSERT_EQ(EINVAL, errno);
	}
}

TEST_HARNESS_MAIN
