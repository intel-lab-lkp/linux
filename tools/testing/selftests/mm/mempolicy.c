// SPDX-License-Identifier: GPL-2.0
/*
 * Basic testing for NUMA memory policies.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <linux/mempolicy.h>

#include "kselftest_harness.h"
#include "vm_util.h"

/* The largest MAX_NUMNODES the kernel can have */
#define MAX_NODES	1024
#define LONG_BITS	(8 * sizeof(unsigned long))
#define MASK_LONGS	(MAX_NODES / LONG_BITS)
/* The kernel reads one bit less than maxnode */
#define MAXNODE		(MAX_NODES + 1)

/* How many times interleaving goes around the nodes. */
#define ROUNDS		4

/* The system call wrappers return 0 or -errno. */
static long sys_set_mempolicy(int mode, const unsigned long *nmask,
			      unsigned long maxnode)
{
	return syscall(__NR_set_mempolicy, mode, nmask, maxnode) ? -errno : 0;
}

static long sys_mbind(void *start, unsigned long len, int mode,
		      const unsigned long *nmask, unsigned long maxnode,
		      unsigned int flags)
{
	return syscall(__NR_mbind, start, len, mode, nmask, maxnode, flags) ?
		-errno : 0;
}

static long sys_get_mempolicy(int *mode, unsigned long *nmask,
			      unsigned long maxnode, void *addr,
			      unsigned long flags)
{
	return syscall(__NR_get_mempolicy, mode, nmask, maxnode, addr, flags) ?
		-errno : 0;
}

static void set_node(unsigned long *mask, int node)
{
	mask[node / LONG_BITS] |= 1UL << (node % LONG_BITS);
}

static bool test_node(const unsigned long *mask, int node)
{
	return mask[node / LONG_BITS] & (1UL << (node % LONG_BITS));
}

/* The weight of node for weighted interleaving. */
static int il_weight(int node)
{
	char path[PATH_MAX];
	unsigned long weight;

	snprintf(path, sizeof(path),
		 "/sys/kernel/mm/mempolicy/weighted_interleave/node%d", node);
	if (read_num(path, &weight))
		return 1;
	return weight;
}

enum nodes {
	NO_NODES,	/* an empty nodemask */
	LAST_NODE,	/* the last node the task may allocate from */
	ALL_NODES,	/* all the nodes the task may allocate from */
};

FIXTURE(mempolicy)
{
	int nodes[MAX_NODES];		/* the nodes the task may allocate from */
	int nr_nodes;
	unsigned long mask[MASK_LONGS];	/* the nodemask of the policy */
	int expected[MAX_NODES];	/* pages per node, -1 for any number */
	int nr_pages;
	size_t page_size;
};

FIXTURE_VARIANT(mempolicy)
{
	int mode;	/* the mode, with any mode flags */
	enum nodes nodes;
	int shown;	/* the mode that get_mempolicy() reports */
};

#define POLICY(_name, _mode, _nodes, _shown)			\
	FIXTURE_VARIANT_ADD(mempolicy, _name) {			\
		.mode = _mode,					\
		.nodes = _nodes,				\
		.shown = _shown,				\
	}

POLICY(default,		MPOL_DEFAULT,		NO_NODES,  MPOL_DEFAULT);
POLICY(local,		MPOL_LOCAL,		NO_NODES,  MPOL_LOCAL);
POLICY(preferred,	MPOL_PREFERRED,		LAST_NODE, MPOL_PREFERRED);
POLICY(preferred_local,	MPOL_PREFERRED,		NO_NODES,  MPOL_LOCAL);
POLICY(preferred_many,	MPOL_PREFERRED_MANY,	LAST_NODE, MPOL_PREFERRED_MANY);
POLICY(bind,		MPOL_BIND,		LAST_NODE, MPOL_BIND);
POLICY(bind_static,	MPOL_BIND | MPOL_F_STATIC_NODES, LAST_NODE,
			MPOL_BIND | MPOL_F_STATIC_NODES);
POLICY(bind_relative,	MPOL_BIND | MPOL_F_RELATIVE_NODES, LAST_NODE,
			MPOL_BIND | MPOL_F_RELATIVE_NODES);
POLICY(bind_balancing,	MPOL_BIND | MPOL_F_NUMA_BALANCING, LAST_NODE,
			MPOL_BIND | MPOL_F_NUMA_BALANCING);
