// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/netdevice.h>
#include "macb.h"

struct macb_sram_segments_case {
	unsigned int num_queues, num_segments;
};

static void macb_sram_segments_test(struct kunit *test)
{
	const struct macb_sram_segments_case *p = test->param_value;
	u32 val = gem_sram_distribute_segments(p->num_queues, p->num_segments);
	unsigned int i, sum_segments = 0, max_assigned_segments;
	unsigned int num_queues = min(p->num_queues, p->num_segments);

	for (i = 0; i < num_queues; i++) {
		unsigned int q_segments = field_get(GEM_TXQSEGALLOC_MASK(i),
						    val);

		q_segments = 1U << q_segments;
		sum_segments += q_segments;
		KUNIT_ASSERT_GT_MSG(test, q_segments, 0, "queue %d, val %#x",
				    i, val);
	}

	for (i = num_queues; i < MACB_MAX_QUEUES; i++) {
		unsigned int pow = field_get(GEM_TXQSEGALLOC_MASK(i), val);

		KUNIT_ASSERT_EQ_MSG(test, pow, 0, "queue %d, val %#x", i, val);
	}

	max_assigned_segments = min(p->num_segments,
				    MACB_MAX_QUEUES * num_queues);
	KUNIT_ASSERT_EQ_MSG(test, sum_segments, max_assigned_segments,
			    "val %#x", val);
}

struct macb_sram_segments_case macb_sram_segments_cases[] = {
	/* num_segments can only be powers of two. */
	{ .num_queues = 4,  .num_segments = 2 },
	{ .num_queues = 1,  .num_segments = 16 },
	{ .num_queues = 4,  .num_segments = 16 },
	{ .num_queues = 5,  .num_segments = 16 },
	{ .num_queues = 1,  .num_segments = 128 },
	{ .num_queues = 8,  .num_segments = 128 },
};

static void macb_sram_segments_case_desc(struct macb_sram_segments_case *t,
					 char *desc)
{
	u32 val = gem_sram_distribute_segments(t->num_queues, t->num_segments);

	snprintf(desc, KUNIT_PARAM_DESC_SIZE,
		 "num_queues=%d num_segments=%d TXQSEGALLOC=%#x",
		 t->num_queues, t->num_segments, val);
}

KUNIT_ARRAY_PARAM(macb_sram_segments,
		  macb_sram_segments_cases,
		  macb_sram_segments_case_desc);

static struct kunit_case macb_test_cases[] = {
	KUNIT_CASE_PARAM(macb_sram_segments_test,
			 macb_sram_segments_gen_params),
	{}
};

static struct kunit_suite macb_test_suite = {
	.name = "macb",
	.test_cases = macb_test_cases,
};

kunit_test_suite(macb_test_suite);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Cadence MACB/GEM Ethernet driver kunit tests");
MODULE_AUTHOR("Théo Lebrun");