POLICY(interleave,	MPOL_INTERLEAVE,	ALL_NODES, MPOL_INTERLEAVE);
POLICY(weighted_interleave, MPOL_WEIGHTED_INTERLEAVE, ALL_NODES,
			MPOL_WEIGHTED_INTERLEAVE);

FIXTURE_SETUP(mempolicy)
{
	unsigned long allowed[MASK_LONGS] = {};
	int mode, last, i, n;
	long ret;

	ret = sys_get_mempolicy(&mode, allowed, MAXNODE, NULL,
				MPOL_F_MEMS_ALLOWED);
	if (ret == -ENOSYS)
		SKIP(return, "NUMA memory policies are not supported");
	ASSERT_EQ(ret, 0);
	for (n = 0; n < MAX_NODES; n++)
		if (test_node(allowed, n))
			self->nodes[self->nr_nodes++] = n;
	ASSERT_GT(self->nr_nodes, 0);
	last = self->nr_nodes - 1;

	/* A relative nodemask numbers the nodes the task may allocate from. */
	if (variant->nodes == LAST_NODE)
		set_node(self->mask, variant->mode & MPOL_F_RELATIVE_NODES ?
			 last : self->nodes[last]);
	else if (variant->nodes == ALL_NODES)
		for (i = 0; i < self->nr_nodes; i++)
			set_node(self->mask, self->nodes[i]);

	self->nr_pages = ROUNDS * self->nr_nodes;
	for (i = 0; i < self->nr_nodes; i++) {
		if (variant->nodes == NO_NODES)
			self->expected[i] = -1;
		else if (variant->nodes == LAST_NODE)
			self->expected[i] = i == last ? self->nr_pages : 0;
		else if (variant->mode == MPOL_WEIGHTED_INTERLEAVE)
			self->expected[i] = ROUNDS * il_weight(self->nodes[i]);
		else
			self->expected[i] = ROUNDS;
	}
	if (variant->nodes == ALL_NODES)
		for (self->nr_pages = 0, i = 0; i < self->nr_nodes; i++)
			self->nr_pages += self->expected[i];

	self->page_size = getpagesize();
}

FIXTURE_TEARDOWN(mempolicy)
{
}

/*
 * Check that get_mempolicy() reports mode and mask for the policy of addr,
 * or for the policy of the task if addr is NULL.
 */
static bool policy_ok(void *addr, int mode, const unsigned long *mask)
{
	unsigned long got[MASK_LONGS];
	int got_mode;
	long ret;

	ret = sys_get_mempolicy(&got_mode, got, MAXNODE, addr,
				addr ? MPOL_F_ADDR : 0);
	if (ret) {
		ksft_print_msg("get_mempolicy() failed: %s\n", strerror(-ret));
		return false;
	}
	if (got_mode != mode) {
		ksft_print_msg("Mode is %#x instead of %#x\n", got_mode, mode);
		return false;
	}
	if (memcmp(got, mask, sizeof(got))) {
		ksft_print_msg("Nodemask is %#lx... instead of %#lx...\n",
			       got[0], mask[0]);
		return false;
	}
	return true;
}

/*
 * Fault in the pages at mem, and check that they are on the nodes that the
 * policy picks.
 */
static bool pages_ok(FIXTURE_DATA(mempolicy) *self, char *mem)
{
	int count[MAX_NODES] = {};
	bool ok = true;
	int node, i, p;
	long ret;

	memset(mem, 1, self->nr_pages * self->page_size);
	for (p = 0; p < self->nr_pages; p++) {
		ret = sys_get_mempolicy(&node, NULL, 0, mem + p * self->page_size,
					MPOL_F_NODE | MPOL_F_ADDR);
		if (ret) {
			ksft_print_msg("get_mempolicy() failed: %s\n",
				       strerror(-ret));
			return false;
		}
		for (i = 0; i < self->nr_nodes && self->nodes[i] != node; i++)
			;
		if (i == self->nr_nodes) {
			ksft_print_msg("Page %d is on node %d\n", p, node);
			return false;
		}
		count[i]++;
	}
	for (i = 0; i < self->nr_nodes; i++) {
		if (self->expected[i] < 0 || count[i] == self->expected[i])
			continue;
		ksft_print_msg("Node %d has %d pages instead of %d\n",
			       self->nodes[i], count[i], self->expected[i]);
		ok = false;
	}
	return ok;
}

static char *map_pages(FIXTURE_DATA(mempolicy) *self)
{
	size_t len = self->nr_pages * self->page_size;
	char *mem;

	mem = mmap(NULL, len, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	/* Interleaving goes by folio, so keep to small ones. */
	if (mem != MAP_FAILED)
		madvise(mem, len, MADV_NOHUGEPAGE);
	return mem;
}

TEST_F(mempolicy, task_policy)
{
	char *mem;

	ASSERT_EQ(sys_set_mempolicy(variant->mode, self->mask, MAXNODE), 0);
	EXPECT_TRUE(policy_ok(NULL, variant->shown, self->mask));

	mem = map_pages(self);
	ASSERT_NE(mem, MAP_FAILED);
	EXPECT_TRUE(pages_ok(self, mem));
}

TEST_F(mempolicy, vma_policy)
{
	char *mem;

	mem = map_pages(self);
	ASSERT_NE(mem, MAP_FAILED);
	ASSERT_EQ(sys_mbind(mem, self->nr_pages * self->page_size,
			    variant->mode, self->mask, MAXNODE, 0), 0);
	EXPECT_TRUE(policy_ok(mem, variant->shown, self->mask));
	EXPECT_TRUE(pages_ok(self, mem));
}

TEST_F(mempolicy, fork)
{
	int status;
	char *mem;
	pid_t pid;

	mem = map_pages(self);
	ASSERT_NE(mem, MAP_FAILED);
	ASSERT_EQ(sys_set_mempolicy(variant->mode, self->mask, MAXNODE), 0);
	ASSERT_EQ(sys_mbind(mem, self->nr_pages * self->page_size,
			    variant->mode, self->mask, MAXNODE, 0), 0);

	pid = fork();
	ASSERT_GE(pid, 0);
	if (!pid)
		_exit(!(policy_ok(NULL, variant->shown, self->mask) &&
			policy_ok(mem, variant->shown, self->mask) &&
			pages_ok(self, mem)));

	ASSERT_EQ(waitpid(pid, &status, 0), pid);
	ASSERT_TRUE(WIFEXITED(status));
	EXPECT_EQ(WEXITSTATUS(status), 0);
}

TEST(invalid_arguments)
{
	unsigned long mask[MASK_LONGS] = {};
	size_t page_size = getpagesize();
	char *mem, *hole;
	int mode;

	if (sys_set_mempolicy(MPOL_DEFAULT, NULL, 0) == -ENOSYS)
		SKIP(return, "NUMA memory policies are not supported");

	mem = mmap(NULL, 2 * page_size, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	ASSERT_NE(mem, MAP_FAILED);
	hole = mem + page_size;
	ASSERT_EQ(munmap(hole, page_size), 0);

	/* Unknown modes, and mode flags that exclude each other. */
	EXPECT_EQ(sys_set_mempolicy(MPOL_MAX, NULL, 0), -EINVAL);
	EXPECT_EQ(sys_set_mempolicy(MPOL_BIND | MPOL_F_STATIC_NODES |
				    MPOL_F_RELATIVE_NODES, NULL, 0), -EINVAL);

	/* MPOL_BIND needs nodes, and MPOL_LOCAL takes none. */
	EXPECT_EQ(sys_set_mempolicy(MPOL_BIND, mask, MAXNODE), -EINVAL);
	set_node(mask, 0);
	EXPECT_EQ(sys_set_mempolicy(MPOL_LOCAL, mask, MAXNODE), -EINVAL);

	/* mbind() needs a page aligned range that is mapped. */
	EXPECT_EQ(sys_mbind(mem + 1, page_size, MPOL_LOCAL, NULL, 0, 0),
		  -EINVAL);
	EXPECT_EQ(sys_mbind(hole, page_size, MPOL_LOCAL, NULL, 0, 0), -EFAULT);

	/* An address needs MPOL_F_ADDR, and must be mapped. */
	EXPECT_EQ(sys_get_mempolicy(&mode, NULL, 0, mem, 0), -EINVAL);
	EXPECT_EQ(sys_get_mempolicy(&mode, NULL, 0, hole, MPOL_F_ADDR),
		  -EFAULT);

	munmap(mem, page_size);
}

TEST_HARNESS_MAIN
