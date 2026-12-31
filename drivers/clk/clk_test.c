// SPDX-License-Identifier: GPL-2.0
/*
 * Kunit tests for clk framework
 */
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/clk/clk-conf.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/units.h>

/* Needed for clk_hw_get_clk() */
#include "clk.h"

#include <kunit/clk.h>
#include <kunit/device.h>
#include <kunit/of.h>
#include <kunit/platform_device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>

#include "kunit_clk_assigned_rates.h"
#include "clk_parent_data_test.h"

static const struct clk_ops empty_clk_ops = { };

#define DUMMY_CLOCK_INIT_RATE		(42 * HZ_PER_MHZ)
#define DUMMY_CLOCK_RATE_1		(142 * HZ_PER_MHZ)
#define DUMMY_CLOCK_RATE_2		(242 * HZ_PER_MHZ)

struct clk_dummy_context {
	struct clk_hw hw;
	unsigned long rate;
	struct clk_spread_spectrum sscs;
	bool ignore_set_rate;
};

static unsigned long clk_dummy_recalc_rate(struct clk_hw *hw,
					   unsigned long parent_rate)
{
	struct clk_dummy_context *ctx =
		container_of(hw, struct clk_dummy_context, hw);

	return ctx->rate;
}

static int clk_dummy_determine_rate(struct clk_hw *hw,
				    struct clk_rate_request *req)
{
	/* Just return the same rate without modifying it */
	return 0;
}

static int clk_dummy_maximize_rate(struct clk_hw *hw,
				   struct clk_rate_request *req)
{
	/*
	 * If there's a maximum set, always run the clock at the maximum
	 * allowed.
	 */
	if (req->max_rate < ULONG_MAX)
		req->rate = req->max_rate;

	return 0;
}

static int clk_dummy_minimize_rate(struct clk_hw *hw,
				   struct clk_rate_request *req)
{
	/*
	 * If there's a minimum set, always run the clock at the minimum
	 * allowed.
	 */
	if (req->min_rate > 0)
		req->rate = req->min_rate;

	return 0;
}

static int clk_dummy_set_rate(struct clk_hw *hw,
			      unsigned long rate,
			      unsigned long parent_rate)
{
	struct clk_dummy_context *ctx =
		container_of(hw, struct clk_dummy_context, hw);

	if (!ctx->ignore_set_rate)
		ctx->rate = rate;
	return 0;
}

static int clk_dummy_set_spread_spectrum(struct clk_hw *hw,
					 const struct clk_spread_spectrum *ss_conf)
{
	struct clk_dummy_context *ctx =
		container_of(hw, struct clk_dummy_context, hw);

	ctx->sscs = *ss_conf;

	return 0;
}

static int clk_dummy_single_set_parent(struct clk_hw *hw, u8 index)
{
	if (index >= clk_hw_get_num_parents(hw))
		return -EINVAL;

	return 0;
}

static u8 clk_dummy_single_get_parent(struct clk_hw *hw)
{
	return 0;
}

static const struct clk_ops clk_dummy_rate_ops = {
	.recalc_rate = clk_dummy_recalc_rate,
	.determine_rate = clk_dummy_determine_rate,
	.set_rate = clk_dummy_set_rate,
	.set_spread_spectrum = clk_dummy_set_spread_spectrum,
};

static const struct clk_ops clk_dummy_maximize_rate_ops = {
	.recalc_rate = clk_dummy_recalc_rate,
	.determine_rate = clk_dummy_maximize_rate,
	.set_rate = clk_dummy_set_rate,
	.set_spread_spectrum = clk_dummy_set_spread_spectrum,
};

static const struct clk_ops clk_dummy_minimize_rate_ops = {
	.recalc_rate = clk_dummy_recalc_rate,
	.determine_rate = clk_dummy_minimize_rate,
	.set_rate = clk_dummy_set_rate,
	.set_spread_spectrum = clk_dummy_set_spread_spectrum,
};

static const struct clk_ops clk_dummy_single_parent_ops = {
	/*
	 * FIXME: Even though we should probably be able to use
	 * __clk_mux_determine_rate() here, if we use it and call
	 * clk_round_rate() or clk_set_rate() with a rate lower than
	 * what all the parents can provide, it will return -EINVAL.
	 *
	 * This is due to the fact that it has the undocumented
	 * behaviour to always pick up the closest rate higher than the
	 * requested rate. If we get something lower, it thus considers
	 * that it's not acceptable and will return an error.
	 *
	 * It's somewhat inconsistent and creates a weird threshold
	 * between rates above the parent rate which would be rounded to
	 * what the parent can provide, but rates below will simply
	 * return an error.
	 */
	.determine_rate = __clk_mux_determine_rate_closest,
	.set_parent = clk_dummy_single_set_parent,
	.get_parent = clk_dummy_single_get_parent,
};

struct clk_multiple_parent_ctx {
	struct clk_dummy_context parents_ctx[2];
	struct clk_hw hw;
	u8 current_parent;
	bool fail_set_parent;
};

static int clk_multiple_parents_mux_set_parent(struct clk_hw *hw, u8 index)
{
	struct clk_multiple_parent_ctx *ctx =
		container_of(hw, struct clk_multiple_parent_ctx, hw);

	if (index >= clk_hw_get_num_parents(hw))
		return -EINVAL;

	if (ctx->fail_set_parent)
		return -EIO;

	ctx->current_parent = index;

	return 0;
}

static u8 clk_multiple_parents_mux_get_parent(struct clk_hw *hw)
{
	struct clk_multiple_parent_ctx *ctx =
		container_of(hw, struct clk_multiple_parent_ctx, hw);

	return ctx->current_parent;
}

static const struct clk_ops clk_multiple_parents_mux_ops = {
	.get_parent = clk_multiple_parents_mux_get_parent,
	.set_parent = clk_multiple_parents_mux_set_parent,
	.determine_rate = __clk_mux_determine_rate_closest,
};

static const struct clk_ops clk_multiple_parents_no_reparent_mux_ops = {
	.determine_rate = clk_hw_determine_rate_no_reparent,
	.get_parent = clk_multiple_parents_mux_get_parent,
	.set_parent = clk_multiple_parents_mux_set_parent,
};

static int clk_test_init_with_ops(struct kunit *test, const struct clk_ops *ops)
{
	struct clk_dummy_context *ctx;
	struct clk_init_data init = { };
	int ret;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	ctx->rate = DUMMY_CLOCK_INIT_RATE;
	test->priv = ctx;

	init.name = "test_dummy_rate";
	init.ops = ops;
	ctx->hw.init = &init;

	ret = clk_hw_register(NULL, &ctx->hw);
	if (ret)
		return ret;

	return 0;
}

static int clk_test_init(struct kunit *test)
{
	return clk_test_init_with_ops(test, &clk_dummy_rate_ops);
}

static int clk_maximize_test_init(struct kunit *test)
{
	return clk_test_init_with_ops(test, &clk_dummy_maximize_rate_ops);
}

static int clk_minimize_test_init(struct kunit *test)
{
	return clk_test_init_with_ops(test, &clk_dummy_minimize_rate_ops);
}

static void clk_test_exit(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;

	clk_hw_unregister(&ctx->hw);
}

/*
 * Test that the actual rate matches what is returned by clk_get_rate()
 */
static void clk_test_get_rate(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	unsigned long rate;

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, ctx->rate);

	clk_put(clk);
}

/*
 * Test that, after a call to clk_set_rate(), the rate returned by
 * clk_get_rate() matches.
 *
 * This assumes that clk_ops.determine_rate won't modify the requested rate,
 * which is our case in clk_dummy_rate_ops.
 */
static void clk_test_set_get_rate(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	unsigned long rate;

	KUNIT_ASSERT_EQ(test,
			clk_set_rate(clk, DUMMY_CLOCK_RATE_1),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_RATE_1);

	clk_put(clk);
}

/*
 * Test that, after several calls to clk_set_rate(), the rate returned
 * by clk_get_rate() matches the last one.
 *
 * This assumes that clk_ops.determine_rate won't modify the requested rate,
 * which is our case in clk_dummy_rate_ops.
 */
static void clk_test_set_set_get_rate(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	unsigned long rate;

	KUNIT_ASSERT_EQ(test,
			clk_set_rate(clk, DUMMY_CLOCK_RATE_1),
			0);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate(clk, DUMMY_CLOCK_RATE_2),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_RATE_2);

	clk_put(clk);
}

/*
 * Test that clk_round_rate and clk_set_rate are consistent and will
 * return the same frequency.
 */
static void clk_test_round_set_get_rate(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	unsigned long set_rate;
	long rounded_rate;

	rounded_rate = clk_round_rate(clk, DUMMY_CLOCK_RATE_1);
	KUNIT_ASSERT_GT(test, rounded_rate, 0);
	KUNIT_EXPECT_EQ(test, rounded_rate, DUMMY_CLOCK_RATE_1);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate(clk, DUMMY_CLOCK_RATE_1),
			0);

	set_rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, set_rate, 0);
	KUNIT_EXPECT_EQ(test, rounded_rate, set_rate);

	clk_put(clk);
}

static struct kunit_case clk_test_cases[] = {
	KUNIT_CASE(clk_test_get_rate),
	KUNIT_CASE(clk_test_set_get_rate),
	KUNIT_CASE(clk_test_set_set_get_rate),
	KUNIT_CASE(clk_test_round_set_get_rate),
	{}
};

/*
 * Test suite for a basic rate clock, without any parent.
 *
 * These tests exercise the rate API with simple scenarios
 */
static struct kunit_suite clk_test_suite = {
	.name = "clk-test",
	.init = clk_test_init,
	.exit = clk_test_exit,
	.test_cases = clk_test_cases,
};

static int clk_uncached_test_init(struct kunit *test)
{
	struct clk_dummy_context *ctx;
	int ret;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	test->priv = ctx;

	ctx->rate = DUMMY_CLOCK_INIT_RATE;
	ctx->hw.init = CLK_HW_INIT_NO_PARENT("test-clk",
					     &clk_dummy_rate_ops,
					     CLK_GET_RATE_NOCACHE);

	ret = clk_hw_register(NULL, &ctx->hw);
	if (ret)
		return ret;

	return 0;
}

/*
 * Test that for an uncached clock, the clock framework doesn't cache
 * the rate and clk_get_rate() will return the underlying clock rate
 * even if it changed.
 */
static void clk_test_uncached_get_rate(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	unsigned long rate;

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_INIT_RATE);

	/* We change the rate behind the clock framework's back */
	ctx->rate = DUMMY_CLOCK_RATE_1;
	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_RATE_1);

	clk_put(clk);
}

/*
 * Test that for an uncached clock, clk_set_rate_range() will work
 * properly if the rate hasn't changed.
 */
static void clk_test_uncached_set_range(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	unsigned long rate;

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(clk,
					   DUMMY_CLOCK_RATE_1,
					   DUMMY_CLOCK_RATE_2),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_GE(test, rate, DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_LE(test, rate, DUMMY_CLOCK_RATE_2);

	clk_put(clk);
}

/*
 * Test that for an uncached clock, clk_set_rate_range() will work
 * properly if the rate has changed in hardware.
 *
 * In this case, it means that if the rate wasn't initially in the range
 * we're trying to set, but got changed at some point into the range
 * without the kernel knowing about it, its rate shouldn't be affected.
 */
static void clk_test_uncached_updated_rate_set_range(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	unsigned long rate;

	/* We change the rate behind the clock framework's back */
	ctx->rate = DUMMY_CLOCK_RATE_1 + 1000;
	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(clk,
					   DUMMY_CLOCK_RATE_1,
					   DUMMY_CLOCK_RATE_2),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_RATE_1 + 1000);

	clk_put(clk);
}

static struct kunit_case clk_uncached_test_cases[] = {
	KUNIT_CASE(clk_test_uncached_get_rate),
	KUNIT_CASE(clk_test_uncached_set_range),
	KUNIT_CASE(clk_test_uncached_updated_rate_set_range),
	{}
};

/*
 * Test suite for a basic, uncached, rate clock, without any parent.
 *
 * These tests exercise the rate API with simple scenarios
 */
static struct kunit_suite clk_uncached_test_suite = {
	.name = "clk-uncached-test",
	.init = clk_uncached_test_init,
	.exit = clk_test_exit,
	.test_cases = clk_uncached_test_cases,
};

static int
clk_multiple_parents_mux_test_init(struct kunit *test)
{
	struct clk_multiple_parent_ctx *ctx;
	const char *parents[2] = { "parent-0", "parent-1"};
	int ret;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	test->priv = ctx;

	ctx->parents_ctx[0].hw.init = CLK_HW_INIT_NO_PARENT("parent-0",
							    &clk_dummy_rate_ops,
							    0);
	ctx->parents_ctx[0].rate = DUMMY_CLOCK_RATE_1;
	ret = clk_hw_register_kunit(test, NULL, &ctx->parents_ctx[0].hw);
	if (ret)
		return ret;

	ctx->parents_ctx[1].hw.init = CLK_HW_INIT_NO_PARENT("parent-1",
							    &clk_dummy_rate_ops,
							    0);
	ctx->parents_ctx[1].rate = DUMMY_CLOCK_RATE_2;
	ret = clk_hw_register_kunit(test, NULL, &ctx->parents_ctx[1].hw);
	if (ret)
		return ret;

	ctx->current_parent = 0;
	ctx->hw.init = CLK_HW_INIT_PARENTS("test-mux", parents,
					   &clk_multiple_parents_mux_ops,
					   CLK_SET_RATE_PARENT);
	ret = clk_hw_register_kunit(test, NULL, &ctx->hw);
	if (ret)
		return ret;

	return 0;
}

/*
 * Test that for a clock with multiple parents, clk_get_parent()
 * actually returns the current one.
 */
static void
clk_test_multiple_parents_mux_get_parent(struct kunit *test)
{
	struct clk_multiple_parent_ctx *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	struct clk *parent = clk_hw_get_clk(&ctx->parents_ctx[0].hw, NULL);

	KUNIT_EXPECT_TRUE(test, clk_is_match(clk_get_parent(clk), parent));

	clk_put(parent);
	clk_put(clk);
}

/*
 * Test that for a clock with a multiple parents, clk_has_parent()
 * actually reports all of them as parents.
 */
static void
clk_test_multiple_parents_mux_has_parent(struct kunit *test)
{
	struct clk_multiple_parent_ctx *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	struct clk *parent;

	parent = clk_hw_get_clk(&ctx->parents_ctx[0].hw, NULL);
	KUNIT_EXPECT_TRUE(test, clk_has_parent(clk, parent));
	clk_put(parent);

	parent = clk_hw_get_clk(&ctx->parents_ctx[1].hw, NULL);
	KUNIT_EXPECT_TRUE(test, clk_has_parent(clk, parent));
	clk_put(parent);

	clk_put(clk);
}

/*
 * Test that for a clock with a multiple parents, if we set a range on
 * that clock and the parent is changed, its rate after the reparenting
 * is still within the range we asked for.
 *
 * FIXME: clk_set_parent() only does the reparenting but doesn't
 * reevaluate whether the new clock rate is within its boundaries or
 * not.
 */
static void
clk_test_multiple_parents_mux_set_range_set_parent_get_rate(struct kunit *test)
{
	struct clk_multiple_parent_ctx *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk_kunit(test, hw, NULL);
	struct clk *parent1, *parent2;
	unsigned long rate;
	int ret;

	kunit_skip(test, "This needs to be fixed in the core.");

	parent1 = clk_hw_get_clk_kunit(test, &ctx->parents_ctx[0].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent1);
	KUNIT_ASSERT_TRUE(test, clk_is_match(clk_get_parent(clk), parent1));

	parent2 = clk_hw_get_clk_kunit(test, &ctx->parents_ctx[1].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent2);

	ret = clk_set_rate(parent1, DUMMY_CLOCK_RATE_1);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = clk_set_rate(parent2, DUMMY_CLOCK_RATE_2);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = clk_set_rate_range(clk,
				 DUMMY_CLOCK_RATE_1 - 1000,
				 DUMMY_CLOCK_RATE_1 + 1000);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = clk_set_parent(clk, parent2);
	KUNIT_ASSERT_EQ(test, ret, 0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_GE(test, rate, DUMMY_CLOCK_RATE_1 - 1000);
	KUNIT_EXPECT_LE(test, rate, DUMMY_CLOCK_RATE_1 + 1000);
}

static struct kunit_case clk_multiple_parents_mux_test_cases[] = {
	KUNIT_CASE(clk_test_multiple_parents_mux_get_parent),
	KUNIT_CASE(clk_test_multiple_parents_mux_has_parent),
	KUNIT_CASE(clk_test_multiple_parents_mux_set_range_set_parent_get_rate),
	{}
};

/*
 * Test suite for a basic mux clock with two parents, with
 * CLK_SET_RATE_PARENT on the child.
 *
 * These tests exercise the consumer API and check that the state of the
 * child and parents are sane and consistent.
 */
static struct kunit_suite
clk_multiple_parents_mux_test_suite = {
	.name = "clk-multiple-parents-mux-test",
	.init = clk_multiple_parents_mux_test_init,
	.test_cases = clk_multiple_parents_mux_test_cases,
};

static int
clk_orphan_transparent_multiple_parent_mux_test_init(struct kunit *test)
{
	struct clk_multiple_parent_ctx *ctx;
	const char *parents[2] = { "missing-parent", "proper-parent"};
	int ret;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	test->priv = ctx;

	ctx->parents_ctx[1].hw.init = CLK_HW_INIT_NO_PARENT("proper-parent",
							    &clk_dummy_rate_ops,
							    0);
	ctx->parents_ctx[1].rate = DUMMY_CLOCK_INIT_RATE;
	ret = clk_hw_register_kunit(test, NULL, &ctx->parents_ctx[1].hw);
	if (ret)
		return ret;

	ctx->hw.init = CLK_HW_INIT_PARENTS("test-orphan-mux", parents,
					   &clk_multiple_parents_mux_ops,
					   CLK_SET_RATE_PARENT);
	ret = clk_hw_register_kunit(test, NULL, &ctx->hw);
	if (ret)
		return ret;

	return 0;
}

/*
 * Test that, for a mux whose current parent hasn't been registered yet and is
 * thus orphan, clk_get_parent() will return NULL.
 */
static void
clk_test_orphan_transparent_multiple_parent_mux_get_parent(struct kunit *test)
{
	struct clk_multiple_parent_ctx *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);

	KUNIT_EXPECT_PTR_EQ(test, clk_get_parent(clk), NULL);

	clk_put(clk);
}

/*
 * Test that, for a mux whose current parent hasn't been registered yet,
 * calling clk_set_parent() to a valid parent will properly update the
 * mux parent and its orphan status.
 */
static void
clk_test_orphan_transparent_multiple_parent_mux_set_parent(struct kunit *test)
{
	struct clk_multiple_parent_ctx *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	struct clk *parent, *new_parent;
	int ret;

	parent = clk_hw_get_clk(&ctx->parents_ctx[1].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);

	ret = clk_set_parent(clk, parent);
	KUNIT_ASSERT_EQ(test, ret, 0);

	new_parent = clk_get_parent(clk);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);
	KUNIT_EXPECT_TRUE(test, clk_is_match(parent, new_parent));

	clk_put(parent);
	clk_put(clk);
}

/*
 * Test that, for a mux that started orphan but got switched to a valid
 * parent, calling clk_drop_range() on the mux won't affect the parent
 * rate.
 */
static void
clk_test_orphan_transparent_multiple_parent_mux_set_parent_drop_range(struct kunit *test)
{
	struct clk_multiple_parent_ctx *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	struct clk *parent;
	unsigned long parent_rate, new_parent_rate;
	int ret;

	parent = clk_hw_get_clk(&ctx->parents_ctx[1].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);

	parent_rate = clk_get_rate(parent);
	KUNIT_ASSERT_GT(test, parent_rate, 0);

	ret = clk_set_parent(clk, parent);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = clk_drop_range(clk);
	KUNIT_ASSERT_EQ(test, ret, 0);

	new_parent_rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, new_parent_rate, 0);
	KUNIT_EXPECT_EQ(test, parent_rate, new_parent_rate);

	clk_put(parent);
	clk_put(clk);
}

/*
 * Test that, for a mux that started orphan but got switched to a valid
 * parent, the rate of the mux and its new parent are consistent.
 */
static void
clk_test_orphan_transparent_multiple_parent_mux_set_parent_get_rate(struct kunit *test)
{
	struct clk_multiple_parent_ctx *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	struct clk *parent;
	unsigned long parent_rate, rate;
	int ret;

	parent = clk_hw_get_clk(&ctx->parents_ctx[1].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);

	parent_rate = clk_get_rate(parent);
	KUNIT_ASSERT_GT(test, parent_rate, 0);

	ret = clk_set_parent(clk, parent);
	KUNIT_ASSERT_EQ(test, ret, 0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, parent_rate, rate);

	clk_put(parent);
	clk_put(clk);
}

/*
 * Test that, for a mux that started orphan but got switched to a valid
 * parent, calling clk_put() on the mux won't affect the parent rate.
 */
static void
clk_test_orphan_transparent_multiple_parent_mux_set_parent_put(struct kunit *test)
{
	struct clk_multiple_parent_ctx *ctx = test->priv;
	struct clk *clk, *parent;
	unsigned long parent_rate, new_parent_rate;
	int ret;

	parent = clk_hw_get_clk(&ctx->parents_ctx[1].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);

	clk = clk_hw_get_clk(&ctx->hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, clk);

	parent_rate = clk_get_rate(parent);
	KUNIT_ASSERT_GT(test, parent_rate, 0);

	ret = clk_set_parent(clk, parent);
	KUNIT_ASSERT_EQ(test, ret, 0);

	clk_put(clk);

	new_parent_rate = clk_get_rate(parent);
	KUNIT_ASSERT_GT(test, new_parent_rate, 0);
	KUNIT_EXPECT_EQ(test, parent_rate, new_parent_rate);

	clk_put(parent);
}

/*
 * Test that, for a mux that started orphan but got switched to a valid
 * parent, calling clk_set_rate_range() will affect the parent state if
 * its rate is out of range.
 */
static void
clk_test_orphan_transparent_multiple_parent_mux_set_parent_set_range_modified(struct kunit *test)
{
	struct clk_multiple_parent_ctx *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	struct clk *parent;
	unsigned long rate;
	int ret;

	parent = clk_hw_get_clk(&ctx->parents_ctx[1].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);

	ret = clk_set_parent(clk, parent);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = clk_set_rate_range(clk, DUMMY_CLOCK_RATE_1, DUMMY_CLOCK_RATE_2);
	KUNIT_ASSERT_EQ(test, ret, 0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_GE(test, rate, DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_LE(test, rate, DUMMY_CLOCK_RATE_2);

	clk_put(parent);
	clk_put(clk);
}

/*
 * Test that, for a mux that started orphan but got switched to a valid
 * parent, calling clk_set_rate_range() won't affect the parent state if
 * its rate is within range.
 */
static void
clk_test_orphan_transparent_multiple_parent_mux_set_parent_set_range_untouched(struct kunit *test)
{
	struct clk_multiple_parent_ctx *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	struct clk *parent;
	unsigned long parent_rate, new_parent_rate;
	int ret;

	parent = clk_hw_get_clk(&ctx->parents_ctx[1].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);

	parent_rate = clk_get_rate(parent);
	KUNIT_ASSERT_GT(test, parent_rate, 0);

	ret = clk_set_parent(clk, parent);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = clk_set_rate_range(clk,
				 DUMMY_CLOCK_INIT_RATE - 1000,
				 DUMMY_CLOCK_INIT_RATE + 1000);
	KUNIT_ASSERT_EQ(test, ret, 0);

	new_parent_rate = clk_get_rate(parent);
	KUNIT_ASSERT_GT(test, new_parent_rate, 0);
	KUNIT_EXPECT_EQ(test, parent_rate, new_parent_rate);

	clk_put(parent);
	clk_put(clk);
}

/*
 * Test that, for a mux whose current parent hasn't been registered yet,
 * calling clk_set_rate_range() will succeed, and will be taken into
 * account when rounding a rate.
 */
static void
clk_test_orphan_transparent_multiple_parent_mux_set_range_round_rate(struct kunit *test)
{
	struct clk_multiple_parent_ctx *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	long rate;
	int ret;

	ret = clk_set_rate_range(clk, DUMMY_CLOCK_RATE_1, DUMMY_CLOCK_RATE_2);
	KUNIT_ASSERT_EQ(test, ret, 0);

	rate = clk_round_rate(clk, DUMMY_CLOCK_RATE_1 - 1000);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_GE(test, rate, DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_LE(test, rate, DUMMY_CLOCK_RATE_2);

	clk_put(clk);
}

/*
 * Test that, for a mux that started orphan, was assigned and rate and
 * then got switched to a valid parent, its rate is eventually within
 * range.
 *
 * FIXME: Even though we update the rate as part of clk_set_parent(), we
 * don't evaluate whether that new rate is within range and needs to be
 * adjusted.
 */
static void
clk_test_orphan_transparent_multiple_parent_mux_set_range_set_parent_get_rate(struct kunit *test)
{
	struct clk_multiple_parent_ctx *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk_kunit(test, hw, NULL);
	struct clk *parent;
	unsigned long rate;
	int ret;

	kunit_skip(test, "This needs to be fixed in the core.");

	clk_hw_set_rate_range(hw, DUMMY_CLOCK_RATE_1, DUMMY_CLOCK_RATE_2);

	parent = clk_hw_get_clk_kunit(test, &ctx->parents_ctx[1].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);

	ret = clk_set_parent(clk, parent);
	KUNIT_ASSERT_EQ(test, ret, 0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_GE(test, rate, DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_LE(test, rate, DUMMY_CLOCK_RATE_2);
}

static struct kunit_case clk_orphan_transparent_multiple_parent_mux_test_cases[] = {
	KUNIT_CASE(clk_test_orphan_transparent_multiple_parent_mux_get_parent),
	KUNIT_CASE(clk_test_orphan_transparent_multiple_parent_mux_set_parent),
	KUNIT_CASE(clk_test_orphan_transparent_multiple_parent_mux_set_parent_drop_range),
	KUNIT_CASE(clk_test_orphan_transparent_multiple_parent_mux_set_parent_get_rate),
	KUNIT_CASE(clk_test_orphan_transparent_multiple_parent_mux_set_parent_put),
	KUNIT_CASE(clk_test_orphan_transparent_multiple_parent_mux_set_parent_set_range_modified),
	KUNIT_CASE(clk_test_orphan_transparent_multiple_parent_mux_set_parent_set_range_untouched),
	KUNIT_CASE(clk_test_orphan_transparent_multiple_parent_mux_set_range_round_rate),
	KUNIT_CASE(clk_test_orphan_transparent_multiple_parent_mux_set_range_set_parent_get_rate),
	{}
};

/*
 * Test suite for a basic mux clock with two parents. The default parent
 * isn't registered, only the second parent is. By default, the clock
 * will thus be orphan.
 *
 * These tests exercise the behaviour of the consumer API when dealing
 * with an orphan clock, and how we deal with the transition to a valid
 * parent.
 */
static struct kunit_suite clk_orphan_transparent_multiple_parent_mux_test_suite = {
	.name = "clk-orphan-transparent-multiple-parent-mux-test",
	.init = clk_orphan_transparent_multiple_parent_mux_test_init,
	.test_cases = clk_orphan_transparent_multiple_parent_mux_test_cases,
};

struct clk_single_parent_ctx {
	struct clk_dummy_context parent_ctx;
	struct clk_hw hw;
};

static int clk_single_parent_mux_test_init(struct kunit *test)
{
	struct clk_single_parent_ctx *ctx;
	int ret;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	test->priv = ctx;

	ctx->parent_ctx.rate = DUMMY_CLOCK_INIT_RATE;
	ctx->parent_ctx.hw.init =
		CLK_HW_INIT_NO_PARENT("parent-clk",
				      &clk_dummy_rate_ops,
				      0);

	ret = clk_hw_register_kunit(test, NULL, &ctx->parent_ctx.hw);
	if (ret)
		return ret;

	ctx->hw.init = CLK_HW_INIT("test-clk", "parent-clk",
				   &clk_dummy_single_parent_ops,
				   CLK_SET_RATE_PARENT);

	ret = clk_hw_register_kunit(test, NULL, &ctx->hw);
	if (ret)
		return ret;

	return 0;
}

static void
clk_single_parent_mux_test_exit(struct kunit *test)
{
	struct clk_single_parent_ctx *ctx = test->priv;

	clk_hw_unregister(&ctx->hw);
	clk_hw_unregister(&ctx->parent_ctx.hw);
}

/*
 * Test that for a clock with a single parent, clk_get_parent() actually
 * returns the parent.
 */
static void
clk_test_single_parent_mux_get_parent(struct kunit *test)
{
	struct clk_single_parent_ctx *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	struct clk *parent = clk_hw_get_clk(&ctx->parent_ctx.hw, NULL);

	KUNIT_EXPECT_TRUE(test, clk_is_match(clk_get_parent(clk), parent));

	clk_put(parent);
	clk_put(clk);
}

/*
 * Test that for a clock with a single parent, clk_has_parent() actually
 * reports it as a parent.
 */
static void
clk_test_single_parent_mux_has_parent(struct kunit *test)
{
	struct clk_single_parent_ctx *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	struct clk *parent = clk_hw_get_clk(&ctx->parent_ctx.hw, NULL);

	KUNIT_EXPECT_TRUE(test, clk_has_parent(clk, parent));

	clk_put(parent);
	clk_put(clk);
}

/*
 * Test that for a clock that can't modify its rate and with a single
 * parent, if we set disjoints range on the parent and then the child,
 * the second will return an error.
 *
 * FIXME: clk_set_rate_range() only considers the current clock when
 * evaluating whether ranges are disjoints and not the upstream clocks
 * ranges.
 */
static void
clk_test_single_parent_mux_set_range_disjoint_child_last(struct kunit *test)
{
	struct clk_single_parent_ctx *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk_kunit(test, hw, NULL);
	struct clk *parent;
	int ret;

	kunit_skip(test, "This needs to be fixed in the core.");

	parent = clk_get_parent(clk);
	KUNIT_ASSERT_PTR_NE(test, parent, NULL);

	ret = clk_set_rate_range(parent, 1000, 2000);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = clk_set_rate_range(clk, 3000, 4000);
	KUNIT_EXPECT_LT(test, ret, 0);
}

/*
 * Test that for a clock that can't modify its rate and with a single
 * parent, if we set disjoints range on the child and then the parent,
 * the second will return an error.
 *
 * FIXME: clk_set_rate_range() only considers the current clock when
 * evaluating whether ranges are disjoints and not the downstream clocks
 * ranges.
 */
static void
clk_test_single_parent_mux_set_range_disjoint_parent_last(struct kunit *test)
{
	struct clk_single_parent_ctx *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk_kunit(test, hw, NULL);
	struct clk *parent;
	int ret;

	kunit_skip(test, "This needs to be fixed in the core.");

	parent = clk_get_parent(clk);
	KUNIT_ASSERT_PTR_NE(test, parent, NULL);

	ret = clk_set_rate_range(clk, 1000, 2000);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = clk_set_rate_range(parent, 3000, 4000);
	KUNIT_EXPECT_LT(test, ret, 0);
}

/*
 * Test that for a clock that can't modify its rate and with a single
 * parent, if we set a range on the parent and then call
 * clk_round_rate(), the boundaries of the parent are taken into
 * account.
 */
static void
clk_test_single_parent_mux_set_range_round_rate_parent_only(struct kunit *test)
{
	struct clk_single_parent_ctx *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	struct clk *parent;
	long rate;
	int ret;

	parent = clk_get_parent(clk);
	KUNIT_ASSERT_PTR_NE(test, parent, NULL);

	ret = clk_set_rate_range(parent, DUMMY_CLOCK_RATE_1, DUMMY_CLOCK_RATE_2);
	KUNIT_ASSERT_EQ(test, ret, 0);

	rate = clk_round_rate(clk, DUMMY_CLOCK_RATE_1 - 1000);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_GE(test, rate, DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_LE(test, rate, DUMMY_CLOCK_RATE_2);

	clk_put(clk);
}

/*
 * Test that for a clock that can't modify its rate and with a single
 * parent, if we set a range on the parent and a more restrictive one on
 * the child, and then call clk_round_rate(), the boundaries of the
 * two clocks are taken into account.
 */
static void
clk_test_single_parent_mux_set_range_round_rate_child_smaller(struct kunit *test)
{
	struct clk_single_parent_ctx *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	struct clk *parent;
	long rate;
	int ret;

	parent = clk_get_parent(clk);
	KUNIT_ASSERT_PTR_NE(test, parent, NULL);

	ret = clk_set_rate_range(parent, DUMMY_CLOCK_RATE_1, DUMMY_CLOCK_RATE_2);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = clk_set_rate_range(clk, DUMMY_CLOCK_RATE_1 + 1000, DUMMY_CLOCK_RATE_2 - 1000);
	KUNIT_ASSERT_EQ(test, ret, 0);

	rate = clk_round_rate(clk, DUMMY_CLOCK_RATE_1 - 1000);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_GE(test, rate, DUMMY_CLOCK_RATE_1 + 1000);
	KUNIT_EXPECT_LE(test, rate, DUMMY_CLOCK_RATE_2 - 1000);

	rate = clk_round_rate(clk, DUMMY_CLOCK_RATE_2 + 1000);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_GE(test, rate, DUMMY_CLOCK_RATE_1 + 1000);
	KUNIT_EXPECT_LE(test, rate, DUMMY_CLOCK_RATE_2 - 1000);

	clk_put(clk);
}

/*
 * Test that for a clock that can't modify its rate and with a single
 * parent, if we set a range on the child and a more restrictive one on
 * the parent, and then call clk_round_rate(), the boundaries of the
 * two clocks are taken into account.
 */
static void
clk_test_single_parent_mux_set_range_round_rate_parent_smaller(struct kunit *test)
{
	struct clk_single_parent_ctx *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	struct clk *parent;
	long rate;
	int ret;

	parent = clk_get_parent(clk);
	KUNIT_ASSERT_PTR_NE(test, parent, NULL);

	ret = clk_set_rate_range(parent, DUMMY_CLOCK_RATE_1 + 1000, DUMMY_CLOCK_RATE_2 - 1000);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = clk_set_rate_range(clk, DUMMY_CLOCK_RATE_1, DUMMY_CLOCK_RATE_2);
	KUNIT_ASSERT_EQ(test, ret, 0);

	rate = clk_round_rate(clk, DUMMY_CLOCK_RATE_1 - 1000);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_GE(test, rate, DUMMY_CLOCK_RATE_1 + 1000);
	KUNIT_EXPECT_LE(test, rate, DUMMY_CLOCK_RATE_2 - 1000);

	rate = clk_round_rate(clk, DUMMY_CLOCK_RATE_2 + 1000);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_GE(test, rate, DUMMY_CLOCK_RATE_1 + 1000);
	KUNIT_EXPECT_LE(test, rate, DUMMY_CLOCK_RATE_2 - 1000);

	clk_put(clk);
}

static struct kunit_case clk_single_parent_mux_test_cases[] = {
	KUNIT_CASE(clk_test_single_parent_mux_get_parent),
	KUNIT_CASE(clk_test_single_parent_mux_has_parent),
	KUNIT_CASE(clk_test_single_parent_mux_set_range_disjoint_child_last),
	KUNIT_CASE(clk_test_single_parent_mux_set_range_disjoint_parent_last),
	KUNIT_CASE(clk_test_single_parent_mux_set_range_round_rate_child_smaller),
	KUNIT_CASE(clk_test_single_parent_mux_set_range_round_rate_parent_only),
	KUNIT_CASE(clk_test_single_parent_mux_set_range_round_rate_parent_smaller),
	{}
};

/*
 * Test suite for a basic mux clock with one parent, with
 * CLK_SET_RATE_PARENT on the child.
 *
 * These tests exercise the consumer API and check that the state of the
 * child and parent are sane and consistent.
 */
static struct kunit_suite
clk_single_parent_mux_test_suite = {
	.name = "clk-single-parent-mux-test",
	.init = clk_single_parent_mux_test_init,
	.test_cases = clk_single_parent_mux_test_cases,
};

static int clk_orphan_transparent_single_parent_mux_test_init(struct kunit *test)
{
	struct clk_single_parent_ctx *ctx;
	struct clk_init_data init = { };
	const char * const parents[] = { "orphan_parent" };
	int ret;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	test->priv = ctx;

	init.name = "test_orphan_dummy_parent";
	init.ops = &clk_dummy_single_parent_ops;
	init.parent_names = parents;
	init.num_parents = ARRAY_SIZE(parents);
	init.flags = CLK_SET_RATE_PARENT;
	ctx->hw.init = &init;

	ret = clk_hw_register(NULL, &ctx->hw);
	if (ret)
		return ret;

	memset(&init, 0, sizeof(init));
	init.name = "orphan_parent";
	init.ops = &clk_dummy_rate_ops;
	ctx->parent_ctx.hw.init = &init;
	ctx->parent_ctx.rate = DUMMY_CLOCK_INIT_RATE;

	ret = clk_hw_register(NULL, &ctx->parent_ctx.hw);
	if (ret)
		return ret;

	return 0;
}

/*
 * Test that a mux-only clock, with an initial rate within a range,
 * will still have the same rate after the range has been enforced.
 *
 * See:
 * https://lore.kernel.org/linux-clk/7720158d-10a7-a17b-73a4-a8615c9c6d5c@collabora.com/
 */
static void clk_test_orphan_transparent_parent_mux_set_range(struct kunit *test)
{
	struct clk_single_parent_ctx *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	unsigned long rate, new_rate;

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(clk,
					   ctx->parent_ctx.rate - 1000,
					   ctx->parent_ctx.rate + 1000),
			0);

	new_rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, new_rate, 0);
	KUNIT_EXPECT_EQ(test, rate, new_rate);

	clk_put(clk);
}

static struct kunit_case clk_orphan_transparent_single_parent_mux_test_cases[] = {
	KUNIT_CASE(clk_test_orphan_transparent_parent_mux_set_range),
	{}
};

/*
 * Test suite for a basic mux clock with one parent. The parent is
 * registered after its child. The clock will thus be an orphan when
 * registered, but will no longer be when the tests run.
 *
 * These tests make sure a clock that used to be orphan has a sane,
 * consistent, behaviour.
 */
static struct kunit_suite clk_orphan_transparent_single_parent_test_suite = {
	.name = "clk-orphan-transparent-single-parent-test",
	.init = clk_orphan_transparent_single_parent_mux_test_init,
	.exit = clk_single_parent_mux_test_exit,
	.test_cases = clk_orphan_transparent_single_parent_mux_test_cases,
};

struct clk_single_parent_two_lvl_ctx {
	struct clk_dummy_context parent_parent_ctx;
	struct clk_dummy_context parent_ctx;
	struct clk_hw hw;
};

static int
clk_orphan_two_level_root_last_test_init(struct kunit *test)
{
	struct clk_single_parent_two_lvl_ctx *ctx;
	int ret;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	test->priv = ctx;

	ctx->parent_ctx.hw.init =
		CLK_HW_INIT("intermediate-parent",
			    "root-parent",
			    &clk_dummy_single_parent_ops,
			    CLK_SET_RATE_PARENT);
	ret = clk_hw_register(NULL, &ctx->parent_ctx.hw);
	if (ret)
		return ret;

	ctx->hw.init =
		CLK_HW_INIT("test-clk", "intermediate-parent",
			    &clk_dummy_single_parent_ops,
			    CLK_SET_RATE_PARENT);
	ret = clk_hw_register(NULL, &ctx->hw);
	if (ret)
		return ret;

	ctx->parent_parent_ctx.rate = DUMMY_CLOCK_INIT_RATE;
	ctx->parent_parent_ctx.hw.init =
		CLK_HW_INIT_NO_PARENT("root-parent",
				      &clk_dummy_rate_ops,
				      0);
	ret = clk_hw_register(NULL, &ctx->parent_parent_ctx.hw);
	if (ret)
		return ret;

	return 0;
}

static void
clk_orphan_two_level_root_last_test_exit(struct kunit *test)
{
	struct clk_single_parent_two_lvl_ctx *ctx = test->priv;

	clk_hw_unregister(&ctx->hw);
	clk_hw_unregister(&ctx->parent_ctx.hw);
	clk_hw_unregister(&ctx->parent_parent_ctx.hw);
}

/*
 * Test that, for a clock whose parent used to be orphan, clk_get_rate()
 * will return the proper rate.
 */
static void
clk_orphan_two_level_root_last_test_get_rate(struct kunit *test)
{
	struct clk_single_parent_two_lvl_ctx *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	unsigned long rate;

	rate = clk_get_rate(clk);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_INIT_RATE);

	clk_put(clk);
}

/*
 * Test that, for a clock whose parent used to be orphan,
 * clk_set_rate_range() won't affect its rate if it is already within
 * range.
 *
 * See (for Exynos 4210):
 * https://lore.kernel.org/linux-clk/366a0232-bb4a-c357-6aa8-636e398e05eb@samsung.com/
 */
static void
clk_orphan_two_level_root_last_test_set_range(struct kunit *test)
{
	struct clk_single_parent_two_lvl_ctx *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	unsigned long rate;
	int ret;

	ret = clk_set_rate_range(clk,
				 DUMMY_CLOCK_INIT_RATE - 1000,
				 DUMMY_CLOCK_INIT_RATE + 1000);
	KUNIT_ASSERT_EQ(test, ret, 0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_INIT_RATE);

	clk_put(clk);
}

static struct kunit_case
clk_orphan_two_level_root_last_test_cases[] = {
	KUNIT_CASE(clk_orphan_two_level_root_last_test_get_rate),
	KUNIT_CASE(clk_orphan_two_level_root_last_test_set_range),
	{}
};

/*
 * Test suite for a basic, transparent, clock with a parent that is also
 * such a clock. The parent's parent is registered last, while the
 * parent and its child are registered in that order. The intermediate
 * and leaf clocks will thus be orphan when registered, but the leaf
 * clock itself will always have its parent and will never be
 * reparented. Indeed, it's only orphan because its parent is.
 *
 * These tests exercise the behaviour of the consumer API when dealing
 * with an orphan clock, and how we deal with the transition to a valid
 * parent.
 */
static struct kunit_suite
clk_orphan_two_level_root_last_test_suite = {
	.name = "clk-orphan-two-level-root-last-test",
	.init = clk_orphan_two_level_root_last_test_init,
	.exit = clk_orphan_two_level_root_last_test_exit,
	.test_cases = clk_orphan_two_level_root_last_test_cases,
};

/*
 * Test that clk_set_rate_range won't return an error for a valid range
 * and that it will make sure the rate of the clock is within the
 * boundaries.
 */
static void clk_range_test_set_range(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	unsigned long rate;

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(clk,
					   DUMMY_CLOCK_RATE_1,
					   DUMMY_CLOCK_RATE_2),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_GE(test, rate, DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_LE(test, rate, DUMMY_CLOCK_RATE_2);

	clk_put(clk);
}

/*
 * Test that calling clk_set_rate_range with a minimum rate higher than
 * the maximum rate returns an error.
 */
static void clk_range_test_set_range_invalid(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);

	KUNIT_EXPECT_LT(test,
			clk_set_rate_range(clk,
					   DUMMY_CLOCK_RATE_1 + 1000,
					   DUMMY_CLOCK_RATE_1),
			0);

	clk_put(clk);
}

/*
 * Test that users can't set multiple, disjoints, range that would be
 * impossible to meet.
 */
static void clk_range_test_multiple_disjoints_range(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *user1, *user2;

	user1 = clk_hw_get_clk(hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, user1);

	user2 = clk_hw_get_clk(hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, user2);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(user1, 1000, 2000),
			0);

	KUNIT_EXPECT_LT(test,
			clk_set_rate_range(user2, 3000, 4000),
			0);

	clk_put(user2);
	clk_put(user1);
}

/*
 * Test that if our clock has some boundaries and we try to round a rate
 * lower than the minimum, the returned rate will be within range.
 */
static void clk_range_test_set_range_round_rate_lower(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	long rate;

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(clk,
					   DUMMY_CLOCK_RATE_1,
					   DUMMY_CLOCK_RATE_2),
			0);

	rate = clk_round_rate(clk, DUMMY_CLOCK_RATE_1 - 1000);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_GE(test, rate, DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_LE(test, rate, DUMMY_CLOCK_RATE_2);

	clk_put(clk);
}

/*
 * Test that if our clock has some boundaries and we try to set a rate
 * higher than the maximum, the new rate will be within range.
 */
static void clk_range_test_set_range_set_rate_lower(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	unsigned long rate;

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(clk,
					   DUMMY_CLOCK_RATE_1,
					   DUMMY_CLOCK_RATE_2),
			0);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate(clk, DUMMY_CLOCK_RATE_1 - 1000),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_GE(test, rate, DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_LE(test, rate, DUMMY_CLOCK_RATE_2);

	clk_put(clk);
}

/*
 * Test that if our clock has some boundaries and we try to round and
 * set a rate lower than the minimum, the rate returned by
 * clk_round_rate() will be consistent with the new rate set by
 * clk_set_rate().
 */
static void clk_range_test_set_range_set_round_rate_consistent_lower(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	long rounded;

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(clk,
					   DUMMY_CLOCK_RATE_1,
					   DUMMY_CLOCK_RATE_2),
			0);

	rounded = clk_round_rate(clk, DUMMY_CLOCK_RATE_1 - 1000);
	KUNIT_ASSERT_GT(test, rounded, 0);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate(clk, DUMMY_CLOCK_RATE_1 - 1000),
			0);

	KUNIT_EXPECT_EQ(test, rounded, clk_get_rate(clk));

	clk_put(clk);
}

/*
 * Test that if our clock has some boundaries and we try to round a rate
 * higher than the maximum, the returned rate will be within range.
 */
static void clk_range_test_set_range_round_rate_higher(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	long rate;

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(clk,
					   DUMMY_CLOCK_RATE_1,
					   DUMMY_CLOCK_RATE_2),
			0);

	rate = clk_round_rate(clk, DUMMY_CLOCK_RATE_2 + 1000);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_GE(test, rate, DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_LE(test, rate, DUMMY_CLOCK_RATE_2);

	clk_put(clk);
}

/*
 * Test that if our clock has some boundaries and we try to set a rate
 * higher than the maximum, the new rate will be within range.
 */
static void clk_range_test_set_range_set_rate_higher(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	unsigned long rate;

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(clk,
					   DUMMY_CLOCK_RATE_1,
					   DUMMY_CLOCK_RATE_2),
			0);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate(clk, DUMMY_CLOCK_RATE_2 + 1000),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_GE(test, rate, DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_LE(test, rate, DUMMY_CLOCK_RATE_2);

	clk_put(clk);
}

/*
 * Test that if our clock has some boundaries and we try to round and
 * set a rate higher than the maximum, the rate returned by
 * clk_round_rate() will be consistent with the new rate set by
 * clk_set_rate().
 */
static void clk_range_test_set_range_set_round_rate_consistent_higher(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	long rounded;

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(clk,
					   DUMMY_CLOCK_RATE_1,
					   DUMMY_CLOCK_RATE_2),
			0);

	rounded = clk_round_rate(clk, DUMMY_CLOCK_RATE_2 + 1000);
	KUNIT_ASSERT_GT(test, rounded, 0);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate(clk, DUMMY_CLOCK_RATE_2 + 1000),
			0);

	KUNIT_EXPECT_EQ(test, rounded, clk_get_rate(clk));

	clk_put(clk);
}

/*
 * Test that if our clock has a rate lower than the minimum set by a
 * call to clk_set_rate_range(), the rate will be raised to match the
 * new minimum.
 *
 * This assumes that clk_ops.determine_rate won't modify the requested rate,
 * which is our case in clk_dummy_rate_ops.
 */
static void clk_range_test_set_range_get_rate_raised(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	unsigned long rate;

	KUNIT_ASSERT_EQ(test,
			clk_set_rate(clk, DUMMY_CLOCK_RATE_1 - 1000),
			0);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(clk,
					   DUMMY_CLOCK_RATE_1,
					   DUMMY_CLOCK_RATE_2),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_RATE_1);

	clk_put(clk);
}

/*
 * Test that if our clock has a rate higher than the maximum set by a
 * call to clk_set_rate_range(), the rate will be lowered to match the
 * new maximum.
 *
 * This assumes that clk_ops.determine_rate won't modify the requested rate,
 * which is our case in clk_dummy_rate_ops.
 */
static void clk_range_test_set_range_get_rate_lowered(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	unsigned long rate;

	KUNIT_ASSERT_EQ(test,
			clk_set_rate(clk, DUMMY_CLOCK_RATE_2 + 1000),
			0);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(clk,
					   DUMMY_CLOCK_RATE_1,
					   DUMMY_CLOCK_RATE_2),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_RATE_2);

	clk_put(clk);
}

static struct kunit_case clk_range_test_cases[] = {
	KUNIT_CASE(clk_range_test_set_range),
	KUNIT_CASE(clk_range_test_set_range_invalid),
	KUNIT_CASE(clk_range_test_multiple_disjoints_range),
	KUNIT_CASE(clk_range_test_set_range_round_rate_lower),
	KUNIT_CASE(clk_range_test_set_range_set_rate_lower),
	KUNIT_CASE(clk_range_test_set_range_set_round_rate_consistent_lower),
	KUNIT_CASE(clk_range_test_set_range_round_rate_higher),
	KUNIT_CASE(clk_range_test_set_range_set_rate_higher),
	KUNIT_CASE(clk_range_test_set_range_set_round_rate_consistent_higher),
	KUNIT_CASE(clk_range_test_set_range_get_rate_raised),
	KUNIT_CASE(clk_range_test_set_range_get_rate_lowered),
	{}
};

/*
 * Test suite for a basic rate clock, without any parent.
 *
 * These tests exercise the rate range API: clk_set_rate_range(),
 * clk_set_min_rate(), clk_set_max_rate(), clk_drop_range().
 */
static struct kunit_suite clk_range_test_suite = {
	.name = "clk-range-test",
	.init = clk_test_init,
	.exit = clk_test_exit,
	.test_cases = clk_range_test_cases,
};

/*
 * Test that if we have several subsequent calls to
 * clk_set_rate_range(), the core will reevaluate whether a new rate is
 * needed each and every time.
 *
 * With clk_dummy_maximize_rate_ops, this means that the rate will
 * trail along the maximum as it evolves.
 */
static void clk_range_test_set_range_rate_maximized(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	unsigned long rate;

	KUNIT_ASSERT_EQ(test,
			clk_set_rate(clk, DUMMY_CLOCK_RATE_2 + 1000),
			0);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(clk,
					   DUMMY_CLOCK_RATE_1,
					   DUMMY_CLOCK_RATE_2),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_RATE_2);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(clk,
					   DUMMY_CLOCK_RATE_1,
					   DUMMY_CLOCK_RATE_2 - 1000),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_RATE_2 - 1000);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(clk,
					   DUMMY_CLOCK_RATE_1,
					   DUMMY_CLOCK_RATE_2),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_RATE_2);

	clk_put(clk);
}

/*
 * Test that if we have several subsequent calls to
 * clk_set_rate_range(), across multiple users, the core will reevaluate
 * whether a new rate is needed each and every time.
 *
 * With clk_dummy_maximize_rate_ops, this means that the rate will
 * trail along the maximum as it evolves.
 */
static void clk_range_test_multiple_set_range_rate_maximized(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	struct clk *user1, *user2;
	unsigned long rate;

	user1 = clk_hw_get_clk(hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, user1);

	user2 = clk_hw_get_clk(hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, user2);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate(clk, DUMMY_CLOCK_RATE_2 + 1000),
			0);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(user1,
					   0,
					   DUMMY_CLOCK_RATE_2),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_RATE_2);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(user2,
					   0,
					   DUMMY_CLOCK_RATE_1),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_RATE_1);

	KUNIT_ASSERT_EQ(test,
			clk_drop_range(user2),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_RATE_2);

	clk_put(user2);
	clk_put(user1);
	clk_put(clk);
}

/*
 * Test that if we have several subsequent calls to
 * clk_set_rate_range(), across multiple users, the core will reevaluate
 * whether a new rate is needed, including when a user drop its clock.
 *
 * With clk_dummy_maximize_rate_ops, this means that the rate will
 * trail along the maximum as it evolves.
 */
static void clk_range_test_multiple_set_range_rate_put_maximized(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	struct clk *user1, *user2;
	unsigned long rate;

	user1 = clk_hw_get_clk(hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, user1);

	user2 = clk_hw_get_clk(hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, user2);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate(clk, DUMMY_CLOCK_RATE_2 + 1000),
			0);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(user1,
					   0,
					   DUMMY_CLOCK_RATE_2),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_RATE_2);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(user2,
					   0,
					   DUMMY_CLOCK_RATE_1),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_RATE_1);

	clk_put(user2);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_RATE_2);

	clk_put(user1);
	clk_put(clk);
}

static struct kunit_case clk_range_maximize_test_cases[] = {
	KUNIT_CASE(clk_range_test_set_range_rate_maximized),
	KUNIT_CASE(clk_range_test_multiple_set_range_rate_maximized),
	KUNIT_CASE(clk_range_test_multiple_set_range_rate_put_maximized),
	{}
};

/*
 * Test suite for a basic rate clock, without any parent.
 *
 * These tests exercise the rate range API: clk_set_rate_range(),
 * clk_set_min_rate(), clk_set_max_rate(), clk_drop_range(), with a
 * driver that will always try to run at the highest possible rate.
 */
static struct kunit_suite clk_range_maximize_test_suite = {
	.name = "clk-range-maximize-test",
	.init = clk_maximize_test_init,
	.exit = clk_test_exit,
	.test_cases = clk_range_maximize_test_cases,
};

/*
 * Test that if we have several subsequent calls to
 * clk_set_rate_range(), the core will reevaluate whether a new rate is
 * needed each and every time.
 *
 * With clk_dummy_minimize_rate_ops, this means that the rate will
 * trail along the minimum as it evolves.
 */
static void clk_range_test_set_range_rate_minimized(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	unsigned long rate;

	KUNIT_ASSERT_EQ(test,
			clk_set_rate(clk, DUMMY_CLOCK_RATE_1 - 1000),
			0);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(clk,
					   DUMMY_CLOCK_RATE_1,
					   DUMMY_CLOCK_RATE_2),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_RATE_1);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(clk,
					   DUMMY_CLOCK_RATE_1 + 1000,
					   DUMMY_CLOCK_RATE_2),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_RATE_1 + 1000);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(clk,
					   DUMMY_CLOCK_RATE_1,
					   DUMMY_CLOCK_RATE_2),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_RATE_1);

	clk_put(clk);
}

/*
 * Test that if we have several subsequent calls to
 * clk_set_rate_range(), across multiple users, the core will reevaluate
 * whether a new rate is needed each and every time.
 *
 * With clk_dummy_minimize_rate_ops, this means that the rate will
 * trail along the minimum as it evolves.
 */
static void clk_range_test_multiple_set_range_rate_minimized(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	struct clk *user1, *user2;
	unsigned long rate;

	user1 = clk_hw_get_clk(hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, user1);

	user2 = clk_hw_get_clk(hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, user2);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(user1,
					   DUMMY_CLOCK_RATE_1,
					   ULONG_MAX),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_RATE_1);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(user2,
					   DUMMY_CLOCK_RATE_2,
					   ULONG_MAX),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_RATE_2);

	KUNIT_ASSERT_EQ(test,
			clk_drop_range(user2),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_RATE_1);

	clk_put(user2);
	clk_put(user1);
	clk_put(clk);
}

/*
 * Test that if we have several subsequent calls to
 * clk_set_rate_range(), across multiple users, the core will reevaluate
 * whether a new rate is needed, including when a user drop its clock.
 *
 * With clk_dummy_minimize_rate_ops, this means that the rate will
 * trail along the minimum as it evolves.
 */
static void clk_range_test_multiple_set_range_rate_put_minimized(struct kunit *test)
{
	struct clk_dummy_context *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	struct clk *user1, *user2;
	unsigned long rate;

	user1 = clk_hw_get_clk(hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, user1);

	user2 = clk_hw_get_clk(hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, user2);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(user1,
					   DUMMY_CLOCK_RATE_1,
					   ULONG_MAX),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_RATE_1);

	KUNIT_ASSERT_EQ(test,
			clk_set_rate_range(user2,
					   DUMMY_CLOCK_RATE_2,
					   ULONG_MAX),
			0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_RATE_2);

	clk_put(user2);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, DUMMY_CLOCK_RATE_1);

	clk_put(user1);
	clk_put(clk);
}

static struct kunit_case clk_range_minimize_test_cases[] = {
	KUNIT_CASE(clk_range_test_set_range_rate_minimized),
	KUNIT_CASE(clk_range_test_multiple_set_range_rate_minimized),
	KUNIT_CASE(clk_range_test_multiple_set_range_rate_put_minimized),
	{}
};

/*
 * Test suite for a basic rate clock, without any parent.
 *
 * These tests exercise the rate range API: clk_set_rate_range(),
 * clk_set_min_rate(), clk_set_max_rate(), clk_drop_range(), with a
 * driver that will always try to run at the lowest possible rate.
 */
static struct kunit_suite clk_range_minimize_test_suite = {
	.name = "clk-range-minimize-test",
	.init = clk_minimize_test_init,
	.exit = clk_test_exit,
	.test_cases = clk_range_minimize_test_cases,
};

struct clk_leaf_mux_ctx {
	struct clk_multiple_parent_ctx mux_ctx;
	struct clk_hw hw;
	struct clk_hw parent;
	struct clk_rate_request *req;
	int (*determine_rate_func)(struct clk_hw *hw, struct clk_rate_request *req);
};

static int clk_leaf_mux_determine_rate(struct clk_hw *hw, struct clk_rate_request *req)
{
	struct clk_leaf_mux_ctx *ctx = container_of(hw, struct clk_leaf_mux_ctx, hw);
	int ret;
	struct clk_rate_request *parent_req = ctx->req;

	clk_hw_forward_rate_request(hw, req, req->best_parent_hw, parent_req, req->rate);
	ret = ctx->determine_rate_func(req->best_parent_hw, parent_req);
	if (ret)
		return ret;

	req->rate = parent_req->rate;

	return 0;
}

static const struct clk_ops clk_leaf_mux_set_rate_parent_ops = {
	.determine_rate = clk_leaf_mux_determine_rate,
	.set_parent = clk_dummy_single_set_parent,
	.get_parent = clk_dummy_single_get_parent,
};

static int
clk_leaf_mux_set_rate_parent_test_init(struct kunit *test)
{
	struct clk_leaf_mux_ctx *ctx;
	const char *top_parents[2] = { "parent-0", "parent-1" };
	int ret;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	test->priv = ctx;

	ctx->mux_ctx.parents_ctx[0].hw.init = CLK_HW_INIT_NO_PARENT("parent-0",
								    &clk_dummy_rate_ops,
								    0);
	ctx->mux_ctx.parents_ctx[0].rate = DUMMY_CLOCK_RATE_1;
	ret = clk_hw_register(NULL, &ctx->mux_ctx.parents_ctx[0].hw);
	if (ret)
		return ret;

	ctx->mux_ctx.parents_ctx[1].hw.init = CLK_HW_INIT_NO_PARENT("parent-1",
								    &clk_dummy_rate_ops,
								    0);
	ctx->mux_ctx.parents_ctx[1].rate = DUMMY_CLOCK_RATE_2;
	ret = clk_hw_register(NULL, &ctx->mux_ctx.parents_ctx[1].hw);
	if (ret)
		return ret;

	ctx->mux_ctx.current_parent = 0;
	ctx->mux_ctx.hw.init = CLK_HW_INIT_PARENTS("test-mux", top_parents,
						   &clk_multiple_parents_mux_ops,
						   0);
	ret = clk_hw_register(NULL, &ctx->mux_ctx.hw);
	if (ret)
		return ret;

	ctx->parent.init = CLK_HW_INIT_HW("test-parent", &ctx->mux_ctx.hw,
					  &empty_clk_ops, CLK_SET_RATE_PARENT);
	ret = clk_hw_register(NULL, &ctx->parent);
	if (ret)
		return ret;

	ctx->hw.init = CLK_HW_INIT_HW("test-clock", &ctx->parent,
				      &clk_leaf_mux_set_rate_parent_ops,
				      CLK_SET_RATE_PARENT);
	ret = clk_hw_register(NULL, &ctx->hw);
	if (ret)
		return ret;

	return 0;
}

static void clk_leaf_mux_set_rate_parent_test_exit(struct kunit *test)
{
	struct clk_leaf_mux_ctx *ctx = test->priv;

	clk_hw_unregister(&ctx->hw);
	clk_hw_unregister(&ctx->parent);
	clk_hw_unregister(&ctx->mux_ctx.hw);
	clk_hw_unregister(&ctx->mux_ctx.parents_ctx[0].hw);
	clk_hw_unregister(&ctx->mux_ctx.parents_ctx[1].hw);
}

struct clk_leaf_mux_set_rate_parent_determine_rate_test_case {
	const char *desc;
	int (*determine_rate_func)(struct clk_hw *hw, struct clk_rate_request *req);
};

static void
clk_leaf_mux_set_rate_parent_determine_rate_test_case_to_desc(
		const struct clk_leaf_mux_set_rate_parent_determine_rate_test_case *t, char *desc)
{
	strscpy(desc, t->desc, KUNIT_PARAM_DESC_SIZE);
}

static const struct clk_leaf_mux_set_rate_parent_determine_rate_test_case
clk_leaf_mux_set_rate_parent_determine_rate_test_cases[] = {
	{
		/*
		 * Test that __clk_determine_rate() on the parent that can't
		 * change rate doesn't return a clk_rate_request structure with
		 * the best_parent_hw pointer pointing to the parent.
		 */
		.desc = "clk_leaf_mux_set_rate_parent__clk_determine_rate_proper_parent",
		.determine_rate_func = __clk_determine_rate,
	},
	{
		/*
		 * Test that __clk_mux_determine_rate() on the parent that
		 * can't change rate doesn't return a clk_rate_request
		 * structure with the best_parent_hw pointer pointing to
		 * the parent.
		 */
		.desc = "clk_leaf_mux_set_rate_parent__clk_mux_determine_rate_proper_parent",
		.determine_rate_func = __clk_mux_determine_rate,
	},
	{
		/*
		 * Test that __clk_mux_determine_rate_closest() on the parent
		 * that can't change rate doesn't return a clk_rate_request
		 * structure with the best_parent_hw pointer pointing to
		 * the parent.
		 */
		.desc = "clk_leaf_mux_set_rate_parent__clk_mux_determine_rate_closest_proper_parent",
		.determine_rate_func = __clk_mux_determine_rate_closest,
	},
	{
		/*
		 * Test that clk_hw_determine_rate_no_reparent() on the parent
		 * that can't change rate doesn't return a clk_rate_request
		 * structure with the best_parent_hw pointer pointing to
		 * the parent.
		 */
		.desc = "clk_leaf_mux_set_rate_parent_clk_hw_determine_rate_no_reparent_proper_parent",
		.determine_rate_func = clk_hw_determine_rate_no_reparent,
	},
};

KUNIT_ARRAY_PARAM(clk_leaf_mux_set_rate_parent_determine_rate_test,
		  clk_leaf_mux_set_rate_parent_determine_rate_test_cases,
		  clk_leaf_mux_set_rate_parent_determine_rate_test_case_to_desc)

/*
 * Test that when a clk that can't change rate itself calls a function like
 * __clk_determine_rate() on its parent it doesn't get back a clk_rate_request
 * structure that has the best_parent_hw pointer point to the clk_hw passed
 * into the determine rate function. See commit 262ca38f4b6e ("clk: Stop
 * forwarding clk_rate_requests to the parent") for more background.
 */
static void clk_leaf_mux_set_rate_parent_determine_rate_test(struct kunit *test)
{
	struct clk_leaf_mux_ctx *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	struct clk_rate_request req;
	unsigned long rate;
	const struct clk_leaf_mux_set_rate_parent_determine_rate_test_case *test_param;

	test_param = test->param_value;
	ctx->determine_rate_func = test_param->determine_rate_func;

	ctx->req = &req;
	rate = clk_get_rate(clk);
	KUNIT_ASSERT_EQ(test, rate, DUMMY_CLOCK_RATE_1);
	KUNIT_ASSERT_EQ(test, DUMMY_CLOCK_RATE_2, clk_round_rate(clk, DUMMY_CLOCK_RATE_2));

	KUNIT_EXPECT_EQ(test, req.rate, DUMMY_CLOCK_RATE_2);
	KUNIT_EXPECT_EQ(test, req.best_parent_rate, DUMMY_CLOCK_RATE_2);
	KUNIT_EXPECT_PTR_EQ(test, req.best_parent_hw, &ctx->mux_ctx.hw);

	clk_put(clk);
}

static struct kunit_case clk_leaf_mux_set_rate_parent_test_cases[] = {
	KUNIT_CASE_PARAM(clk_leaf_mux_set_rate_parent_determine_rate_test,
			 clk_leaf_mux_set_rate_parent_determine_rate_test_gen_params),
	{}
};

/*
 * Test suite for a clock whose parent is a pass-through clk whose parent is a
 * mux with multiple parents. The leaf and pass-through clocks have the
 * CLK_SET_RATE_PARENT flag, and will forward rate requests to the mux, which
 * will then select which parent is the best fit for a given rate.
 *
 * These tests exercise the behaviour of muxes, and the proper selection
 * of parents.
 */
static struct kunit_suite clk_leaf_mux_set_rate_parent_test_suite = {
	.name = "clk-leaf-mux-set-rate-parent",
	.init = clk_leaf_mux_set_rate_parent_test_init,
	.exit = clk_leaf_mux_set_rate_parent_test_exit,
	.test_cases = clk_leaf_mux_set_rate_parent_test_cases,
};

struct clk_mux_notifier_rate_change {
	unsigned int count;
	unsigned long old_rate;
	unsigned long new_rate;
};

struct clk_mux_notifier {
	struct notifier_block nb;
	struct kunit *test;
	struct clk *clk;
	struct clk_notifier_guard guard;
	struct clk_mux_notifier_rate_change pre;
	struct clk_mux_notifier_rate_change post;
	struct clk_mux_notifier_rate_change abort;
	unsigned int commits;
	unsigned int rollbacks;
	bool veto;
	bool stop_completion;
};

struct clk_mux_notifier_ctx {
	struct clk_multiple_parent_ctx mux_ctx;
	struct clk *clk;
	struct clk *new_parent;
	struct clk_mux_notifier notifier;
	struct notifier_block parent_nb;
	struct device *failed_pm_dev;
	struct device *tracked_pm_dev;
	struct device *move_pm_dev;
	struct clk *pm_move_target;
	struct clk *pm_move_parent;
	int pm_move_ret;
	int pm_refs;
	int pm_refs_at_failure;
};

/* Count only the test task's references, not concurrent debugfs PM walks. */
static int clk_test_pm_runtime_resume_and_get(struct device *dev)
{
	struct clk_mux_notifier_ctx *ctx = kunit_get_current_test()->priv;
	int ret;

	if (dev == ctx->failed_pm_dev) {
		ctx->pm_refs_at_failure = ctx->pm_refs;
		return -EACCES;
	}
	ret = pm_runtime_resume_and_get(dev);
	if (!ret && dev == ctx->move_pm_dev && ctx->pm_move_target &&
	    ctx->notifier.pre.count) {
		struct clk *target = ctx->pm_move_target;

		ctx->pm_move_target = NULL;
		ctx->pm_move_ret = clk_set_parent(target, ctx->pm_move_parent);
	}
	if (!ret && dev == ctx->tracked_pm_dev)
		ctx->pm_refs++;
	return ret;
}

static void clk_test_pm_runtime_put_sync(struct device *dev)
{
	struct clk_mux_notifier_ctx *ctx = kunit_get_current_test()->priv;

	if (dev == ctx->tracked_pm_dev)
		ctx->pm_refs--;
	pm_runtime_put_sync(dev);
}

static void clk_test_fail_pm(struct kunit *test, struct device *dev)
{
	struct clk_mux_notifier_ctx *ctx = test->priv;

	ctx->failed_pm_dev = dev;
}

static void clk_test_pm_put(void *data)
{
	pm_runtime_put_sync(data);
}

static void clk_mux_notifier_record(struct clk_mux_notifier_rate_change *change,
				    const struct clk_notifier_data *data)
{
	change->count++;
	change->old_rate = data->old_rate;
	change->new_rate = data->new_rate;
}

static int clk_mux_notifier_callback(struct notifier_block *nb,
				     unsigned long action, void *data)
{
	struct clk_mux_notifier *n = container_of(nb, struct clk_mux_notifier, nb);
	struct clk_notifier_data *cnd = data;

	KUNIT_EXPECT_PTR_EQ(n->test, cnd->clk, n->clk);
	switch (action) {
	case PRE_RATE_CHANGE:
		clk_mux_notifier_record(&n->pre, data);
		if (n->veto || !clk_notifier_prepare(&n->guard, data))
			return NOTIFY_BAD;
		break;
	case POST_RATE_CHANGE:
		clk_mux_notifier_record(&n->post, data);
		if (clk_notifier_complete(&n->guard, data))
			n->commits++;
		break;
	case ABORT_RATE_CHANGE:
		clk_mux_notifier_record(&n->abort, data);
		if (clk_notifier_complete(&n->guard, data))
			n->rollbacks++;
		break;
	}

	if (n->stop_completion && action != PRE_RATE_CHANGE)
		return NOTIFY_BAD;

	return NOTIFY_OK;
}

static void clk_mux_notifier_unregister(void *data)
{
	struct clk_mux_notifier_ctx *ctx = data;

	clk_notifier_unregister(ctx->clk, &ctx->notifier.nb);
}

static int clk_mux_notifier_test_init(struct kunit *test)
{
	struct clk_mux_notifier_ctx *ctx;
	const char *top_parents[2] = { "parent-0", "parent-1" };
	int ret;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	test->priv = ctx;
	/* Stub setup can abort the test; never do it from a notifier. */
	if (IS_ENABLED(CONFIG_PM)) {
		kunit_activate_static_stub(test, clk_pm_runtime_resume_and_get,
					  clk_test_pm_runtime_resume_and_get);
		kunit_activate_static_stub(test, clk_pm_runtime_put_sync,
					  clk_test_pm_runtime_put_sync);
	}
	ctx->notifier.nb.notifier_call = clk_mux_notifier_callback;
	ctx->notifier.test = test;

	ctx->mux_ctx.parents_ctx[0].hw.init = CLK_HW_INIT_NO_PARENT("parent-0",
								    &clk_dummy_rate_ops,
								    0);
	ctx->mux_ctx.parents_ctx[0].rate = DUMMY_CLOCK_RATE_1;
	ret = clk_hw_register_kunit(test, NULL, &ctx->mux_ctx.parents_ctx[0].hw);
	if (ret)
		return ret;

	ctx->mux_ctx.parents_ctx[1].hw.init = CLK_HW_INIT_NO_PARENT("parent-1",
								    &clk_dummy_rate_ops,
								    0);
	ctx->mux_ctx.parents_ctx[1].rate = DUMMY_CLOCK_RATE_2;
	ret = clk_hw_register_kunit(test, NULL, &ctx->mux_ctx.parents_ctx[1].hw);
	if (ret)
		return ret;

	ctx->mux_ctx.current_parent = 0;
	ctx->mux_ctx.hw.init = CLK_HW_INIT_PARENTS("test-mux", top_parents,
						   &clk_multiple_parents_mux_ops,
						   0);
	ret = clk_hw_register_kunit(test, NULL, &ctx->mux_ctx.hw);
	if (ret)
		return ret;

	ctx->clk = clk_hw_get_clk_kunit(test, &ctx->mux_ctx.hw, NULL);
	if (IS_ERR(ctx->clk))
		return PTR_ERR(ctx->clk);

	ctx->new_parent = clk_hw_get_clk_kunit(test, &ctx->mux_ctx.parents_ctx[1].hw, NULL);
	if (IS_ERR(ctx->new_parent))
		return PTR_ERR(ctx->new_parent);

	ctx->notifier.clk = ctx->clk;
	ret = clk_notifier_register(ctx->clk, &ctx->notifier.nb);
	if (ret)
		return ret;

	return kunit_add_action_or_reset(test, clk_mux_notifier_unregister, ctx);
}

static void clk_mux_notifier_expect_change(struct kunit *test,
					   const struct clk_mux_notifier_rate_change *change,
					   unsigned int count)
{
	KUNIT_EXPECT_EQ(test, change->count, count);
	KUNIT_EXPECT_EQ(test, change->old_rate, DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_EQ(test, change->new_rate, DUMMY_CLOCK_RATE_2);
}

/* A second consumer can switch the mux and notify the first one. */
static void clk_mux_notifier_set_parent_test(struct kunit *test)
{
	struct clk_mux_notifier_ctx *ctx = test->priv;
	struct clk *clk;

	clk = clk_hw_get_clk_kunit(test, &ctx->mux_ctx.hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, clk);
	KUNIT_ASSERT_PTR_NE(test, clk, ctx->clk);
	KUNIT_ASSERT_EQ(test, clk_set_parent(clk, ctx->new_parent), 0);

	clk_mux_notifier_expect_change(test, &ctx->notifier.pre, 1);
	clk_mux_notifier_expect_change(test, &ctx->notifier.post, 1);
	KUNIT_EXPECT_EQ(test, ctx->notifier.abort.count, 0);
	KUNIT_EXPECT_EQ(test, ctx->notifier.commits, 1);
}

static void clk_mux_notifier_expect_vetoed(struct kunit *test, int ret, unsigned int count)
{
	struct clk_mux_notifier_ctx *ctx = test->priv;

	KUNIT_EXPECT_EQ(test, ret, -EBUSY);
	clk_mux_notifier_expect_change(test, &ctx->notifier.pre, count);
	clk_mux_notifier_expect_change(test, &ctx->notifier.abort, count);
	KUNIT_EXPECT_EQ(test, ctx->notifier.post.count, 0);
	KUNIT_EXPECT_EQ(test, clk_get_rate(ctx->clk), DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_EQ(test, ctx->mux_ctx.current_parent, 0);
}

/*
 * Move the veto between two notifiers on the same clock. ABORT always
 * starts at the head, but only a notifier which prepared may roll back.
 */
static void clk_mux_notifier_peer_veto_test(struct kunit *test)
{
	struct clk_mux_notifier_ctx *ctx = test->priv;
	struct clk_mux_notifier peer = {
		.nb.notifier_call = clk_mux_notifier_callback,
		.test = test,
		.clk = ctx->clk,
	};
	struct clk *parent;
	int ret;

	parent = clk_hw_get_clk_kunit(test, &ctx->mux_ctx.parents_ctx[0].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);

	/* Equal priorities put the new notifier after the fixture's. */
	ret = clk_notifier_register(ctx->clk, &peer.nb);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ctx->notifier.veto = true;
	ret = clk_set_parent(ctx->clk, ctx->new_parent);
	clk_mux_notifier_expect_vetoed(test, ret, 1);
	KUNIT_EXPECT_EQ(test, ctx->notifier.rollbacks, 0);
	KUNIT_EXPECT_EQ(test, peer.pre.count, 0);
	clk_mux_notifier_expect_change(test, &peer.abort, 1);
	KUNIT_EXPECT_EQ(test, peer.rollbacks, 0);

	ctx->notifier.veto = false;
	peer.veto = true;
	ret = clk_set_parent(ctx->clk, ctx->new_parent);
	clk_mux_notifier_expect_vetoed(test, ret, 2);
	KUNIT_EXPECT_EQ(test, ctx->notifier.rollbacks, 1);
	clk_mux_notifier_expect_change(test, &peer.pre, 1);
	clk_mux_notifier_expect_change(test, &peer.abort, 2);
	KUNIT_EXPECT_EQ(test, peer.rollbacks, 0);

	/* The same peer can veto an in-place change of the parent's rate. */
	ret = clk_set_rate(parent, DUMMY_CLOCK_RATE_2);
	clk_mux_notifier_expect_vetoed(test, ret, 3);
	KUNIT_EXPECT_EQ(test, ctx->notifier.rollbacks, 2);
	clk_mux_notifier_expect_change(test, &peer.pre, 2);
	clk_mux_notifier_expect_change(test, &peer.abort, 3);
	KUNIT_EXPECT_EQ(test, peer.rollbacks, 0);

	/* Even a broken completion callback must not block its peer. */
	ctx->notifier.veto = true;
	ctx->notifier.stop_completion = true;
	peer.veto = false;
	ret = clk_set_rate(parent, DUMMY_CLOCK_RATE_2);
	clk_mux_notifier_expect_vetoed(test, ret, 4);
	KUNIT_EXPECT_EQ(test, ctx->notifier.rollbacks, 2);
	clk_mux_notifier_expect_change(test, &peer.pre, 2);
	clk_mux_notifier_expect_change(test, &peer.abort, 4);
	KUNIT_EXPECT_EQ(test, peer.rollbacks, 0);
	KUNIT_EXPECT_EQ(test, peer.post.count, 0);

	/* PRE succeeded, but the parent kept its old rate. */
	ctx->notifier.veto = false;
	ctx->mux_ctx.parents_ctx[0].ignore_set_rate = true;
	KUNIT_EXPECT_EQ(test, clk_set_rate(parent, DUMMY_CLOCK_RATE_2), 0);
	clk_mux_notifier_expect_change(test, &ctx->notifier.pre, 5);
	clk_mux_notifier_expect_change(test, &ctx->notifier.abort, 5);
	clk_mux_notifier_expect_change(test, &peer.pre, 3);
	clk_mux_notifier_expect_change(test, &peer.abort, 5);
	KUNIT_EXPECT_EQ(test, peer.rollbacks, 1);
	KUNIT_EXPECT_EQ(test, peer.post.count, 0);
	KUNIT_EXPECT_EQ(test, ctx->notifier.post.count, 0);
	KUNIT_EXPECT_EQ(test, ctx->notifier.rollbacks, 3);
	KUNIT_EXPECT_EQ(test, clk_get_rate(ctx->clk), DUMMY_CLOCK_RATE_1);

	/* The previous preparation must be released before a retry. */
	ctx->mux_ctx.parents_ctx[0].ignore_set_rate = false;
	ret = clk_set_rate(parent, DUMMY_CLOCK_RATE_2);
	clk_notifier_unregister(ctx->clk, &peer.nb);
	KUNIT_ASSERT_EQ(test, ret, 0);
	clk_mux_notifier_expect_change(test, &peer.pre, 4);
	clk_mux_notifier_expect_change(test, &peer.post, 1);
	KUNIT_EXPECT_EQ(test, peer.commits, 1);
	clk_mux_notifier_expect_change(test, &ctx->notifier.pre, 6);
	clk_mux_notifier_expect_change(test, &ctx->notifier.post, 1);
	KUNIT_EXPECT_EQ(test, ctx->notifier.abort.count, 5);
	KUNIT_EXPECT_EQ(test, ctx->notifier.commits, 1);
	KUNIT_EXPECT_EQ(test, clk_get_rate(ctx->clk), DUMMY_CLOCK_RATE_2);
}

struct clk_mux_notifier_child_ctx {
	struct clk_hw hw;
	struct clk *clk;
	struct notifier_block nb;
	unsigned int div;
	bool veto;
	struct clk_mux_notifier_rate_change pre_rate_change;
	struct clk_mux_notifier_rate_change post_rate_change;
	struct clk_mux_notifier_rate_change abort_rate_change;
};

static unsigned long clk_mux_notifier_child_recalc_rate(struct clk_hw *hw,
							unsigned long parent_rate)
{
	struct clk_mux_notifier_child_ctx *child =
		container_of(hw, struct clk_mux_notifier_child_ctx, hw);

	return parent_rate / child->div;
}

static const struct clk_ops clk_mux_notifier_child_ops = {
	.recalc_rate = clk_mux_notifier_child_recalc_rate,
};

static int clk_mux_notifier_child_callback(struct notifier_block *nb,
					   unsigned long action, void *data)
{
	struct clk_mux_notifier_child_ctx *child =
		container_of(nb, struct clk_mux_notifier_child_ctx, nb);
	struct clk_notifier_data *clk_data = data;
	struct clk_mux_notifier_rate_change *change;

	if (action == PRE_RATE_CHANGE) {
		/* Use a safe divider while the input is changing. */
		child->div = 4;
		change = &child->pre_rate_change;
	} else if (action == POST_RATE_CHANGE) {
		change = &child->post_rate_change;
	} else if (action == ABORT_RATE_CHANGE) {
		child->div = 1;
		change = &child->abort_rate_change;
	} else {
		return NOTIFY_DONE;
	}

	clk_mux_notifier_record(change, clk_data);

	return action == PRE_RATE_CHANGE && child->veto ? NOTIFY_BAD : NOTIFY_OK;
}

static struct clk_mux_notifier_child_ctx *
clk_mux_notifier_create_child(struct kunit *test, struct clk_hw *parent)
{
	struct clk_mux_notifier_child_ctx *child;

	child = kunit_kzalloc(test, sizeof(*child), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, child);

	child->div = 1;
	child->hw.init = CLK_HW_INIT_HW("test-mux-child", parent,
					&clk_mux_notifier_child_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &child->hw), 0);
	child->clk = clk_hw_get_clk_kunit(test, &child->hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, child->clk);
	child->nb.notifier_call = clk_mux_notifier_child_callback;

	return child;
}

/*
 * A veto at the mux leaves its child untouched. A veto at the child or
 * a provider error must undo its temporary divider using the PRE rates.
 */
static void clk_mux_notifier_set_parent_abort_child_test(struct kunit *test)
{
	struct clk_mux_notifier_ctx *ctx = test->priv;
	struct clk_mux_notifier_child_ctx *child;
	int ret;

	child = clk_mux_notifier_create_child(test, &ctx->mux_ctx.hw);
	KUNIT_ASSERT_EQ(test, clk_notifier_register(child->clk, &child->nb), 0);

	ctx->notifier.veto = true;
	ret = clk_set_parent(ctx->clk, ctx->new_parent);
	clk_mux_notifier_expect_vetoed(test, ret, 1);
	KUNIT_EXPECT_EQ(test, ctx->notifier.rollbacks, 0);
	KUNIT_EXPECT_EQ(test, child->pre_rate_change.count, 0);
	KUNIT_EXPECT_EQ(test, child->post_rate_change.count, 0);
	KUNIT_EXPECT_EQ(test, child->abort_rate_change.count, 0);
	KUNIT_EXPECT_EQ(test, child->div, 1);

	ctx->notifier.veto = false;
	child->veto = true;
	ret = clk_set_parent(ctx->clk, ctx->new_parent);
	clk_mux_notifier_expect_vetoed(test, ret, 2);
	KUNIT_EXPECT_EQ(test, ctx->notifier.rollbacks, 1);

	clk_mux_notifier_expect_change(test, &child->pre_rate_change, 1);
	KUNIT_EXPECT_EQ(test, child->post_rate_change.count, 0);
	clk_mux_notifier_expect_change(test, &child->abort_rate_change, 1);
	KUNIT_EXPECT_EQ(test, child->div, 1);

	/* Both notifiers accept the change, but the mux fails to switch. */
	child->veto = false;
	ctx->mux_ctx.fail_set_parent = true;
	ret = clk_set_parent(ctx->clk, ctx->new_parent);
	clk_notifier_unregister(child->clk, &child->nb);

	KUNIT_EXPECT_EQ(test, ret, -EIO);
	clk_mux_notifier_expect_change(test, &ctx->notifier.pre, 3);
	clk_mux_notifier_expect_change(test, &ctx->notifier.abort, 3);
	KUNIT_EXPECT_EQ(test, ctx->notifier.post.count, 0);
	KUNIT_EXPECT_EQ(test, ctx->notifier.rollbacks, 2);
	KUNIT_EXPECT_EQ(test, ctx->mux_ctx.current_parent, 0);
	KUNIT_EXPECT_EQ(test, clk_get_rate(ctx->clk), DUMMY_CLOCK_RATE_1);
	clk_mux_notifier_expect_change(test, &child->pre_rate_change, 2);
	clk_mux_notifier_expect_change(test, &child->abort_rate_change, 2);
	KUNIT_EXPECT_EQ(test, child->post_rate_change.count, 0);
	KUNIT_EXPECT_EQ(test, child->div, 1);
	KUNIT_EXPECT_EQ(test, clk_get_rate(child->clk), DUMMY_CLOCK_RATE_1);

	ctx->mux_ctx.fail_set_parent = false;
	KUNIT_ASSERT_EQ(test, clk_set_parent(ctx->clk, ctx->new_parent), 0);
	clk_mux_notifier_expect_change(test, &ctx->notifier.post, 1);
	KUNIT_EXPECT_EQ(test, ctx->notifier.commits, 1);
	KUNIT_EXPECT_EQ(test, clk_get_rate(child->clk), DUMMY_CLOCK_RATE_2);
}

/*
 * PRE divides by four, exactly compensating for the faster input. A
 * second consumer must see the resulting rate, not the proposed one.
 */
static void clk_mux_notifier_compensated_rate_test(struct kunit *test)
{
	struct clk_mux_notifier_ctx *ctx = test->priv;
	struct clk_mux_notifier peer = {
		.nb.notifier_call = clk_mux_notifier_callback,
		.test = test,
	};
	struct clk_mux_notifier_child_ctx *child;
	unsigned long rate = 4 * DUMMY_CLOCK_RATE_1;
	struct clk *parent;
	int ret;

	parent = clk_hw_get_clk_kunit(test, &ctx->mux_ctx.parents_ctx[0].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);
	child = clk_mux_notifier_create_child(test, &ctx->mux_ctx.hw);
	peer.clk = clk_hw_get_clk_kunit(test, &child->hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, peer.clk);
	KUNIT_ASSERT_EQ(test, clk_notifier_register(child->clk, &child->nb), 0);
	ret = clk_notifier_register(peer.clk, &peer.nb);
	if (!ret) {
		ret = clk_set_rate(parent, rate);
		clk_notifier_unregister(peer.clk, &peer.nb);
	}
	clk_notifier_unregister(child->clk, &child->nb);

	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, clk_get_rate(ctx->clk), rate);
	KUNIT_EXPECT_EQ(test, child->pre_rate_change.count, 1);
	KUNIT_EXPECT_EQ(test, child->pre_rate_change.old_rate, DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_EQ(test, child->pre_rate_change.new_rate, rate);
	KUNIT_EXPECT_EQ(test, child->post_rate_change.count, 1);
	KUNIT_EXPECT_EQ(test, child->post_rate_change.old_rate, DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_EQ(test, child->post_rate_change.new_rate, DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_EQ(test, child->abort_rate_change.count, 0);
	KUNIT_EXPECT_EQ(test, child->div, 4);
	KUNIT_EXPECT_EQ(test, clk_get_rate(child->clk), rate / child->div);
	KUNIT_EXPECT_EQ(test, peer.pre.count, 1);
	KUNIT_EXPECT_EQ(test, peer.pre.new_rate, rate);
	KUNIT_EXPECT_EQ(test, peer.post.count, 1);
	KUNIT_EXPECT_EQ(test, peer.post.new_rate, DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_EQ(test, peer.commits, 1);
	KUNIT_EXPECT_EQ(test, peer.abort.count, 0);
}

/* Guessing the input rate for a suspended divider can hide a rate change. */
static void clk_mux_notifier_recalc_failure_test(struct kunit *test)
{
	struct clk_mux_notifier_ctx *ctx = test->priv;
	struct clk_mux_notifier n = {
		.nb.notifier_call = clk_mux_notifier_callback,
		.test = test,
	};
	struct clk_fixed_factor *div;
	struct clk *parent;
	struct device *dev;
	int ret;

	if (!IS_ENABLED(CONFIG_PM)) {
		kunit_skip(test, "requires runtime PM");
		return;
	}

	parent = clk_hw_get_clk_kunit(test, &ctx->mux_ctx.parents_ctx[0].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);
	dev = kunit_device_register(test, "clk-notifier-divider-pm");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_EQ(test, devm_pm_runtime_enable(dev), 0);
	div = kunit_kzalloc(test, sizeof(*div), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, div);
	div->mult = 1;
	div->div = 2;
	div->hw.init = CLK_HW_INIT_HW("test-mux-divider", &ctx->mux_ctx.hw,
				       &clk_fixed_factor_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, dev, &div->hw), 0);
	n.clk = clk_hw_get_clk_kunit(test, &div->hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, n.clk);
	KUNIT_ASSERT_EQ(test, clk_get_rate(n.clk), DUMMY_CLOCK_RATE_1 / 2);
	/* A concurrent global PM walk is allowed to keep this provider active. */
	KUNIT_ASSERT_EQ(test, pm_runtime_resume_and_get(dev), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, clk_test_pm_put, dev), 0);
	KUNIT_ASSERT_EQ(test, clk_notifier_register(n.clk, &n.nb), 0);

	/* The proposed input equals the divider's old output. */
	clk_test_fail_pm(test, dev);
	ret = clk_set_rate(parent, DUMMY_CLOCK_RATE_1 / 2);
	KUNIT_EXPECT_EQ(test, ret, -EACCES);
	KUNIT_EXPECT_EQ(test, ctx->mux_ctx.parents_ctx[0].rate, DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_EQ(test, ctx->notifier.pre.count, 1);
	KUNIT_EXPECT_EQ(test, n.pre.count, 0);

	/* During reparenting the mux has already received PRE. */
	ret = clk_set_parent(ctx->clk, ctx->new_parent);
	clk_test_fail_pm(test, NULL);
	kunit_remove_action(test, clk_test_pm_put, dev);
	pm_runtime_put_sync(dev);
	KUNIT_EXPECT_EQ(test, ret, -EACCES);
	KUNIT_EXPECT_EQ(test, ctx->mux_ctx.current_parent, 0);
	KUNIT_EXPECT_EQ(test, ctx->notifier.rollbacks, 2);
	KUNIT_EXPECT_EQ(test, n.pre.count, 0);
	KUNIT_EXPECT_EQ(test, n.post.count, 0);
	KUNIT_EXPECT_EQ(test, n.abort.count, 0);
	KUNIT_EXPECT_EQ(test, clk_get_rate(n.clk), DUMMY_CLOCK_RATE_1 / 2);

	ret = clk_set_rate(parent, DUMMY_CLOCK_RATE_1 / 2);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, n.pre.count, 1);
	KUNIT_EXPECT_EQ(test, n.pre.new_rate, DUMMY_CLOCK_RATE_1 / 4);
	KUNIT_EXPECT_EQ(test, n.commits, 1);
	KUNIT_EXPECT_EQ(test, clk_get_rate(n.clk), DUMMY_CLOCK_RATE_1 / 4);

	ret = clk_set_parent(ctx->clk, ctx->new_parent);
	clk_notifier_unregister(n.clk, &n.nb);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, n.pre.count, 2);
	KUNIT_EXPECT_EQ(test, n.pre.new_rate, DUMMY_CLOCK_RATE_2 / 2);
	KUNIT_EXPECT_EQ(test, n.commits, 2);
	KUNIT_EXPECT_EQ(test, clk_get_rate(n.clk), DUMMY_CLOCK_RATE_2 / 2);
}

/* An idle, unmonitored subtree must not prevent changing a shared input. */
static void clk_mux_notifier_idle_pm_test(struct kunit *test)
{
	struct clk_mux_notifier_ctx *ctx = test->priv;
	struct clk_fixed_factor *div;
	struct device *dev;
	struct clk *parent;
	int rate_ret, parent_ret;

	if (!IS_ENABLED(CONFIG_PM)) {
		kunit_skip(test, "requires runtime PM");
		return;
	}

	dev = kunit_device_register(test, "clk-idle-divider-pm");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_EQ(test, devm_pm_runtime_enable(dev), 0);
	div = kunit_kzalloc(test, sizeof(*div), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, div);
	div->mult = 1;
	div->div = 2;
	div->hw.init = CLK_HW_INIT_HW("test-idle-divider", &ctx->mux_ctx.hw,
				       &clk_fixed_factor_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, dev, &div->hw), 0);
	parent = clk_hw_get_clk_kunit(test, &ctx->mux_ctx.parents_ctx[0].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);

	clk_test_fail_pm(test, dev);
	rate_ret = clk_set_rate(parent, DUMMY_CLOCK_RATE_1 / 2);
	parent_ret = clk_set_parent(ctx->clk, ctx->new_parent);
	clk_test_fail_pm(test, NULL);
	KUNIT_EXPECT_EQ(test, rate_ret, 0);
	KUNIT_EXPECT_EQ(test, parent_ret, 0);
	KUNIT_EXPECT_EQ(test, ctx->mux_ctx.current_parent, 1);
	KUNIT_EXPECT_EQ(test, ctx->notifier.commits, 2);
	KUNIT_EXPECT_EQ(test, ctx->notifier.rollbacks, 0);
}

static void clk_test_unregister_hw(void *data)
{
	clk_hw_unregister(data);
}

static void clk_test_disable_unprepare(void *data)
{
	clk_disable_unprepare(data);
}

struct clk_unregister_parent {
	struct clk_dummy_context clock;
	unsigned int prepares;
	unsigned int enables;
	int prepare_error;
	int enable_error;
	bool terminated;
	bool late_call;
};

static int clk_unregister_parent_prepare(struct clk_hw *hw)
{
	struct clk_unregister_parent *parent = container_of(hw, typeof(*parent), clock.hw);

	parent->late_call |= parent->terminated;
	if (parent->prepare_error)
		return parent->prepare_error;
	parent->prepares++;
	return 0;
}

static void clk_unregister_parent_unprepare(struct clk_hw *hw)
{
	struct clk_unregister_parent *parent = container_of(hw, typeof(*parent), clock.hw);

	parent->late_call |= parent->terminated;
	parent->prepares--;
}

static int clk_unregister_parent_enable(struct clk_hw *hw)
{
	struct clk_unregister_parent *parent = container_of(hw, typeof(*parent), clock.hw);

	parent->late_call |= parent->terminated;
	if (parent->enable_error)
		return parent->enable_error;
	parent->enables++;
	return 0;
}

static void clk_unregister_parent_disable(struct clk_hw *hw)
{
	struct clk_unregister_parent *parent = container_of(hw, typeof(*parent), clock.hw);

	parent->late_call |= parent->terminated;
	parent->enables--;
}

static void clk_unregister_parent_terminate(struct clk_hw *hw)
{
	struct clk_unregister_parent *parent = container_of(hw, typeof(*parent), clock.hw);

	parent->terminated = true;
}

static const struct clk_ops clk_unregister_parent_ops = {
	.recalc_rate = clk_dummy_recalc_rate,
	.prepare = clk_unregister_parent_prepare,
	.unprepare = clk_unregister_parent_unprepare,
	.enable = clk_unregister_parent_enable,
	.disable = clk_unregister_parent_disable,
	.terminate = clk_unregister_parent_terminate,
};

static const struct clk_unregister_test_param {
	const char *desc;
	unsigned long flags;
	bool prepared;
	bool enabled;
	bool exclusive;
} clk_unregister_test_params[] = {
	{ .desc = "idle" },
	{ .desc = "prepared", .prepared = true },
	{ .desc = "enabled", .prepared = true, .enabled = true },
	{ .desc = "prepared parent enable", .flags = CLK_OPS_PARENT_ENABLE, .prepared = true },
	{ .desc = "enabled parent enable", .flags = CLK_OPS_PARENT_ENABLE,
	  .prepared = true, .enabled = true },
	{ .desc = "parent gated", .flags = CLK_SET_PARENT_GATE, .prepared = true },
	{ .desc = "rate gated", .flags = CLK_SET_RATE_GATE, .prepared = true, .enabled = true },
	{ .desc = "exclusive", .prepared = true, .enabled = true, .exclusive = true },
};
KUNIT_ARRAY_PARAM_DESC(clk_unregister, clk_unregister_test_params, desc)

static const struct clk_adoption_test_param {
	const char *desc;
	unsigned long flags;
	bool fail_enable;
} clk_adoption_test_params[] = {
	{ .desc = "prepare failure" },
	{ .desc = "enable failure", .fail_enable = true },
	{ .desc = "rate-gated prepare failure", .flags = CLK_SET_RATE_GATE },
	{ .desc = "rate-gated enable failure", .flags = CLK_SET_RATE_GATE,
	  .fail_enable = true },
	{ .desc = "parent-gated prepare failure", .flags = CLK_SET_PARENT_GATE },
	{ .desc = "parent-gated enable failure", .flags = CLK_SET_PARENT_GATE,
	  .fail_enable = true },
	{ .desc = "parent-enabled prepare failure", .flags = CLK_OPS_PARENT_ENABLE },
	{ .desc = "parent-enabled enable failure", .flags = CLK_OPS_PARENT_ENABLE,
	  .fail_enable = true },
};
KUNIT_ARRAY_PARAM_DESC(clk_adoption, clk_adoption_test_params, desc)

static const struct clk_adoption_test_param clk_migration_test_params[] = {
	{ .desc = "prepare failure" },
	{ .desc = "enable failure", .fail_enable = true },
	{ .desc = "parent-enabled prepare failure", .flags = CLK_OPS_PARENT_ENABLE },
	{ .desc = "parent-enabled enable failure", .flags = CLK_OPS_PARENT_ENABLE,
	  .fail_enable = true },
};
KUNIT_ARRAY_PARAM_DESC(clk_migration, clk_migration_test_params, desc)

static void clk_mux_notifier_failed_adoption_check(struct kunit *test, bool replace)
{
	const struct clk_adoption_test_param *param = test->param_value;
	struct clk_unregister_parent *provider;
	struct clk_hw *gate, *trigger;
	struct clk *clk, *trigger_clk;

	provider = kunit_kzalloc(test, sizeof(*provider), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, provider);
	gate = kunit_kzalloc(test, sizeof(*gate), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, gate);
	gate->init = CLK_HW_INIT("test-failed-adoption-gate", "test-failed-adoption-parent",
				 &empty_clk_ops, param->flags);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, gate), 0);
	clk = clk_hw_get_clk_kunit(test, gate, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, clk);
	KUNIT_ASSERT_EQ(test, clk_prepare_enable(clk), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, clk_test_disable_unprepare, clk), 0);

	if (param->fail_enable)
		provider->enable_error = -EIO;
	else
		provider->prepare_error = -EIO;
	provider->clock.rate = DUMMY_CLOCK_RATE_1;
	provider->clock.hw.init = CLK_HW_INIT_NO_PARENT("test-failed-adoption-parent",
						      &clk_unregister_parent_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register(NULL, &provider->clock.hw), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, clk_test_unregister_hw,
						      &provider->clock.hw), 0);
	KUNIT_EXPECT_NULL(test, clk_hw_get_parent(gate));
	KUNIT_EXPECT_EQ(test, provider->prepares, 0);
	KUNIT_EXPECT_EQ(test, provider->enables, 0);
	KUNIT_EXPECT_TRUE(test, clk_hw_is_prepared(gate));
	KUNIT_EXPECT_TRUE(test, clk_hw_is_enabled(gate));

	/* Unrelated registrations must not retry a known failing provider. */
	provider->prepare_error = 0;
	provider->enable_error = 0;
	trigger = kunit_kzalloc(test, sizeof(*trigger), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, trigger);
	trigger->init = CLK_HW_INIT_NO_PARENT("test-adoption-retry", &empty_clk_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, trigger), 0);
	trigger_clk = clk_hw_get_clk_kunit(test, trigger, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, trigger_clk);
	KUNIT_EXPECT_NULL(test, clk_hw_get_parent(gate));
	if (param->flags & (CLK_SET_RATE_GATE | CLK_SET_PARENT_GATE)) {
		/* Repair must not bypass protection for a different source. */
		KUNIT_EXPECT_EQ(test, clk_set_parent(clk, trigger_clk), -EBUSY);
		KUNIT_EXPECT_NULL(test, clk_hw_get_parent(gate));
	}
	if (replace) {
		kunit_remove_action(test, clk_test_unregister_hw, &provider->clock.hw);
		clk_hw_unregister(&provider->clock.hw);
		provider->terminated = false;
		provider->clock.hw.init = CLK_HW_INIT_NO_PARENT("test-failed-adoption-parent",
							      &clk_unregister_parent_ops, 0);
		KUNIT_ASSERT_EQ(test, clk_hw_register(NULL, &provider->clock.hw), 0);
		KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, clk_test_unregister_hw,
							      &provider->clock.hw), 0);
	} else {
		struct clk *provider_clk;
		struct clk_mux_notifier n = {
			.nb.notifier_call = clk_mux_notifier_callback,
			.test = test,
			.clk = clk,
			.veto = true,
		};

		/* Explicit repair must predict rates and notify consumers. */
		provider_clk = clk_hw_get_clk_kunit(test, &provider->clock.hw, NULL);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, provider_clk);
		KUNIT_ASSERT_EQ(test, clk_notifier_register(clk, &n.nb), 0);
		KUNIT_EXPECT_EQ(test, clk_set_parent(clk, provider_clk), -EBUSY);
		KUNIT_EXPECT_NULL(test, clk_hw_get_parent(gate));
		KUNIT_EXPECT_EQ(test, provider->prepares, 0);
		KUNIT_EXPECT_EQ(test, provider->enables, 0);
		KUNIT_EXPECT_EQ(test, n.pre.count, 1);
		KUNIT_EXPECT_EQ(test, n.pre.old_rate, 0);
		KUNIT_EXPECT_EQ(test, n.pre.new_rate, DUMMY_CLOCK_RATE_1);
		KUNIT_EXPECT_EQ(test, n.abort.count, 1);
		KUNIT_EXPECT_EQ(test, n.post.count, 0);

		n.veto = false;
		KUNIT_EXPECT_EQ(test, clk_set_parent(clk, provider_clk), 0);
		clk_notifier_unregister(clk, &n.nb);
		KUNIT_EXPECT_EQ(test, n.pre.count, 2);
		KUNIT_EXPECT_EQ(test, n.post.count, 1);
		KUNIT_EXPECT_EQ(test, n.post.new_rate, DUMMY_CLOCK_RATE_1);
		KUNIT_EXPECT_EQ(test, clk_get_rate(clk), DUMMY_CLOCK_RATE_1);
	}
	KUNIT_EXPECT_PTR_EQ(test, clk_hw_get_parent(gate), &provider->clock.hw);
	KUNIT_EXPECT_EQ(test, provider->prepares, 1);
	KUNIT_EXPECT_EQ(test, provider->enables, 1);

	kunit_remove_action(test, clk_test_disable_unprepare, clk);
	clk_disable_unprepare(clk);
	KUNIT_EXPECT_EQ(test, provider->prepares, 0);
	KUNIT_EXPECT_EQ(test, provider->enables, 0);
}

static void clk_mux_notifier_failed_adoption_test(struct kunit *test)
{
	clk_mux_notifier_failed_adoption_check(test, false);
}

static void clk_mux_notifier_failed_adoption_replacement_test(struct kunit *test)
{
	clk_mux_notifier_failed_adoption_check(test, true);
}

/* Explicit orphan adoption repair must propagate descendant runtime-PM errors. */
static void clk_mux_notifier_explicit_adoption_pm_test(struct kunit *test)
{
	struct clk_unregister_parent *provider;
	struct clk_mux_notifier gate_n = {
		.nb.notifier_call = clk_mux_notifier_callback,
		.test = test,
	};
	struct clk_mux_notifier div_n = {
		.nb.notifier_call = clk_mux_notifier_callback,
		.test = test,
	};
	struct clk_fixed_factor *div;
	struct clk_hw *gate;
	struct device *dev;
	struct clk *clk, *div_clk, *provider_clk;
	int ret;

	if (!IS_ENABLED(CONFIG_PM)) {
		kunit_skip(test, "requires runtime PM");
		return;
	}

	provider = kunit_kzalloc(test, sizeof(*provider), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, provider);
	gate = kunit_kzalloc(test, sizeof(*gate), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, gate);
	gate->init = CLK_HW_INIT("test-explicit-adopt-gate", "test-explicit-adopt-parent",
				 &empty_clk_ops, CLK_SET_PARENT_GATE);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, gate), 0);
	clk = clk_hw_get_clk_kunit(test, gate, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, clk);
	KUNIT_ASSERT_EQ(test, clk_prepare_enable(clk), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, clk_test_disable_unprepare, clk), 0);

	dev = kunit_device_register(test, "clk-explicit-adopt-pm");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_EQ(test, devm_pm_runtime_enable(dev), 0);
	div = kunit_kzalloc(test, sizeof(*div), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, div);
	div->mult = 1;
	div->div = 2;
	div->hw.init = CLK_HW_INIT_HW("test-explicit-adopt-div", gate,
				      &clk_fixed_factor_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, dev, &div->hw), 0);
	div_clk = clk_hw_get_clk_kunit(test, &div->hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, div_clk);

	provider->prepare_error = -EIO;
	provider->clock.rate = DUMMY_CLOCK_RATE_1;
	provider->clock.hw.init = CLK_HW_INIT_NO_PARENT("test-explicit-adopt-parent",
							&clk_unregister_parent_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register(NULL, &provider->clock.hw), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, clk_test_unregister_hw,
							&provider->clock.hw), 0);
	provider_clk = clk_hw_get_clk_kunit(test, &provider->clock.hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, provider_clk);
	KUNIT_EXPECT_NULL(test, clk_hw_get_parent(gate));
	provider->prepare_error = 0;

	gate_n.clk = clk;
	div_n.clk = div_clk;
	KUNIT_ASSERT_EQ(test, clk_notifier_register(clk, &gate_n.nb), 0);
	ret = clk_notifier_register(div_clk, &div_n.nb);
	if (!ret) {
		clk_test_fail_pm(test, dev);
		KUNIT_EXPECT_EQ(test, clk_set_parent(clk, provider_clk), -EACCES);
		clk_test_fail_pm(test, NULL);
		KUNIT_EXPECT_NULL(test, clk_hw_get_parent(gate));
		KUNIT_EXPECT_EQ(test, provider->prepares, 0);
		KUNIT_EXPECT_EQ(test, clk_get_rate(div_clk), 0);
		KUNIT_EXPECT_EQ(test, gate_n.pre.count, 1);
		KUNIT_EXPECT_EQ(test, gate_n.abort.count, 1);
		KUNIT_EXPECT_EQ(test, div_n.pre.count, 0);

		KUNIT_EXPECT_EQ(test, clk_set_parent(clk, provider_clk), 0);
		KUNIT_EXPECT_PTR_EQ(test, clk_hw_get_parent(gate), &provider->clock.hw);
		KUNIT_EXPECT_EQ(test, clk_get_rate(div_clk), DUMMY_CLOCK_RATE_1 / 2);
		KUNIT_EXPECT_EQ(test, gate_n.post.count, 1);
		KUNIT_EXPECT_EQ(test, div_n.post.count, 1);
		KUNIT_EXPECT_EQ(test, div_n.post.new_rate, DUMMY_CLOCK_RATE_1 / 2);
		clk_notifier_unregister(div_clk, &div_n.nb);
	}
	clk_notifier_unregister(clk, &gate_n.nb);
	KUNIT_ASSERT_EQ(test, ret, 0);

	kunit_remove_action(test, clk_test_disable_unprepare, clk);
	clk_disable_unprepare(clk);
	KUNIT_EXPECT_EQ(test, provider->prepares, 0);
	KUNIT_EXPECT_EQ(test, provider->enables, 0);
}

/* Only replacing or adopting the failed source may clear suppression. */
static void clk_mux_notifier_adoption_identity_check(struct kunit *test, bool evict)
{
	static const char * const parents[] = { "adoption-selected", "adoption-unused" };
	struct clk_unregister_parent *provider;
	struct clk_multiple_parent_ctx *mux;
	struct clk_hw *unused, *trigger;
	struct clk *clk, *unused_clk, *provider_clk;

	unused = kunit_kzalloc(test, sizeof(*unused), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, unused);
	unused->init = CLK_HW_INIT_NO_PARENT(parents[1], &empty_clk_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register(NULL, unused), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, clk_test_unregister_hw, unused), 0);
	mux = kunit_kzalloc(test, sizeof(*mux), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mux);
	mux->hw.init = CLK_HW_INIT_PARENTS("adoption-identity", parents,
					 &clk_multiple_parents_mux_ops,
					 evict ? CLK_SET_PARENT_GATE : 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &mux->hw), 0);
	clk = clk_hw_get_clk_kunit(test, &mux->hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, clk);
	KUNIT_ASSERT_EQ(test, clk_prepare_enable(clk), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, clk_test_disable_unprepare, clk), 0);

	provider = kunit_kzalloc(test, sizeof(*provider), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, provider);
	provider->prepare_error = -EIO;
	provider->clock.rate = DUMMY_CLOCK_RATE_1;
	provider->clock.hw.init = CLK_HW_INIT_NO_PARENT(parents[0], &clk_unregister_parent_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &provider->clock.hw), 0);
	provider_clk = clk_hw_get_clk_kunit(test, &provider->clock.hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, provider_clk);
	KUNIT_EXPECT_NULL(test, clk_hw_get_parent(&mux->hw));
	unused_clk = clk_hw_get_clk(unused, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, unused_clk);
	KUNIT_EXPECT_TRUE(test, clk_has_parent(clk, unused_clk));
	if (evict) {
		/* Gated repair must not allow switching to another valid parent. */
		KUNIT_EXPECT_EQ(test, clk_set_parent(clk, unused_clk), -EBUSY);
		KUNIT_EXPECT_NULL(test, clk_hw_get_parent(&mux->hw));
		clk_put(unused_clk);
		kunit_remove_action(test, clk_test_unregister_hw, unused);
		clk_hw_unregister(unused);
	} else {
		mux->fail_set_parent = true;
		KUNIT_EXPECT_EQ(test, clk_set_parent(clk, unused_clk), -EIO);
		KUNIT_EXPECT_NULL(test, clk_hw_get_parent(&mux->hw));
		KUNIT_EXPECT_EQ(test, mux->current_parent, 0);
		mux->fail_set_parent = false;
		clk_put(unused_clk);
	}

	provider->prepare_error = 0;
	trigger = kunit_kzalloc(test, sizeof(*trigger), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, trigger);
	trigger->init = CLK_HW_INIT_NO_PARENT("adoption-unrelated", &empty_clk_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, trigger), 0);
	KUNIT_EXPECT_NULL(test, clk_hw_get_parent(&mux->hw));
	KUNIT_EXPECT_EQ(test, provider->prepares, 0);
	/* Explicit repair must attach without invoking ops->set_parent(). */
	mux->fail_set_parent = true;
	KUNIT_EXPECT_EQ(test, clk_set_parent(clk, provider_clk), 0);
	mux->fail_set_parent = false;
	KUNIT_EXPECT_PTR_EQ(test, clk_hw_get_parent(&mux->hw), &provider->clock.hw);
	KUNIT_EXPECT_EQ(test, provider->prepares, 1);
	KUNIT_EXPECT_EQ(test, provider->enables, 1);
	kunit_remove_action(test, clk_test_disable_unprepare, clk);
	clk_disable_unprepare(clk);
	KUNIT_EXPECT_EQ(test, provider->prepares, 0);
	KUNIT_EXPECT_EQ(test, provider->enables, 0);
}

static void clk_mux_notifier_adoption_evict_unused_test(struct kunit *test)
{
	clk_mux_notifier_adoption_identity_check(test, true);
}

static void clk_mux_notifier_adoption_rollback_test(struct kunit *test)
{
	clk_mux_notifier_adoption_identity_check(test, false);
}

static void clk_mux_notifier_failed_migration_test(struct kunit *test)
{
	static const char * const parents[] = { "test-migration-old", "test-migration-new" };
	const struct clk_adoption_test_param *param = test->param_value;
	struct clk_unregister_parent *provider;
	struct clk_multiple_parent_ctx *mux;
	struct clk_mux_notifier n = {
		.nb.notifier_call = clk_mux_notifier_callback,
		.test = test,
	};
	struct clk *clk, *old_parent_clk, *parent_clk;
	int i;

	provider = kunit_kcalloc(test, 2, sizeof(*provider), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, provider);
	for (i = 0; i < 2; i++) {
		provider[i].clock.rate = i ? DUMMY_CLOCK_RATE_2 : DUMMY_CLOCK_RATE_1;
		provider[i].clock.hw.init = CLK_HW_INIT_NO_PARENT(parents[i],
							      &clk_unregister_parent_ops, 0);
		KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &provider[i].clock.hw), 0);
	}
	mux = kunit_kzalloc(test, sizeof(*mux), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mux);
	mux->hw.init = CLK_HW_INIT_PARENTS("test-failed-migration", parents,
					    &clk_multiple_parents_mux_ops, param->flags);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &mux->hw), 0);
	clk = clk_hw_get_clk_kunit(test, &mux->hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, clk);
	old_parent_clk = clk_hw_get_clk_kunit(test, &provider[0].clock.hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, old_parent_clk);
	parent_clk = clk_hw_get_clk_kunit(test, &provider[1].clock.hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent_clk);
	KUNIT_ASSERT_EQ(test, clk_prepare_enable(clk), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, clk_test_disable_unprepare, clk), 0);
	n.clk = clk;
	KUNIT_ASSERT_EQ(test, clk_notifier_register(clk, &n.nb), 0);

	if (param->fail_enable)
		provider[1].enable_error = -EIO;
	else
		provider[1].prepare_error = -EIO;
	KUNIT_EXPECT_EQ(test, clk_set_parent(clk, parent_clk), -EIO);
	KUNIT_EXPECT_EQ(test, clk_set_rate(clk, DUMMY_CLOCK_RATE_2), -EIO);
	KUNIT_EXPECT_EQ(test, mux->current_parent, 0);
	KUNIT_EXPECT_EQ(test, clk_get_rate(clk), DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_EQ(test, n.pre.count, 2);
	KUNIT_EXPECT_EQ(test, n.abort.count, 2);
	KUNIT_EXPECT_EQ(test, n.post.count, 0);
	KUNIT_EXPECT_EQ(test, provider[0].prepares, 1);
	KUNIT_EXPECT_EQ(test, provider[0].enables, 1);
	KUNIT_EXPECT_EQ(test, provider[1].prepares, 0);
	KUNIT_EXPECT_EQ(test, provider[1].enables, 0);
	provider[1].prepare_error = 0;
	provider[1].enable_error = 0;
	KUNIT_EXPECT_EQ(test, clk_set_parent(clk, parent_clk), 0);
	KUNIT_EXPECT_EQ(test, mux->current_parent, 1);
	KUNIT_EXPECT_EQ(test, n.post.count, 1);
	KUNIT_EXPECT_EQ(test, provider[0].prepares, 0);
	KUNIT_EXPECT_EQ(test, provider[0].enables, 0);
	KUNIT_EXPECT_EQ(test, provider[1].prepares, 1);
	KUNIT_EXPECT_EQ(test, provider[1].enables, 1);
	/* Repeat from the old parent to test rate-driven recovery independently. */
	KUNIT_EXPECT_EQ(test, clk_set_parent(clk, old_parent_clk), 0);
	if (param->fail_enable)
		provider[1].enable_error = -EIO;
	else
		provider[1].prepare_error = -EIO;
	KUNIT_EXPECT_EQ(test, clk_set_rate(clk, DUMMY_CLOCK_RATE_2), -EIO);
	KUNIT_EXPECT_EQ(test, mux->current_parent, 0);
	KUNIT_EXPECT_EQ(test, provider[0].prepares, 1);
	KUNIT_EXPECT_EQ(test, provider[0].enables, 1);
	KUNIT_EXPECT_EQ(test, provider[1].prepares, 0);
	KUNIT_EXPECT_EQ(test, provider[1].enables, 0);
	provider[1].prepare_error = 0;
	provider[1].enable_error = 0;
	KUNIT_EXPECT_EQ(test, clk_set_rate(clk, DUMMY_CLOCK_RATE_2), 0);
	KUNIT_EXPECT_EQ(test, mux->current_parent, 1);
	KUNIT_EXPECT_EQ(test, n.post.count, 3);
	KUNIT_EXPECT_EQ(test, provider[0].prepares, 0);
	KUNIT_EXPECT_EQ(test, provider[0].enables, 0);
	KUNIT_EXPECT_EQ(test, provider[1].prepares, 1);
	KUNIT_EXPECT_EQ(test, provider[1].enables, 1);
	clk_notifier_unregister(clk, &n.nb);
}

struct clk_shared_migration_mux {
	struct clk_multiple_parent_ctx mux;
	unsigned int set_rate_calls;
};

struct clk_shared_migration_child {
	struct clk_hw hw;
	unsigned int set_rate_calls;
};

static int clk_shared_migration_determine_rate(struct clk_hw *hw,
					       struct clk_rate_request *req)
{
	req->best_parent_hw = clk_hw_get_parent_by_index(hw, 1);
	req->best_parent_rate = req->rate;
	req->rate = req->rate / 2;
	return 0;
}

static int clk_shared_migration_set_rate(struct clk_hw *hw, unsigned long rate,
					 unsigned long parent_rate)
{
	struct clk_shared_migration_mux *ctx =
		container_of(hw, typeof(*ctx), mux.hw);

	ctx->set_rate_calls++;
	return 0;
}

static const struct clk_ops clk_shared_migration_mux_ops = {
	.get_parent = clk_multiple_parents_mux_get_parent,
	.set_parent = clk_multiple_parents_mux_set_parent,
	.determine_rate = clk_shared_migration_determine_rate,
	.set_rate = clk_shared_migration_set_rate,
};

static int clk_shared_migration_child_set_rate(struct clk_hw *hw,
					       unsigned long rate,
					       unsigned long parent_rate)
{
	struct clk_shared_migration_child *child =
		container_of(hw, typeof(*child), hw);

	child->set_rate_calls++;
	return 0;
}

static const struct clk_ops clk_shared_migration_child_ops = {
	.set_rate = clk_shared_migration_child_set_rate,
};

static const struct clk_ops clk_unregister_passthrough_ops = {
	.prepare = clk_unregister_parent_prepare,
	.unprepare = clk_unregister_parent_unprepare,
	.enable = clk_unregister_parent_enable,
	.disable = clk_unregister_parent_disable,
	.terminate = clk_unregister_parent_terminate,
};

static const struct clk_shared_migration_param {
	const char *desc;
	bool new_parent_first;
	bool fail_enable;
} clk_shared_migration_params[] = {
	{ .desc = "old parent first, prepare failure" },
	{ .desc = "new parent first, prepare failure", .new_parent_first = true },
	{ .desc = "old parent first, enable failure", .fail_enable = true },
	{ .desc = "new parent first, enable failure", .new_parent_first = true,
	  .fail_enable = true },
};
KUNIT_ARRAY_PARAM_DESC(clk_shared_migration, clk_shared_migration_params, desc)

/*
 * When old and proposed parents share an adjustable ancestor and acquiring the
 * proposed parent fails, the surviving subtree must refresh against the old
 * parent's live rate in both sibling traversal orders without applying rates
 * planned for the failed parent.
 */
static void clk_mux_notifier_shared_ancestor_failed_migration_test(struct kunit *test)
{
	static const char * const parents[] = {
		"test-shared-mig-old", "test-shared-mig-new"
	};
	const struct clk_shared_migration_param *param = test->param_value;
	struct clk_dummy_context *top;
	struct clk_unregister_parent *branch;
	struct clk_shared_migration_mux *mux;
	struct clk_shared_migration_child *child;
	struct clk_mux_notifier mux_n = {
		.nb.notifier_call = clk_mux_notifier_callback,
		.test = test,
	};
	struct clk_mux_notifier child_n = {
		.nb.notifier_call = clk_mux_notifier_callback,
		.test = test,
	};
	struct clk *top_clk, *mux_clk, *child_clk;
	int first = param->new_parent_first ? 0 : 1;
	int second = 1 - first;
	int ret;

	top = kunit_kzalloc(test, sizeof(*top), GFP_KERNEL);
	branch = kunit_kcalloc(test, 2, sizeof(*branch), GFP_KERNEL);
	mux = kunit_kzalloc(test, sizeof(*mux), GFP_KERNEL);
	child = kunit_kzalloc(test, sizeof(*child), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, top);
	KUNIT_ASSERT_NOT_NULL(test, branch);
	KUNIT_ASSERT_NOT_NULL(test, mux);
	KUNIT_ASSERT_NOT_NULL(test, child);

	top->rate = DUMMY_CLOCK_RATE_1;
	top->hw.init = CLK_HW_INIT_NO_PARENT("test-shared-mig-top",
					     &clk_dummy_rate_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &top->hw), 0);

	/* hlist_add_head visits the second-registered branch first. */
	branch[first].clock.hw.init = CLK_HW_INIT_HW(parents[first], &top->hw,
						     &clk_unregister_passthrough_ops,
						     CLK_SET_RATE_PARENT);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &branch[first].clock.hw), 0);
	branch[second].clock.hw.init = CLK_HW_INIT_HW(parents[second], &top->hw,
						      &clk_unregister_passthrough_ops,
						      CLK_SET_RATE_PARENT);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &branch[second].clock.hw), 0);

	mux->mux.hw.init = CLK_HW_INIT_PARENTS("test-shared-mig-mux", parents,
					       &clk_shared_migration_mux_ops,
					       CLK_SET_RATE_PARENT);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &mux->mux.hw), 0);
	child->hw.init = CLK_HW_INIT_HW("test-shared-mig-child", &mux->mux.hw,
					&clk_shared_migration_child_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &child->hw), 0);

	top_clk = clk_hw_get_clk_kunit(test, &top->hw, NULL);
	mux_clk = clk_hw_get_clk_kunit(test, &mux->mux.hw, NULL);
	child_clk = clk_hw_get_clk_kunit(test, &child->hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, top_clk);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mux_clk);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, child_clk);
	KUNIT_ASSERT_EQ(test, clk_prepare_enable(child_clk), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, clk_test_disable_unprepare,
							child_clk), 0);

	mux_n.clk = mux_clk;
	child_n.clk = child_clk;
	KUNIT_ASSERT_EQ(test, clk_notifier_register(mux_clk, &mux_n.nb), 0);
	ret = clk_notifier_register(child_clk, &child_n.nb);
	if (!ret) {
		if (param->fail_enable)
			branch[1].enable_error = -EIO;
		else
			branch[1].prepare_error = -EIO;

		KUNIT_EXPECT_EQ(test, clk_set_rate(mux_clk, DUMMY_CLOCK_RATE_2), -EIO);
		KUNIT_EXPECT_EQ(test, mux->mux.current_parent, 0);
		KUNIT_EXPECT_EQ(test, clk_get_rate(top_clk), DUMMY_CLOCK_RATE_2);
		KUNIT_EXPECT_EQ(test, clk_get_rate(mux_clk), DUMMY_CLOCK_RATE_2);
		KUNIT_EXPECT_EQ(test, clk_get_rate(child_clk), DUMMY_CLOCK_RATE_2);
		KUNIT_EXPECT_EQ(test, mux->set_rate_calls, 0);
		KUNIT_EXPECT_EQ(test, child->set_rate_calls, 0);
		KUNIT_EXPECT_EQ(test, mux_n.pre.count, 1);
		KUNIT_EXPECT_EQ(test, mux_n.post.count, 1);
		KUNIT_EXPECT_EQ(test, mux_n.abort.count, 0);
		KUNIT_EXPECT_EQ(test, child_n.pre.count, 1);
		KUNIT_EXPECT_EQ(test, child_n.post.count, 1);
		KUNIT_EXPECT_EQ(test, child_n.abort.count, 0);
		KUNIT_EXPECT_EQ(test, branch[0].prepares, 1);
		KUNIT_EXPECT_EQ(test, branch[0].enables, 1);
		KUNIT_EXPECT_EQ(test, branch[1].prepares, 0);
		KUNIT_EXPECT_EQ(test, branch[1].enables, 0);

		clk_notifier_unregister(child_clk, &child_n.nb);
	}
	clk_notifier_unregister(mux_clk, &mux_n.nb);
	KUNIT_ASSERT_EQ(test, ret, 0);
}

/*
 * A failing migration on an unchanged parent must still detach planned
 * migrations deeper in its subtree so those clocks refresh against their own
 * changing surviving parents instead of receiving stale ABORT notifications.
 */
static void clk_mux_notifier_chained_failed_migration_test(struct kunit *test)
{
	static const char * const mux1_parents[] = {
		"test-chain-mig-root", "test-chain-mig-new"
	};
	static const char * const mux2_parents[] = {
		"test-chain-mig-old2", "test-chain-mig-mid"
	};
	const struct clk_shared_migration_param *param = test->param_value;
	struct clk_dummy_context *top, *root;
	struct clk_unregister_parent *branch;
	struct clk_shared_migration_mux *mux1, *mux2;
	struct clk_hw *mid;
	struct clk_mux_notifier mux1_n = {
		.nb.notifier_call = clk_mux_notifier_callback,
		.test = test,
	};
	struct clk_mux_notifier mux2_n = {
		.nb.notifier_call = clk_mux_notifier_callback,
		.test = test,
	};
	struct clk *top_clk, *mux1_clk, *mux2_clk;
	int first = param->new_parent_first ? 0 : 1;
	int second = 1 - first;
	int ret;

	top = kunit_kzalloc(test, sizeof(*top), GFP_KERNEL);
	root = kunit_kzalloc(test, sizeof(*root), GFP_KERNEL);
	branch = kunit_kcalloc(test, 2, sizeof(*branch), GFP_KERNEL);
	mux1 = kunit_kzalloc(test, sizeof(*mux1), GFP_KERNEL);
	mux2 = kunit_kzalloc(test, sizeof(*mux2), GFP_KERNEL);
	mid = kunit_kzalloc(test, sizeof(*mid), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, top);
	KUNIT_ASSERT_NOT_NULL(test, root);
	KUNIT_ASSERT_NOT_NULL(test, branch);
	KUNIT_ASSERT_NOT_NULL(test, mux1);
	KUNIT_ASSERT_NOT_NULL(test, mux2);
	KUNIT_ASSERT_NOT_NULL(test, mid);

	top->rate = DUMMY_CLOCK_RATE_1;
	top->hw.init = CLK_HW_INIT_NO_PARENT("test-chain-mig-top",
					     &clk_dummy_rate_ops, 0);
	root->rate = DUMMY_CLOCK_RATE_1;
	root->hw.init = CLK_HW_INIT_NO_PARENT("test-chain-mig-root",
					      &clk_dummy_rate_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &top->hw), 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &root->hw), 0);

	/* branch[0] = old2 (mux2's old parent), branch[1] = new (mux1's target). */
	branch[first].clock.hw.init = CLK_HW_INIT_HW(first ? "test-chain-mig-new" :
							     "test-chain-mig-old2",
						     &top->hw,
						     &clk_unregister_passthrough_ops,
						     CLK_SET_RATE_PARENT);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &branch[first].clock.hw), 0);
	branch[second].clock.hw.init = CLK_HW_INIT_HW(second ? "test-chain-mig-new" :
							       "test-chain-mig-old2",
						      &top->hw,
						      &clk_unregister_passthrough_ops,
						      CLK_SET_RATE_PARENT);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &branch[second].clock.hw), 0);

	mux1->mux.hw.init = CLK_HW_INIT_PARENTS("test-chain-mig-mux1", mux1_parents,
						&clk_shared_migration_mux_ops,
						CLK_SET_RATE_PARENT);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &mux1->mux.hw), 0);
	mid->init = CLK_HW_INIT_HW("test-chain-mig-mid", &mux1->mux.hw,
				   &empty_clk_ops, CLK_SET_RATE_PARENT);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, mid), 0);
	mux2->mux.hw.init = CLK_HW_INIT_PARENTS("test-chain-mig-mux2", mux2_parents,
						&clk_shared_migration_mux_ops,
						CLK_SET_RATE_PARENT);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &mux2->mux.hw), 0);

	top_clk = clk_hw_get_clk_kunit(test, &top->hw, NULL);
	mux1_clk = clk_hw_get_clk_kunit(test, &mux1->mux.hw, NULL);
	mux2_clk = clk_hw_get_clk_kunit(test, &mux2->mux.hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, top_clk);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mux1_clk);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mux2_clk);
	KUNIT_ASSERT_EQ(test, clk_prepare_enable(mux1_clk), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, clk_test_disable_unprepare,
							mux1_clk), 0);
	KUNIT_ASSERT_EQ(test, clk_prepare_enable(mux2_clk), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, clk_test_disable_unprepare,
							mux2_clk), 0);

	mux1_n.clk = mux1_clk;
	mux2_n.clk = mux2_clk;
	KUNIT_ASSERT_EQ(test, clk_notifier_register(mux1_clk, &mux1_n.nb), 0);
	ret = clk_notifier_register(mux2_clk, &mux2_n.nb);
	if (!ret) {
		if (param->fail_enable)
			branch[1].enable_error = -EIO;
		else
			branch[1].prepare_error = -EIO;

		KUNIT_EXPECT_EQ(test, clk_set_rate(mux2_clk, DUMMY_CLOCK_RATE_2), -EIO);
		KUNIT_EXPECT_EQ(test, clk_get_rate(top_clk), DUMMY_CLOCK_RATE_2);
		KUNIT_EXPECT_EQ(test, mux1->mux.current_parent, 0);
		KUNIT_EXPECT_EQ(test, mux2->mux.current_parent, 0);
		KUNIT_EXPECT_EQ(test, clk_get_rate(mux1_clk), DUMMY_CLOCK_RATE_1);
		KUNIT_EXPECT_EQ(test, clk_get_rate(mux2_clk), DUMMY_CLOCK_RATE_2);
		KUNIT_EXPECT_EQ(test, mux1->set_rate_calls, 0);
		KUNIT_EXPECT_EQ(test, mux2->set_rate_calls, 0);
		/* mux1 stayed on unchanged root -> ABORT; mux2 stayed on changed old2 -> POST. */
		KUNIT_EXPECT_EQ(test, mux1_n.pre.count, 1);
		KUNIT_EXPECT_EQ(test, mux1_n.post.count, 0);
		KUNIT_EXPECT_EQ(test, mux1_n.abort.count, 1);
		KUNIT_EXPECT_EQ(test, mux2_n.pre.count, 1);
		KUNIT_EXPECT_EQ(test, mux2_n.post.count, 1);
		KUNIT_EXPECT_EQ(test, mux2_n.abort.count, 0);

		clk_notifier_unregister(mux2_clk, &mux2_n.nb);
	}
	clk_notifier_unregister(mux1_clk, &mux1_n.nb);
	KUNIT_ASSERT_EQ(test, ret, 0);
}

/* A failed detach must release the old parent's inherited references. */
static void clk_mux_notifier_unregister_pm_test(struct kunit *test)
{
	const struct clk_unregister_test_param *param = test->param_value;
	struct clk_mux_notifier_ctx *ctx = test->priv;
	struct clk_unregister_parent *provider;
	struct clk_dummy_context *parent;
	struct clk_fixed_factor *div;
	struct clk_hw *gate, *trigger;
	struct clk_mux_notifier n = {
		.nb.notifier_call = clk_mux_notifier_callback,
		.test = test,
	};
	struct device *dev, *parent_dev;
	struct clk *clk, *gate_clk;
	bool prepared = false, enabled = false, exclusive = false;
	int ret;

	if (!IS_ENABLED(CONFIG_PM)) {
		kunit_skip(test, "requires runtime PM");
		return;
	}
	provider = kunit_kzalloc(test, sizeof(*provider), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, provider);
	parent = &provider->clock;
	parent_dev = kunit_device_register(test, "clk-removed-parent-pm");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent_dev);
	KUNIT_ASSERT_EQ(test, devm_pm_runtime_enable(parent_dev), 0);
	parent->rate = DUMMY_CLOCK_RATE_1;
	parent->hw.init = CLK_HW_INIT_NO_PARENT("test-removed-parent",
					    &clk_unregister_parent_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register(parent_dev, &parent->hw), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, clk_test_unregister_hw,
						      &parent->hw), 0);
	gate = kunit_kzalloc(test, sizeof(*gate), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, gate);
	gate->init = CLK_HW_INIT("test-removed-gate", "test-removed-parent",
				 &empty_clk_ops, param->flags);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, gate), 0);
	gate_clk = clk_hw_get_clk_kunit(test, gate, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, gate_clk);

	dev = kunit_device_register(test, "clk-removed-divider-pm");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_EQ(test, devm_pm_runtime_enable(dev), 0);
	div = kunit_kzalloc(test, sizeof(*div), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, div);
	div->mult = 1;
	div->div = 2;
	div->hw.init = CLK_HW_INIT_HW("test-removed-divider", gate,
				       &clk_fixed_factor_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, dev, &div->hw), 0);
	clk = clk_hw_get_clk_kunit(test, &div->hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, clk);
	trigger = kunit_kzalloc(test, sizeof(*trigger), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, trigger);
	trigger->init = CLK_HW_INIT_NO_PARENT("test-after-parent-removal", &empty_clk_ops, 0);
	n.clk = clk;
	KUNIT_ASSERT_EQ(test, clk_notifier_register(clk, &n.nb), 0);

	ctx->tracked_pm_dev = parent_dev;
	if (param->prepared) {
		ret = clk_prepare(gate_clk);
		KUNIT_EXPECT_EQ(test, ret, 0);
		if (ret)
			goto out;
		prepared = true;
	}
	if (param->enabled) {
		ret = clk_enable(gate_clk);
		KUNIT_EXPECT_EQ(test, ret, 0);
		if (ret)
			goto out;
		enabled = true;
	}
	if (param->exclusive) {
		ret = clk_rate_exclusive_get(gate_clk);
		KUNIT_EXPECT_EQ(test, ret, 0);
		if (ret)
			goto out;
		exclusive = true;
	}
	KUNIT_EXPECT_EQ(test, clk_hw_is_prepared(&parent->hw), param->prepared);
	KUNIT_EXPECT_EQ(test, clk_hw_is_enabled(&parent->hw), param->enabled);
	KUNIT_EXPECT_EQ(test, ctx->pm_refs, param->prepared ? 1 : 0);

	clk_test_fail_pm(test, dev);
	kunit_remove_action(test, clk_test_unregister_hw, &parent->hw);
	clk_hw_unregister(&parent->hw);
	clk_test_fail_pm(test, NULL);
	KUNIT_EXPECT_EQ(test, ctx->pm_refs, 0);
	/* Force a fresh orphan lookup before the managed gate is removed. */
	KUNIT_EXPECT_EQ(test, clk_hw_register_kunit(test, NULL, trigger), 0);
	KUNIT_EXPECT_NULL(test, clk_hw_get_parent(gate));
	KUNIT_EXPECT_EQ(test, n.pre.count, 0);
	KUNIT_EXPECT_EQ(test, n.post.count, 1);
	KUNIT_EXPECT_EQ(test, n.guard.cookie, 0);
	KUNIT_EXPECT_TRUE(test, provider->terminated);
	KUNIT_EXPECT_FALSE(test, provider->late_call);
	KUNIT_EXPECT_EQ(test, provider->prepares, 0);
	KUNIT_EXPECT_EQ(test, provider->enables, 0);
	KUNIT_EXPECT_EQ(test, clk_hw_is_prepared(gate), param->prepared);
	KUNIT_EXPECT_EQ(test, clk_hw_is_enabled(gate), param->enabled);
out:
	if (exclusive)
		clk_rate_exclusive_put(gate_clk);
	if (enabled)
		clk_disable(gate_clk);
	if (prepared)
		clk_unprepare(gate_clk);
	ctx->tracked_pm_dev = NULL;
	clk_notifier_unregister(clk, &n.nb);
}

/* Two local votes propagate as one, including across a replacement. */
static void clk_mux_notifier_protected_orphan_test(struct kunit *test)
{
	struct clk_dummy_context parent = { .rate = DUMMY_CLOCK_RATE_1 };
	struct clk_hw *gate;
	struct clk *clk;
	int i, ret;

	gate = kunit_kzalloc(test, sizeof(*gate), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, gate);
	gate->init = CLK_HW_INIT("test-protected-gate", "test-late-parent",
				 &empty_clk_ops, CLK_SET_RATE_GATE);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, gate), 0);
	clk = clk_hw_get_clk_kunit(test, gate, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, clk);
	KUNIT_ASSERT_EQ(test, clk_prepare(clk), 0);
	KUNIT_EXPECT_EQ(test, clk_rate_exclusive_get(clk), 0);
	for (i = 0; i < 2; i++) {
		struct clk *parent_clk;

		parent.hw.init = CLK_HW_INIT_NO_PARENT("test-late-parent",
						       &clk_dummy_rate_ops, 0);
		ret = clk_hw_register(NULL, &parent.hw);
		KUNIT_EXPECT_EQ(test, ret, 0);
		if (ret)
			break;
		parent_clk = clk_hw_get_clk(&parent.hw, NULL);
		KUNIT_EXPECT_FALSE(test, IS_ERR_OR_NULL(parent_clk));
		KUNIT_EXPECT_PTR_EQ(test, clk_hw_get_parent(gate), &parent.hw);
		if (!IS_ERR_OR_NULL(parent_clk)) {
			KUNIT_EXPECT_EQ(test, clk_set_rate(parent_clk, DUMMY_CLOCK_RATE_2),
					-EBUSY);
			if (i) {
				clk_rate_exclusive_put(clk);
				KUNIT_EXPECT_EQ(test,
						clk_set_rate(parent_clk, DUMMY_CLOCK_RATE_2),
						-EBUSY);
				clk_unprepare(clk);
				KUNIT_EXPECT_EQ(test,
						clk_set_rate(parent_clk, DUMMY_CLOCK_RATE_2), 0);
			}
			clk_put(parent_clk);
		} else if (i) {
			clk_rate_exclusive_put(clk);
			clk_unprepare(clk);
		}
		clk_hw_unregister(&parent.hw);
		KUNIT_EXPECT_NULL(test, clk_hw_get_parent(gate));
	}
	if (ret) {
		clk_rate_exclusive_put(clk);
		clk_unprepare(clk);
	}
}

struct clk_detach_test_ctx {
	struct notifier_block nb;
	struct clk_hw *child;
	struct clk_hw *sibling;
	struct clk_hw *survivor;
	struct clk_hw *incoming;
	struct clk_hw *old_parent;
	bool inserted;
};

static int clk_move_on_detach(struct notifier_block *nb, unsigned long action, void *data)
{
	struct clk_detach_test_ctx *ctx = container_of(nb, typeof(*ctx), nb);

	if (action != PRE_RATE_CHANGE)
		return NOTIFY_OK;

	clk_hw_reparent(ctx->sibling, ctx->survivor);
	clk_hw_reparent(ctx->child, ctx->survivor);
	clk_hw_reparent(ctx->incoming, ctx->old_parent);
	ctx->inserted = clk_hw_get_parent(ctx->incoming) == ctx->old_parent;
	return NOTIFY_BAD;
}

/* Both the current and the next link can change during a vetoed detach. */
static void clk_mux_notifier_move_on_detach_test(struct kunit *test)
{
	struct clk_mux_notifier_ctx *ctx = test->priv;
	struct clk_dummy_context parent = { .rate = DUMMY_CLOCK_RATE_1 };
	struct clk_hw *unrelated;
	struct clk_detach_test_ctx move = {
		.nb.notifier_call = clk_move_on_detach,
		.survivor = &ctx->mux_ctx.parents_ctx[1].hw,
	};
	struct clk *child_clk;
	int ret;

	move.child = kunit_kzalloc(test, sizeof(*move.child), GFP_KERNEL);
	move.sibling = kunit_kzalloc(test, sizeof(*move.sibling), GFP_KERNEL);
	move.incoming = kunit_kzalloc(test, sizeof(*move.incoming), GFP_KERNEL);
	unrelated = kunit_kzalloc(test, sizeof(*unrelated), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, move.child);
	KUNIT_ASSERT_NOT_NULL(test, move.sibling);
	KUNIT_ASSERT_NOT_NULL(test, move.incoming);
	KUNIT_ASSERT_NOT_NULL(test, unrelated);
	move.child->init = CLK_HW_INIT("test-first", "test-detach", &empty_clk_ops, 0);
	move.sibling->init = CLK_HW_INIT("test-next", "test-detach", &empty_clk_ops, 0);
	/*
	 * Start orphaned. Only the PRE callback attaches this clock, and
	 * unrelated registrations cannot readopt it after detachment.
	 */
	move.incoming->init = CLK_HW_INIT("test-incoming", "test-detach-missing",
					  &empty_clk_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, move.child), 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, move.sibling), 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, move.incoming), 0);
	child_clk = clk_hw_get_clk_kunit(test, move.child, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, child_clk);
	parent.hw.init = CLK_HW_INIT_NO_PARENT("test-detach", &clk_dummy_rate_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register(NULL, &parent.hw), 0);
	move.old_parent = &parent.hw;
	ret = clk_notifier_register(child_clk, &move.nb);
	clk_hw_unregister(&parent.hw);
	KUNIT_ASSERT_EQ(test, ret, 0);
	clk_notifier_unregister(child_clk, &move.nb);
	unrelated->init = CLK_HW_INIT_NO_PARENT("test-detach-unrelated", &empty_clk_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, unrelated), 0);
	KUNIT_EXPECT_PTR_EQ(test, clk_hw_get_parent(move.child), move.survivor);
	KUNIT_EXPECT_PTR_EQ(test, clk_hw_get_parent(move.sibling), move.survivor);
	KUNIT_EXPECT_TRUE(test, move.inserted);
	KUNIT_EXPECT_NULL(test, clk_hw_get_parent(move.incoming));
}

struct clk_moving_mux {
	struct clk_multiple_parent_ctx mux;
	struct notifier_block parent_nb;
	struct notifier_block nb;
	struct clk_notifier_guard guard;
	unsigned int pre_calls;
	unsigned int set_rate_calls;
	unsigned int completions;
};

static int clk_moving_mux_determine_rate(struct clk_hw *hw, struct clk_rate_request *req)
{
	req->best_parent_hw = clk_hw_get_parent_by_index(hw, 1);
	req->best_parent_rate = req->rate;
	return 0;
}

static int clk_moving_mux_set_rate(struct clk_hw *hw, unsigned long rate,
				   unsigned long parent_rate)
{
	struct clk_moving_mux *ctx = container_of(hw, typeof(*ctx), mux.hw);

	ctx->set_rate_calls++;
	return 0;
}

static const struct clk_ops clk_moving_mux_ops = {
	.get_parent = clk_multiple_parents_mux_get_parent,
	.set_parent = clk_multiple_parents_mux_set_parent,
	.set_rate = clk_moving_mux_set_rate,
	.determine_rate = clk_moving_mux_determine_rate,
};

static int clk_attach_mux(struct notifier_block *nb, unsigned long action, void *data)
{
	struct clk_moving_mux *ctx = container_of(nb, typeof(*ctx), parent_nb);
	struct clk_hw *hw = &ctx->mux.hw;

	if (action != ABORT_RATE_CHANGE)
		clk_hw_reparent(hw, clk_hw_get_parent_by_index(hw, 1));
	return NOTIFY_OK;
}

static int clk_park_mux(struct notifier_block *nb, unsigned long action, void *data)
{
	struct clk_moving_mux *ctx = container_of(nb, typeof(*ctx), nb);
	struct clk_hw *hw = &ctx->mux.hw;

	if (action == PRE_RATE_CHANGE) {
		ctx->pre_calls++;
		if (!clk_notifier_prepare(&ctx->guard, data))
			return NOTIFY_BAD;
	} else {
		if (!clk_notifier_complete(&ctx->guard, data) || action == ABORT_RATE_CHANGE)
			return NOTIFY_OK;
		ctx->completions++;
	}
	clk_hw_reparent(hw, clk_hw_get_parent_by_index(hw, 0));
	return NOTIFY_OK;
}

/* Visit the proposed child once even if callbacks attach and park it. */
static void clk_mux_notifier_moving_child_test(struct kunit *test)
{
	struct clk_mux_notifier_ctx *ctx = test->priv;
	static const char * const names[] = { "parent-0", "parent-1" };
	struct clk_moving_mux *move;
	struct clk_hw *hw;
	struct clk *clk;
	int ret;

	move = kunit_kzalloc(test, sizeof(*move), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, move);
	hw = &move->mux.hw;
	hw->init = CLK_HW_INIT_PARENTS("test-moving-mux", names, &clk_moving_mux_ops,
				       CLK_SET_RATE_PARENT);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, hw), 0);
	clk = clk_hw_get_clk_kunit(test, hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, clk);
	move->parent_nb.notifier_call = clk_attach_mux;
	move->nb.notifier_call = clk_park_mux;
	KUNIT_ASSERT_EQ(test, clk_notifier_register(clk, &move->nb), 0);
	ret = clk_notifier_register(ctx->new_parent, &move->parent_nb);
	if (!ret) {
		ret = clk_set_rate(clk, DUMMY_CLOCK_INIT_RATE);
		clk_notifier_unregister(ctx->new_parent, &move->parent_nb);
	}
	clk_notifier_unregister(clk, &move->nb);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, move->pre_calls, 1);
	KUNIT_EXPECT_EQ(test, move->set_rate_calls, 1);
	KUNIT_EXPECT_EQ(test, move->completions, 1);
	KUNIT_EXPECT_PTR_EQ(test, clk_hw_get_parent(hw), &ctx->mux_ctx.parents_ctx[0].hw);
}

struct clk_nested_rate_test_ctx {
	struct notifier_block nb;
	struct device *dev;
	struct clk *clk;
	unsigned long rate;
	int ret;
	bool active;
};

struct clk_walk_move {
	struct notifier_block nb;
	struct clk *target;
	struct clk *parent;
	unsigned long action;
	bool moved;
	int ret;
};

static int clk_walk_move_callback(struct notifier_block *nb,
				   unsigned long action, void *data)
{
	struct clk_walk_move *move = container_of(nb, typeof(*move), nb);

	if (action == move->action && !move->moved) {
		move->moved = true;
		move->ret = clk_set_parent(move->target, move->parent);
	}
	return NOTIFY_OK;
}

static const struct clk_walk_move_param {
	const char *desc;
	bool move_self;
	bool veto;
	bool post;
} clk_walk_move_params[] = {
	{ .desc = "move next sibling" },
	{ .desc = "move next sibling before veto", .veto = true },
	{ .desc = "move current child", .move_self = true },
	{ .desc = "move current child before veto", .move_self = true, .veto = true },
	{ .desc = "move next sibling during POST", .post = true },
	{ .desc = "move current child during POST", .move_self = true, .post = true },
};
KUNIT_ARRAY_PARAM_DESC(clk_walk_move, clk_walk_move_params, desc)

/* A callback moving either cursor must not hide a remaining child's veto. */
static void clk_mux_notifier_moving_sibling_test(struct kunit *test)
{
	static const char * const parents[] = { "parent-0", "parent-1" };
	static const char * const names[] = { "walk-a", "walk-b", "walk-c" };
	const struct clk_walk_move_param *param = test->param_value;
	struct clk_mux_notifier_ctx *ctx = test->priv;
	struct clk_multiple_parent_ctx *children;
	struct clk_walk_move move = { .nb.notifier_call = clk_walk_move_callback };
	struct clk_mux_notifier n = {
		.nb.notifier_call = clk_mux_notifier_callback,
		.test = test,
		.veto = param->veto,
	};
	struct clk *parent, *first_clk;
	int i, ret;

	children = kunit_kcalloc(test, 3, sizeof(*children), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, children);
	/* Registration prepends, so create C, B, A to visit A first. */
	for (i = 2; i >= 0; i--) {
		children[i].hw.init = CLK_HW_INIT_PARENTS(names[i], parents,
							&clk_multiple_parents_mux_ops, 0);
		KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &children[i].hw), 0);
	}
	parent = clk_hw_get_clk_kunit(test, &ctx->mux_ctx.parents_ctx[0].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);
	first_clk = clk_hw_get_clk_kunit(test, &children[0].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, first_clk);
	move.parent = ctx->new_parent;
	move.action = param->post ? POST_RATE_CHANGE : PRE_RATE_CHANGE;
	move.target = clk_hw_get_clk_kunit(test, &children[param->move_self ? 0 : 1].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, move.target);
	n.clk = clk_hw_get_clk_kunit(test, &children[2].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, n.clk);
	KUNIT_ASSERT_EQ(test, clk_notifier_register(n.clk, &n.nb), 0);
	ret = clk_notifier_register(first_clk, &move.nb);
	if (!ret) {
		ret = clk_set_rate(parent, DUMMY_CLOCK_RATE_2);
		clk_notifier_unregister(first_clk, &move.nb);
	}
	clk_notifier_unregister(n.clk, &n.nb);
	KUNIT_EXPECT_EQ(test, ret, param->veto ? -EBUSY : 0);
	KUNIT_EXPECT_EQ(test, move.ret, 0);
	KUNIT_EXPECT_TRUE(test, move.moved);
	KUNIT_EXPECT_EQ(test, n.pre.count, 1);
	KUNIT_EXPECT_EQ(test, n.post.count, param->veto ? 0 : 1);
	KUNIT_EXPECT_EQ(test, n.abort.count, param->veto ? 1 : 0);
	KUNIT_EXPECT_EQ(test, clk_get_rate(parent),
			param->veto ? DUMMY_CLOCK_RATE_1 : DUMMY_CLOCK_RATE_2);
}

/* A PRE attachment invalidates the outer plan; a POST attachment is complete. */
static void clk_mux_notifier_attaching_subtree_check(struct kunit *test, bool post, bool late)
{
	static const char * const parents[] = { "parent-0", "parent-1" };
	const unsigned long rate = 2 * DUMMY_CLOCK_RATE_1;
	struct clk_mux_notifier_ctx *ctx = test->priv;
	struct clk_walk_move move = { .nb.notifier_call = clk_walk_move_callback };
	struct clk_mux_notifier n = {
		.nb.notifier_call = clk_mux_notifier_callback,
		.test = test,
	};
	struct clk_multiple_parent_ctx *incoming;
	struct clk_fixed_factor *div;
	struct clk *parent, *notified;
	int ret;

	incoming = kunit_kzalloc(test, sizeof(*incoming), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, incoming);
	incoming->current_parent = 1;
	incoming->hw.init = CLK_HW_INIT_PARENTS("test-arriving-subtree", parents,
						&clk_multiple_parents_mux_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &incoming->hw), 0);
	div = kunit_kzalloc(test, sizeof(*div), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, div);
	div->mult = 1;
	div->div = 2;
	div->hw.init = CLK_HW_INIT_HW("test-arriving-leaf", &incoming->hw,
				       &clk_fixed_factor_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &div->hw), 0);
	parent = clk_hw_get_clk_kunit(test, &ctx->mux_ctx.parents_ctx[0].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);
	move.parent = parent;
	move.action = post ? POST_RATE_CHANGE : PRE_RATE_CHANGE;
	move.target = clk_hw_get_clk_kunit(test, &incoming->hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, move.target);
	notified = late ? ctx->clk : parent;
	n.clk = clk_hw_get_clk_kunit(test, &div->hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, n.clk);
	KUNIT_ASSERT_EQ(test, clk_hw_get_rate(&incoming->hw), DUMMY_CLOCK_RATE_2);
	KUNIT_ASSERT_EQ(test, clk_hw_get_rate(&div->hw), DUMMY_CLOCK_RATE_2 / 2);
	KUNIT_ASSERT_EQ(test, clk_notifier_register(n.clk, &n.nb), 0);
	ret = clk_notifier_register(notified, &move.nb);
	if (!ret) {
		ret = clk_set_rate(parent, rate);
		clk_notifier_unregister(notified, &move.nb);
	}
	KUNIT_EXPECT_EQ(test, ret, post ? 0 : -EBUSY);
	KUNIT_EXPECT_EQ(test, move.ret, 0);
	KUNIT_EXPECT_EQ(test, incoming->current_parent, 0);
	KUNIT_EXPECT_EQ(test, clk_hw_get_rate(&incoming->hw), post ? rate : DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_EQ(test, clk_hw_get_rate(&div->hw),
			post ? rate / 2 : DUMMY_CLOCK_RATE_1 / 2);
	KUNIT_EXPECT_EQ(test, n.pre.count, 1);
	KUNIT_EXPECT_EQ(test, n.post.count, 1);
	KUNIT_EXPECT_EQ(test, n.abort.count, 0);
	if (!post) {
		/* The next request includes the attachment and must honor its veto. */
		n.veto = true;
		KUNIT_EXPECT_EQ(test, clk_set_rate(parent, rate), -EBUSY);
		KUNIT_EXPECT_EQ(test, clk_get_rate(parent), DUMMY_CLOCK_RATE_1);
		KUNIT_EXPECT_EQ(test, n.pre.count, 2);
		KUNIT_EXPECT_EQ(test, n.abort.count, 1);
		n.veto = false;
		KUNIT_EXPECT_EQ(test, clk_set_rate(parent, rate), 0);
		KUNIT_EXPECT_EQ(test, clk_hw_get_rate(&div->hw), rate / 2);
		KUNIT_EXPECT_EQ(test, n.pre.count, 3);
		KUNIT_EXPECT_EQ(test, n.post.count, 2);
	}
	clk_notifier_unregister(n.clk, &n.nb);
}

static void clk_mux_notifier_attaching_subtree_test(struct kunit *test)
{
	clk_mux_notifier_attaching_subtree_check(test, false, false);
}

static void clk_mux_notifier_post_attaching_subtree_test(struct kunit *test)
{
	clk_mux_notifier_attaching_subtree_check(test, true, false);
}

static void clk_mux_notifier_late_attaching_subtree_test(struct kunit *test)
{
	clk_mux_notifier_attaching_subtree_check(test, false, true);
}

/* A resume after PRE must not attach an unvalidated subtree to the plan. */
static void clk_mux_notifier_pm_attaching_subtree_test(struct kunit *test)
{
	static const char * const parents[] = { "parent-0", "parent-1" };
	struct clk_mux_notifier_ctx *ctx = test->priv;
	struct clk_mux_notifier n = {
		.nb.notifier_call = clk_mux_notifier_callback,
		.test = test,
	};
	struct clk_multiple_parent_ctx *incoming;
	struct clk_fixed_factor *div;
	struct device *dev;
	struct clk *parent, *target;
	int ret;

	if (!IS_ENABLED(CONFIG_PM)) {
		kunit_skip(test, "requires runtime PM");
		return;
	}
	dev = kunit_device_register(test, "clk-attaching-divider-pm");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_EQ(test, devm_pm_runtime_enable(dev), 0);
	div = kunit_kzalloc(test, sizeof(*div), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, div);
	div->mult = 1;
	div->div = 2;
	div->hw.init = CLK_HW_INIT_HW("test-resuming-divider", &ctx->mux_ctx.hw,
				       &clk_fixed_factor_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, dev, &div->hw), 0);
	incoming = kunit_kzalloc(test, sizeof(*incoming), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, incoming);
	incoming->current_parent = 1;
	incoming->hw.init = CLK_HW_INIT_PARENTS("test-resume-attachment", parents,
						&clk_multiple_parents_mux_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &incoming->hw), 0);
	parent = clk_hw_get_clk_kunit(test, &ctx->mux_ctx.parents_ctx[0].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);
	n.clk = clk_hw_get_clk_kunit(test, &div->hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, n.clk);
	target = clk_hw_get_clk_kunit(test, &incoming->hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, target);
	KUNIT_ASSERT_EQ(test, clk_notifier_register(n.clk, &n.nb), 0);
	ctx->move_pm_dev = dev;
	ctx->pm_move_target = target;
	ctx->pm_move_parent = parent;
	ctx->pm_move_ret = -EINPROGRESS;
	ret = clk_set_rate(parent, 2 * DUMMY_CLOCK_RATE_1);
	ctx->pm_move_target = NULL;
	ctx->move_pm_dev = NULL;
	KUNIT_EXPECT_EQ(test, ret, -EBUSY);
	KUNIT_EXPECT_EQ(test, ctx->pm_move_ret, 0);
	KUNIT_EXPECT_EQ(test, incoming->current_parent, 0);
	KUNIT_EXPECT_EQ(test, clk_get_rate(parent), DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_EQ(test, n.pre.count, 1);
	KUNIT_EXPECT_EQ(test, n.abort.count, 1);
	KUNIT_EXPECT_EQ(test, n.post.count, 0);
	KUNIT_EXPECT_EQ(test, n.guard.cookie, 0);
	KUNIT_EXPECT_EQ(test, clk_set_rate(parent, 2 * DUMMY_CLOCK_RATE_1), 0);
	KUNIT_EXPECT_EQ(test, n.pre.count, 2);
	KUNIT_EXPECT_EQ(test, n.post.count, 1);
	clk_notifier_unregister(n.clk, &n.nb);
}

/* Moving a planned clock onto another changing branch must abort the plan. */
static void clk_mux_notifier_cross_branch_move_test(struct kunit *test)
{
	static const char * const parents[] = { "test-cross-p1", "test-cross-p2" };
	const unsigned long target_rate = 2 * DUMMY_CLOCK_RATE_1;
	struct clk_walk_move move = { .nb.notifier_call = clk_walk_move_callback };
	struct clk_mux_notifier n = {
		.nb.notifier_call = clk_mux_notifier_callback,
		.test = test,
	};
	struct clk_dummy_context *top;
	struct clk_fixed_factor *p1, *p2;
	struct clk_multiple_parent_ctx *mux;
	struct clk *top_clk, *p1_clk, *p2_clk, *mux_clk;
	int ret;

	top = kunit_kzalloc(test, sizeof(*top), GFP_KERNEL);
	p1 = kunit_kzalloc(test, sizeof(*p1), GFP_KERNEL);
	p2 = kunit_kzalloc(test, sizeof(*p2), GFP_KERNEL);
	mux = kunit_kzalloc(test, sizeof(*mux), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, top);
	KUNIT_ASSERT_NOT_NULL(test, p1);
	KUNIT_ASSERT_NOT_NULL(test, p2);
	KUNIT_ASSERT_NOT_NULL(test, mux);

	top->rate = DUMMY_CLOCK_RATE_1;
	top->hw.init = CLK_HW_INIT_NO_PARENT("test-cross-top", &clk_dummy_rate_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &top->hw), 0);

	/* hlist_add_head visits the second-registered branch (p1) first. */
	p2->mult = 1;
	p2->div = 4;
	p2->hw.init = CLK_HW_INIT_HW("test-cross-p2", &top->hw, &clk_fixed_factor_ops,
				     CLK_SET_RATE_PARENT);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &p2->hw), 0);

	p1->mult = 1;
	p1->div = 1;
	p1->hw.init = CLK_HW_INIT_HW("test-cross-p1", &top->hw, &clk_fixed_factor_ops,
				     CLK_SET_RATE_PARENT);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &p1->hw), 0);

	mux->hw.init = CLK_HW_INIT_PARENTS("test-cross-mux", parents,
					   &clk_multiple_parents_mux_ops,
					   CLK_SET_RATE_PARENT);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &mux->hw), 0);

	top_clk = clk_hw_get_clk_kunit(test, &top->hw, NULL);
	p1_clk = clk_hw_get_clk_kunit(test, &p1->hw, NULL);
	p2_clk = clk_hw_get_clk_kunit(test, &p2->hw, NULL);
	mux_clk = clk_hw_get_clk_kunit(test, &mux->hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, top_clk);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, p1_clk);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, p2_clk);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mux_clk);

	n.clk = top_clk;
	move.target = mux_clk;
	move.parent = p2_clk;
	move.action = PRE_RATE_CHANGE;

	/*
	 * Mode A: clk_set_rate(mux) visits p1 -> mux (marking mux pre_visited)
	 * and moves mux ahead of the cursor onto p2; clk_pre_rate_change() must
	 * reject the parent mismatch before returning on pre_visited.
	 */
	KUNIT_ASSERT_EQ(test, clk_notifier_register(top_clk, &n.nb), 0);
	ret = clk_notifier_register(mux_clk, &move.nb);
	if (!ret) {
		ret = clk_set_rate(mux_clk, target_rate);
		clk_notifier_unregister(mux_clk, &move.nb);
	}
	KUNIT_EXPECT_EQ(test, ret, -EBUSY);
	KUNIT_EXPECT_EQ(test, move.ret, 0);
	KUNIT_EXPECT_EQ(test, clk_get_rate(top_clk), DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_EQ(test, mux->current_parent, 1);
	KUNIT_EXPECT_EQ(test, clk_get_rate(mux_clk), DUMMY_CLOCK_RATE_1 / 4);
	KUNIT_EXPECT_EQ(test, n.pre.count, 1);
	KUNIT_EXPECT_EQ(test, n.abort.count, 1);
	KUNIT_EXPECT_EQ(test, n.post.count, 0);

	/*
	 * Mode B: clk_set_rate(top) visits empty p1, then p2 -> mux (marking
	 * mux pre_visited) and moves mux behind the cursor onto p1;
	 * clk_validate_rate_change() must reject the parent mismatch even with
	 * pre_visited already set.
	 */
	move.parent = p1_clk;
	move.moved = false;
	move.ret = 0;
	ret = clk_notifier_register(mux_clk, &move.nb);
	if (!ret) {
		ret = clk_set_rate(top_clk, target_rate);
		clk_notifier_unregister(mux_clk, &move.nb);
	}
	clk_notifier_unregister(top_clk, &n.nb);
	KUNIT_EXPECT_EQ(test, ret, -EBUSY);
	KUNIT_EXPECT_EQ(test, move.ret, 0);
	KUNIT_EXPECT_EQ(test, clk_get_rate(top_clk), DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_EQ(test, mux->current_parent, 0);
	KUNIT_EXPECT_EQ(test, clk_get_rate(mux_clk), DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_EQ(test, n.pre.count, 2);
	KUNIT_EXPECT_EQ(test, n.abort.count, 2);
	KUNIT_EXPECT_EQ(test, n.post.count, 0);
}

struct clk_hw_reparent_move {
	struct notifier_block nb;
	struct clk_hw *target;
	struct clk_hw *parent;
	bool moved;
};

static int clk_hw_reparent_on_pre(struct notifier_block *nb,
				  unsigned long action, void *data)
{
	struct clk_hw_reparent_move *move = container_of(nb, typeof(*move), nb);

	if (action == PRE_RATE_CHANGE && !move->moved) {
		move->moved = true;
		clk_hw_reparent(move->target, move->parent);
	}
	return NOTIFY_OK;
}

/* A migrating clock must power its surviving old-parent path before top changes. */
static void clk_mux_notifier_old_parent_pm_failure_test(struct kunit *test)
{
	static const char * const parents[] = {
		"test-oldpm-old", "test-oldpm-new", "test-oldpm-alt"
	};
	const unsigned long target_rate = DUMMY_CLOCK_RATE_2;
	struct clk_hw_reparent_move move = {
		.nb.notifier_call = clk_hw_reparent_on_pre,
	};
	struct clk_mux_notifier n = {
		.nb.notifier_call = clk_mux_notifier_callback,
		.test = test,
	};
	struct clk_dummy_context *top;
	struct clk_shared_migration_mux *mux;
	struct clk_hw *old_parent, *new_parent, *alt_parent, *leaf;
	struct device *old_dev, *alt_dev;
	struct clk *top_clk, *old_clk, *mux_clk, *leaf_clk;
	int ret;

	if (!IS_ENABLED(CONFIG_PM)) {
		kunit_skip(test, "requires runtime PM");
		return;
	}

	top = kunit_kzalloc(test, sizeof(*top), GFP_KERNEL);
	old_parent = kunit_kzalloc(test, sizeof(*old_parent), GFP_KERNEL);
	new_parent = kunit_kzalloc(test, sizeof(*new_parent), GFP_KERNEL);
	alt_parent = kunit_kzalloc(test, sizeof(*alt_parent), GFP_KERNEL);
	mux = kunit_kzalloc(test, sizeof(*mux), GFP_KERNEL);
	leaf = kunit_kzalloc(test, sizeof(*leaf), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, top);
	KUNIT_ASSERT_NOT_NULL(test, old_parent);
	KUNIT_ASSERT_NOT_NULL(test, new_parent);
	KUNIT_ASSERT_NOT_NULL(test, alt_parent);
	KUNIT_ASSERT_NOT_NULL(test, mux);
	KUNIT_ASSERT_NOT_NULL(test, leaf);

	top->rate = DUMMY_CLOCK_RATE_1;
	top->hw.init = CLK_HW_INIT_NO_PARENT("test-oldpm-top", &clk_dummy_rate_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &top->hw), 0);

	/* hlist_add_head visits new_parent, then old_parent, then alt_parent. */
	alt_dev = kunit_device_register(test, "clk-alt-parent-pm");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, alt_dev);
	KUNIT_ASSERT_EQ(test, devm_pm_runtime_enable(alt_dev), 0);
	alt_parent->init = CLK_HW_INIT_HW("test-oldpm-alt", &top->hw, &empty_clk_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, alt_dev, alt_parent), 0);

	old_dev = kunit_device_register(test, "clk-old-parent-pm");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, old_dev);
	KUNIT_ASSERT_EQ(test, devm_pm_runtime_enable(old_dev), 0);
	old_parent->init = CLK_HW_INIT_HW("test-oldpm-old", &top->hw, &empty_clk_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, old_dev, old_parent), 0);

	new_parent->init = CLK_HW_INIT_HW("test-oldpm-new", &top->hw, &empty_clk_ops,
					  CLK_SET_RATE_PARENT);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, new_parent), 0);

	mux->mux.hw.init = CLK_HW_INIT_PARENTS("test-oldpm-mux", parents,
					       &clk_shared_migration_mux_ops,
					       CLK_SET_RATE_PARENT);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &mux->mux.hw), 0);

	leaf->init = CLK_HW_INIT_HW("test-oldpm-leaf", &mux->mux.hw, &empty_clk_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, leaf), 0);

	top_clk = clk_hw_get_clk_kunit(test, &top->hw, NULL);
	old_clk = clk_hw_get_clk_kunit(test, old_parent, NULL);
	mux_clk = clk_hw_get_clk_kunit(test, &mux->mux.hw, NULL);
	leaf_clk = clk_hw_get_clk_kunit(test, leaf, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, top_clk);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, old_clk);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mux_clk);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, leaf_clk);

	n.clk = leaf_clk;
	KUNIT_ASSERT_EQ(test, clk_notifier_register(leaf_clk, &n.nb), 0);

	/* Phase 1: old_parent resume failure must abort before top changes. */
	clk_test_fail_pm(test, old_dev);
	ret = clk_set_rate(mux_clk, target_rate);
	clk_test_fail_pm(test, NULL);
	KUNIT_EXPECT_EQ(test, ret, -EACCES);
	KUNIT_EXPECT_EQ(test, clk_get_rate(top_clk), DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_EQ(test, mux->mux.current_parent, 0);
	KUNIT_EXPECT_EQ(test, n.pre.count, 1);
	KUNIT_EXPECT_EQ(test, n.abort.count, 1);
	KUNIT_EXPECT_EQ(test, n.rollbacks, 1);
	KUNIT_EXPECT_EQ(test, n.commits, 0);

	/*
	 * Phase 2: moving mux onto unpowered alt_parent after mux collected PM
	 * for old_parent must be rejected during post-resume validation.
	 */
	move.target = &mux->mux.hw;
	move.parent = alt_parent;
	ret = clk_notifier_register(old_clk, &move.nb);
	if (!ret) {
		ret = clk_set_rate(mux_clk, target_rate);
		clk_notifier_unregister(old_clk, &move.nb);
	}
	KUNIT_EXPECT_EQ(test, ret, -EBUSY);
	KUNIT_EXPECT_TRUE(test, move.moved);
	KUNIT_EXPECT_EQ(test, clk_get_rate(top_clk), DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_PTR_EQ(test, clk_hw_get_parent(&mux->mux.hw), alt_parent);
	KUNIT_EXPECT_EQ(test, n.pre.count, 2);
	KUNIT_EXPECT_EQ(test, n.abort.count, 2);
	KUNIT_EXPECT_EQ(test, n.rollbacks, 2);
	KUNIT_EXPECT_EQ(test, n.commits, 0);

	/* Phase 3: with alt_parent powered cleanly, migration succeeds. */
	KUNIT_EXPECT_EQ(test, clk_set_rate(mux_clk, target_rate), 0);
	clk_notifier_unregister(leaf_clk, &n.nb);
	KUNIT_EXPECT_EQ(test, clk_get_rate(top_clk), target_rate);
	KUNIT_EXPECT_EQ(test, mux->mux.current_parent, 1);
	KUNIT_EXPECT_PTR_EQ(test, clk_hw_get_parent(&mux->mux.hw), new_parent);
	KUNIT_EXPECT_EQ(test, n.commits, 1);
	KUNIT_EXPECT_EQ(test, n.rollbacks, 2);
}

/* No further PRE can help once an earlier clock has vetoed the change. */
static void clk_mux_notifier_rate_veto_stops_test(struct kunit *test)
{
	struct clk_mux_notifier_ctx *ctx = test->priv;
	struct clk_mux_notifier n[2] = {};
	struct clk_hw *hw;
	struct clk *parent;
	int i, ret;

	parent = clk_hw_get_clk_kunit(test, &ctx->mux_ctx.parents_ctx[0].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);
	for (i = 0; i < ARRAY_SIZE(n); i++) {
		hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, hw);
		hw->init = CLK_HW_INIT(i ? "test-first-veto" : "test-after-veto",
				       "parent-0", &empty_clk_ops, 0);
		KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, hw), 0);
		n[i].clk = clk_hw_get_clk_kunit(test, hw, NULL);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, n[i].clk);
		n[i].test = test;
		n[i].nb.notifier_call = clk_mux_notifier_callback;
		n[i].veto = i;
	}
	KUNIT_ASSERT_EQ(test, clk_notifier_register(n[0].clk, &n[0].nb), 0);
	ret = clk_notifier_register(n[1].clk, &n[1].nb);
	if (!ret) {
		ret = clk_set_rate(parent, DUMMY_CLOCK_RATE_2);
		clk_notifier_unregister(n[1].clk, &n[1].nb);
	}
	clk_notifier_unregister(n[0].clk, &n[0].nb);
	KUNIT_EXPECT_EQ(test, ret, -EBUSY);
	KUNIT_EXPECT_EQ(test, n[1].pre.count, 1);
	KUNIT_EXPECT_EQ(test, n[1].abort.count, 1);
	KUNIT_EXPECT_EQ(test, n[0].pre.count, 0);
	KUNIT_EXPECT_EQ(test, n[0].abort.count, 0);
	KUNIT_EXPECT_EQ(test, clk_get_rate(parent), DUMMY_CLOCK_RATE_1);
}

static int clk_nested_rate_test_callback(struct notifier_block *nb,
					 unsigned long action, void *data)
{
	struct clk_nested_rate_test_ctx *ctx = container_of(nb, typeof(*ctx), nb);

	if (action != PRE_RATE_CHANGE || ctx->active)
		return NOTIFY_OK;
	ctx->active = true;
	clk_test_fail_pm(kunit_get_current_test(), ctx->dev);
	ctx->ret = clk_set_rate(ctx->clk, ctx->rate);
	clk_test_fail_pm(kunit_get_current_test(), NULL);
	ctx->active = false;
	return NOTIFY_OK;
}

static int clk_nested_mux_determine_rate(struct clk_hw *hw, struct clk_rate_request *req)
{
	req->best_parent_hw = clk_hw_get_parent_by_index(hw, 1);
	req->best_parent_rate = clk_hw_get_rate(req->best_parent_hw);
	req->rate = req->best_parent_rate;
	return 0;
}

static const struct clk_ops clk_nested_mux_ops = {
	.get_parent = clk_multiple_parents_mux_get_parent,
	.set_parent = clk_multiple_parents_mux_set_parent,
	.determine_rate = clk_nested_mux_determine_rate,
};

static void clk_mux_notifier_nested_rate_check(struct kunit *test, bool overlap)
{
	struct clk_mux_notifier_ctx *ctx = test->priv;
	struct clk_nested_rate_test_ctx nested = {
		.nb.notifier_call = clk_nested_rate_test_callback,
		.rate = DUMMY_CLOCK_RATE_1 / 2,
	};
	static const char * const parents[] = { "parent-1", "test-mux" };
	struct clk_multiple_parent_ctx *mux;
	struct clk_fixed_factor *div;
	struct clk_mux_notifier n = {
		.nb.notifier_call = clk_mux_notifier_callback,
		.test = test,
	};
	struct clk *parent;
	struct clk_hw *div_parent;
	int ret;

	if (!IS_ENABLED(CONFIG_PM)) {
		kunit_skip(test, "requires runtime PM");
		return;
	}
	parent = clk_hw_get_clk_kunit(test, &ctx->mux_ctx.parents_ctx[0].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);
	mux = kunit_kzalloc(test, sizeof(*mux), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mux);
	mux->hw.init = CLK_HW_INIT_PARENTS("test-nested-rate-mux", parents,
					   &clk_nested_mux_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &mux->hw), 0);
	nested.clk = clk_hw_get_clk_kunit(test, &mux->hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, nested.clk);
	div_parent = &mux->hw;
	if (overlap) {
		nested.clk = parent;
		div_parent = &ctx->mux_ctx.hw;
	}

	nested.dev = kunit_device_register(test, "clk-nested-divider-pm");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, nested.dev);
	KUNIT_ASSERT_EQ(test, devm_pm_runtime_enable(nested.dev), 0);
	div = kunit_kzalloc(test, sizeof(*div), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, div);
	div->mult = 1;
	div->div = 2;
	div->hw.init = CLK_HW_INIT_HW("test-nested-rate-divider", div_parent,
				       &clk_fixed_factor_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, nested.dev, &div->hw), 0);
	n.clk = clk_hw_get_clk_kunit(test, &div->hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, n.clk);
	KUNIT_ASSERT_EQ(test, clk_notifier_register(n.clk, &n.nb), 0);
	ret = clk_notifier_register(parent, &nested.nb);
	if (!ret) {
		ret = clk_set_rate(parent, DUMMY_CLOCK_RATE_2);
		clk_notifier_unregister(parent, &nested.nb);
	}
	clk_notifier_unregister(n.clk, &n.nb);
	KUNIT_EXPECT_EQ(test, nested.ret, -EACCES);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, ctx->mux_ctx.parents_ctx[0].rate, DUMMY_CLOCK_RATE_2);
	KUNIT_EXPECT_EQ(test, mux->current_parent, 0);
	KUNIT_EXPECT_EQ(test, ctx->notifier.commits, 1);
	KUNIT_EXPECT_EQ(test, n.commits, overlap ? 1 : 0);
}

static void clk_mux_notifier_nested_failed_reparent_test(struct kunit *test)
{
	clk_mux_notifier_nested_rate_check(test, false);
}

static void clk_mux_notifier_nested_failed_rate_test(struct kunit *test)
{
	clk_mux_notifier_nested_rate_check(test, true);
}

struct clk_count_recalc_ctx {
	struct clk_hw hw;
	unsigned int count;
};

static unsigned long clk_count_recalc(struct clk_hw *hw, unsigned long parent_rate)
{
	struct clk_count_recalc_ctx *ctx = container_of(hw, typeof(*ctx), hw);

	ctx->count++;
	return parent_rate;
}

static const struct clk_ops clk_count_recalc_ops = {
	.recalc_rate = clk_count_recalc,
};

static const struct clk_ops clk_forward_rate_ops = {
	.determine_rate = clk_hw_determine_rate_no_reparent,
};

/* A failed parent calculation must not pass stale rates down to providers. */
static void clk_mux_notifier_failed_parent_check(struct kunit *test, const struct clk_ops *ops)
{
	static const char * const parents[] = { "parent-0", "parent-1" };
	struct clk_multiple_parent_ctx *mux;
	struct clk_count_recalc_ctx *child;
	struct clk_hw *leaf;
	struct clk *clk;
	int ret;

	mux = kunit_kzalloc(test, sizeof(*mux), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mux);
	mux->hw.init = CLK_HW_INIT_PARENTS("test-gated-mux", parents,
					   &clk_multiple_parents_mux_ops, CLK_SET_PARENT_GATE);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &mux->hw), 0);
	clk = clk_hw_get_clk_prepared_enabled_kunit(test, &mux->hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, clk);
	leaf = kunit_kzalloc(test, sizeof(*leaf), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, leaf);
	leaf->init = CLK_HW_INIT_HW("test-gated-leaf", &mux->hw, ops, CLK_SET_RATE_PARENT);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, leaf), 0);
	child = kunit_kzalloc(test, sizeof(*child), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, child);
	child->hw.init = CLK_HW_INIT_HW("test-gated-child", leaf, &clk_count_recalc_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, &child->hw), 0);
	clk = clk_hw_get_clk_kunit(test, leaf, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, clk);
	child->count = 0;
	ret = clk_set_rate(clk, DUMMY_CLOCK_RATE_2);
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);
	KUNIT_EXPECT_EQ(test, child->count, 0);
	KUNIT_EXPECT_EQ(test, mux->current_parent, 0);
}

static void clk_mux_notifier_failed_passthrough_parent_test(struct kunit *test)
{
	clk_mux_notifier_failed_parent_check(test, &empty_clk_ops);
}

static void clk_mux_notifier_failed_adjustable_parent_test(struct kunit *test)
{
	clk_mux_notifier_failed_parent_check(test, &clk_forward_rate_ops);
}

/* Reuse the rate plan storage across changes to a large subtree. */
static void clk_mux_notifier_large_subtree_test(struct kunit *test)
{
	struct clk_mux_notifier_ctx *ctx = test->priv;
	struct clk_hw *parent = &ctx->mux_ctx.hw;
	struct clk_hw *child;
	struct clk *clk;
	char name[32];
	int i;

	for (i = 0; i < 12; i++) {
		child = kunit_kzalloc(test, sizeof(*child), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, child);
		snprintf(name, sizeof(name), "test-rate-child-%d", i);
		child->init = CLK_HW_INIT_HW(name, parent, &empty_clk_ops, 0);
		KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, NULL, child), 0);
		parent = child;
	}
	clk = clk_hw_get_clk_kunit(test, &ctx->mux_ctx.parents_ctx[0].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, clk);
	KUNIT_ASSERT_EQ(test, clk_set_rate(clk, DUMMY_CLOCK_RATE_2), 0);
	KUNIT_EXPECT_EQ(test, clk_hw_get_rate(parent), DUMMY_CLOCK_RATE_2);
	KUNIT_ASSERT_EQ(test, clk_set_rate(clk, DUMMY_CLOCK_RATE_1), 0);
	KUNIT_EXPECT_EQ(test, clk_hw_get_rate(parent), DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_EQ(test, ctx->notifier.commits, 2);
}

/* An unmonitored provider can block POST to a divider below it. */
static void clk_mux_notifier_resume_failure_test(struct kunit *test)
{
	struct clk_mux_notifier_ctx *ctx = test->priv;
	struct clk_mux_notifier_child_ctx *child;
	struct clk *parent;
	struct clk_hw *gate, *leaf_gate;
	struct device *dev, *leaf_dev;
	int ret;

	if (!IS_ENABLED(CONFIG_PM)) {
		kunit_skip(test, "requires runtime PM");
		return;
	}

	parent = clk_hw_get_clk_kunit(test, &ctx->mux_ctx.parents_ctx[0].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);

	dev = kunit_device_register(test, "clk-notifier-pm");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_EQ(test, devm_pm_runtime_enable(dev), 0);
	gate = kunit_kzalloc(test, sizeof(*gate), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, gate);
	gate->init = CLK_HW_INIT_HW("test-mux-gate", &ctx->mux_ctx.hw, &empty_clk_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, dev, gate), 0);

	leaf_dev = kunit_device_register(test, "clk-notifier-leaf-pm");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, leaf_dev);
	KUNIT_ASSERT_EQ(test, devm_pm_runtime_enable(leaf_dev), 0);
	leaf_gate = kunit_kzalloc(test, sizeof(*leaf_gate), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, leaf_gate);
	leaf_gate->init = CLK_HW_INIT_HW("test-mux-leaf-gate", gate, &empty_clk_ops, 0);
	KUNIT_ASSERT_EQ(test, clk_hw_register_kunit(test, leaf_dev, leaf_gate), 0);

	child = clk_mux_notifier_create_child(test, leaf_gate);
	KUNIT_ASSERT_EQ(test, clk_notifier_register(child->clk, &child->nb), 0);

	/* The upper provider resumes first; the lower one fails. */
	ctx->tracked_pm_dev = dev;
	clk_test_fail_pm(test, leaf_dev);
	ret = clk_set_rate(parent, DUMMY_CLOCK_RATE_2);
	clk_test_fail_pm(test, NULL);
	KUNIT_EXPECT_EQ(test, ret, -EACCES);
	KUNIT_EXPECT_EQ(test, ctx->pm_refs_at_failure, 1);
	KUNIT_EXPECT_EQ(test, ctx->pm_refs, 0);
	KUNIT_EXPECT_EQ(test, ctx->mux_ctx.parents_ctx[0].rate, DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_EQ(test, clk_get_rate(ctx->clk), DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_EQ(test, ctx->notifier.rollbacks, 1);
	clk_mux_notifier_expect_change(test, &child->pre_rate_change, 1);
	clk_mux_notifier_expect_change(test, &child->abort_rate_change, 1);
	KUNIT_EXPECT_EQ(test, child->div, 1);
	KUNIT_EXPECT_EQ(test, child->post_rate_change.count, 0);

	ret = clk_set_rate(parent, DUMMY_CLOCK_RATE_2);
	clk_notifier_unregister(child->clk, &child->nb);
	KUNIT_EXPECT_EQ(test, ctx->pm_refs, 0);
	ctx->tracked_pm_dev = NULL;
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, ctx->notifier.commits, 1);
	KUNIT_EXPECT_EQ(test, child->post_rate_change.count, 1);
	KUNIT_EXPECT_EQ(test, clk_get_rate(child->clk), DUMMY_CLOCK_RATE_2 / 4);
}

/*
 * A child can run below its requested rate while a limit is in effect.
 * Dropping the limit exposes which rate the core saved across reparenting.
 */
static void clk_mux_notifier_check_request(struct kunit *test, int expected_ret)
{
	struct clk_mux_notifier_ctx *ctx = test->priv;
	const unsigned long request = 120 * HZ_PER_MHZ;
	const unsigned long limit = 100 * HZ_PER_MHZ;
	struct clk_dummy_context *child;
	struct clk *clk;
	int ret;

	child = kunit_kzalloc(test, sizeof(*child), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, child);
	child->rate = DUMMY_CLOCK_INIT_RATE;
	child->hw.init = CLK_HW_INIT_HW("test-mux-child", &ctx->mux_ctx.hw,
					&clk_dummy_rate_ops, 0);
	ret = clk_hw_register_kunit(test, NULL, &child->hw);
	KUNIT_ASSERT_EQ(test, ret, 0);

	clk = clk_hw_get_clk_kunit(test, &child->hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, clk);
	KUNIT_ASSERT_EQ(test, clk_set_max_rate(clk, limit), 0);
	KUNIT_ASSERT_EQ(test, clk_set_rate(clk, request), 0);
	KUNIT_ASSERT_EQ(test, clk_get_rate(clk), limit);

	ret = clk_set_parent(ctx->clk, ctx->new_parent);
	KUNIT_ASSERT_EQ(test, ret, expected_ret);
	KUNIT_EXPECT_EQ(test, ctx->mux_ctx.current_parent, expected_ret ? 0 : 1);
	KUNIT_ASSERT_EQ(test, clk_get_rate(clk), limit);

	KUNIT_ASSERT_EQ(test, clk_drop_range(clk), 0);
	KUNIT_EXPECT_EQ(test, clk_get_rate(clk), expected_ret ? request : limit);
}

static void clk_mux_notifier_veto_keeps_request_test(struct kunit *test)
{
	struct clk_mux_notifier_ctx *ctx = test->priv;

	ctx->notifier.veto = true;
	clk_mux_notifier_check_request(test, -EBUSY);
}

static void clk_mux_notifier_error_keeps_request_test(struct kunit *test)
{
	struct clk_mux_notifier_ctx *ctx = test->priv;

	ctx->mux_ctx.fail_set_parent = true;
	clk_mux_notifier_check_request(test, -EIO);
}

static void clk_mux_notifier_switch_updates_request_test(struct kunit *test)
{
	clk_mux_notifier_check_request(test, 0);
}

static int clk_mux_refresh_child(struct notifier_block *nb, unsigned long action, void *data)
{
	struct clk_mux_notifier_ctx *ctx = container_of(nb, struct clk_mux_notifier_ctx, parent_nb);
	struct clk_mux_notifier *n = &ctx->notifier;

	/* Refresh the mux rate before the outer walk reaches it. */
	if (action == POST_RATE_CHANGE) {
		clk_hw_reparent(&ctx->mux_ctx.hw, &ctx->mux_ctx.parents_ctx[0].hw);

		/* The nested POST must leave the preparation for the outer POST. */
		clk_mux_notifier_expect_change(n->test, &n->post, 1);
		KUNIT_EXPECT_EQ(n->test, n->commits, 0);
	}

	return NOTIFY_OK;
}

static void clk_mux_notifier_nested_post_test(struct kunit *test)
{
	struct clk_mux_notifier_ctx *ctx = test->priv;
	struct clk *parent;
	int ret;

	parent = clk_hw_get_clk_kunit(test, &ctx->mux_ctx.parents_ctx[0].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);
	ctx->parent_nb.notifier_call = clk_mux_refresh_child;
	ret = clk_notifier_register(parent, &ctx->parent_nb);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ret = clk_set_rate(parent, DUMMY_CLOCK_RATE_2);
	clk_notifier_unregister(parent, &ctx->parent_nb);
	KUNIT_ASSERT_EQ(test, ret, 0);

	/* Only the outer POST should complete the mux's preparation. */
	KUNIT_EXPECT_EQ(test, clk_get_rate(ctx->clk), DUMMY_CLOCK_RATE_2);
	clk_mux_notifier_expect_change(test, &ctx->notifier.pre, 1);
	clk_mux_notifier_expect_change(test, &ctx->notifier.post, 2);
	KUNIT_EXPECT_EQ(test, ctx->notifier.commits, 1);
	KUNIT_EXPECT_EQ(test, ctx->notifier.abort.count, 0);
}

struct clk_nested_parent_ctx {
	struct clk_multiple_parent_ctx mux;
	struct clk_hw *parent;
	struct notifier_block nb;
	struct kunit *test;
	bool nested;
	int nested_ret;
	unsigned int aborts;
};

static int clk_nested_parent_callback(struct notifier_block *nb,
				      unsigned long action, void *data)
{
	struct clk_nested_parent_ctx *ctx = container_of(nb, struct clk_nested_parent_ctx, nb);
	struct clk_notifier_data *cnd = data;
	unsigned long new_rate = ctx->nested ? DUMMY_CLOCK_RATE_1 : DUMMY_CLOCK_RATE_2;

	KUNIT_EXPECT_EQ(ctx->test, cnd->old_rate, DUMMY_CLOCK_RATE_1);
	KUNIT_EXPECT_EQ(ctx->test, cnd->new_rate, new_rate);
	if (action == ABORT_RATE_CHANGE) {
		ctx->aborts++;
		return NOTIFY_OK;
	}

	KUNIT_EXPECT_EQ(ctx->test, action, PRE_RATE_CHANGE);
	if (!ctx->nested) {
		ctx->nested = true;
		ctx->nested_ret = clk_hw_set_parent(&ctx->mux.hw, ctx->parent);
		ctx->nested = false;
	}

	return NOTIFY_BAD;
}

/* Veto two overlapping changes to the same clock with different proposals. */
static void clk_mux_notifier_nested_parent_test(struct kunit *test)
{
	struct clk_mux_notifier_ctx *ctx = test->priv;
	static const char * const parents[] = { "test-mux", "parent-0" };
	struct clk_nested_parent_ctx *child;
	struct clk *clk;
	int ret;

	child = kunit_kzalloc(test, sizeof(*child), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, child);
	child->test = test;
	child->parent = &ctx->mux_ctx.parents_ctx[0].hw;
	child->nb.notifier_call = clk_nested_parent_callback;
	child->mux.hw.init = CLK_HW_INIT_PARENTS("nested-mux", parents,
						 &clk_multiple_parents_mux_ops, 0);
	ret = clk_hw_register_kunit(test, NULL, &child->mux.hw);
	KUNIT_ASSERT_EQ(test, ret, 0);
	clk = clk_hw_get_clk_kunit(test, &child->mux.hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, clk);

	ret = clk_notifier_register(clk, &child->nb);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ret = clk_set_parent(ctx->clk, ctx->new_parent);
	clk_notifier_unregister(clk, &child->nb);

	clk_mux_notifier_expect_vetoed(test, ret, 1);
	KUNIT_EXPECT_EQ(test, child->mux.current_parent, 0);
	/* A failed nested allocation stops before the inner PRE. */
	if (child->nested_ret == -ENOMEM) {
		KUNIT_EXPECT_EQ(test, child->aborts, 1);
		return;
	}

	KUNIT_EXPECT_EQ(test, child->nested_ret, -EBUSY);
	KUNIT_EXPECT_EQ(test, child->aborts, 2);
}

struct clk_guard_test_ctx {
	struct notifier_block nb;
	struct clk_notifier_guard guard;
	struct clk *clk;
	struct kunit *test;
	int nested_ret;
	unsigned int vetoes;
	unsigned int ignored_aborts;
	unsigned int ignored_posts;
	unsigned int rollbacks;
};

static int clk_guard_nested_callback(struct notifier_block *nb, unsigned long action, void *data)
{
	struct clk_guard_test_ctx *state = container_of(nb, struct clk_guard_test_ctx, nb);
	struct clk_mux_notifier_ctx *ctx = state->test->priv;
	struct clk_notifier_data *cnd = data;

	KUNIT_EXPECT_PTR_EQ(state->test, cnd->clk, state->clk);
	switch (action) {
	case PRE_RATE_CHANGE:
		if (!clk_notifier_prepare(&state->guard, data)) {
			state->vetoes++;
			return NOTIFY_BAD;
		}

		/* A provider POST and an identical inner proposal are both independent. */
		clk_hw_reparent(&ctx->mux_ctx.hw, &ctx->mux_ctx.parents_ctx[0].hw);
		state->nested_ret = clk_hw_set_parent(&ctx->mux_ctx.hw,
						      &ctx->mux_ctx.parents_ctx[1].hw);
		KUNIT_EXPECT_TRUE(state->test, clk_notifier_is_prepared(&state->guard, data));
		break;
	case POST_RATE_CHANGE:
		if (!clk_notifier_complete(&state->guard, data))
			state->ignored_posts++;
		break;
	case ABORT_RATE_CHANGE:
		if (clk_notifier_complete(&state->guard, data))
			state->rollbacks++;
		else
			state->ignored_aborts++;
		break;
	}

	/* Completion must continue on the other handle despite this error. */
	return action == PRE_RATE_CHANGE ? NOTIFY_OK : NOTIFY_BAD;
}

static void clk_mux_notifier_guard_nested_test(struct kunit *test)
{
	struct clk_mux_notifier_ctx *ctx = test->priv;
	struct clk_guard_test_ctx state = {
		.nb.notifier_call = clk_guard_nested_callback,
		.test = test,
	};
	int ret;

	ctx->notifier.veto = true;
	/* The most recently registered handle sees PRE before the veto. */
	state.clk = clk_hw_get_clk_kunit(test, &ctx->mux_ctx.hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, state.clk);
	KUNIT_ASSERT_PTR_NE(test, state.clk, ctx->clk);
	ret = clk_notifier_register(state.clk, &state.nb);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ret = clk_set_parent(ctx->clk, ctx->new_parent);
	clk_notifier_unregister(state.clk, &state.nb);

	KUNIT_EXPECT_EQ(test, ret, -EBUSY);
	KUNIT_EXPECT_EQ(test, state.ignored_posts, 1);
	KUNIT_EXPECT_EQ(test, state.rollbacks, 1);
	KUNIT_EXPECT_EQ(test, ctx->notifier.post.count, 1);
	if (state.nested_ret == -ENOMEM) {
		KUNIT_EXPECT_EQ(test, state.vetoes, 0);
		KUNIT_EXPECT_EQ(test, state.ignored_aborts, 0);
		KUNIT_EXPECT_EQ(test, ctx->notifier.abort.count, 1);
		return;
	}

	KUNIT_EXPECT_EQ(test, state.nested_ret, -EBUSY);
	KUNIT_EXPECT_EQ(test, state.vetoes, 1);
	KUNIT_EXPECT_EQ(test, state.ignored_aborts, 1);
	KUNIT_EXPECT_EQ(test, ctx->notifier.abort.count, 2);
}

static struct kunit_case clk_mux_notifier_test_cases[] = {
	KUNIT_CASE(clk_mux_notifier_set_parent_test),
	KUNIT_CASE(clk_mux_notifier_peer_veto_test),
	KUNIT_CASE(clk_mux_notifier_set_parent_abort_child_test),
	KUNIT_CASE(clk_mux_notifier_compensated_rate_test),
	KUNIT_CASE(clk_mux_notifier_recalc_failure_test),
	KUNIT_CASE(clk_mux_notifier_idle_pm_test),
	KUNIT_CASE_PARAM(clk_mux_notifier_unregister_pm_test, clk_unregister_gen_params),
	KUNIT_CASE_PARAM(clk_mux_notifier_failed_adoption_test, clk_adoption_gen_params),
	KUNIT_CASE_PARAM(clk_mux_notifier_failed_adoption_replacement_test,
			 clk_adoption_gen_params),
	KUNIT_CASE(clk_mux_notifier_explicit_adoption_pm_test),
	KUNIT_CASE(clk_mux_notifier_adoption_evict_unused_test),
	KUNIT_CASE(clk_mux_notifier_adoption_rollback_test),
	KUNIT_CASE_PARAM(clk_mux_notifier_failed_migration_test, clk_migration_gen_params),
	KUNIT_CASE_PARAM(clk_mux_notifier_shared_ancestor_failed_migration_test,
			 clk_shared_migration_gen_params),
	KUNIT_CASE_PARAM(clk_mux_notifier_chained_failed_migration_test,
			 clk_shared_migration_gen_params),
	KUNIT_CASE(clk_mux_notifier_protected_orphan_test),
	KUNIT_CASE(clk_mux_notifier_move_on_detach_test),
	KUNIT_CASE(clk_mux_notifier_moving_child_test),
	KUNIT_CASE_PARAM(clk_mux_notifier_moving_sibling_test, clk_walk_move_gen_params),
	KUNIT_CASE(clk_mux_notifier_attaching_subtree_test),
	KUNIT_CASE(clk_mux_notifier_post_attaching_subtree_test),
	KUNIT_CASE(clk_mux_notifier_late_attaching_subtree_test),
	KUNIT_CASE(clk_mux_notifier_pm_attaching_subtree_test),
	KUNIT_CASE(clk_mux_notifier_cross_branch_move_test),
	KUNIT_CASE(clk_mux_notifier_old_parent_pm_failure_test),
	KUNIT_CASE(clk_mux_notifier_rate_veto_stops_test),
	KUNIT_CASE(clk_mux_notifier_nested_failed_reparent_test),
	KUNIT_CASE(clk_mux_notifier_nested_failed_rate_test),
	KUNIT_CASE(clk_mux_notifier_failed_passthrough_parent_test),
	KUNIT_CASE(clk_mux_notifier_failed_adjustable_parent_test),
	KUNIT_CASE(clk_mux_notifier_large_subtree_test),
	KUNIT_CASE(clk_mux_notifier_resume_failure_test),
	KUNIT_CASE(clk_mux_notifier_veto_keeps_request_test),
	KUNIT_CASE(clk_mux_notifier_error_keeps_request_test),
	KUNIT_CASE(clk_mux_notifier_switch_updates_request_test),
	KUNIT_CASE(clk_mux_notifier_nested_post_test),
	KUNIT_CASE(clk_mux_notifier_nested_parent_test),
	KUNIT_CASE(clk_mux_notifier_guard_nested_test),
	{}
};

/*
 * Test suite for a mux with multiple parents, and a notifier registered
 * on the mux.
 *
 * These tests exercise the behaviour of notifiers.
 */
static struct kunit_suite clk_mux_notifier_test_suite = {
	.name = "clk-mux-notifier",
	.init = clk_mux_notifier_test_init,
	.test_cases = clk_mux_notifier_test_cases,
};

static int
clk_mux_no_reparent_test_init(struct kunit *test)
{
	struct clk_multiple_parent_ctx *ctx;
	const char *parents[2] = { "parent-0", "parent-1"};
	int ret;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	test->priv = ctx;

	ctx->parents_ctx[0].hw.init = CLK_HW_INIT_NO_PARENT("parent-0",
							    &clk_dummy_rate_ops,
							    0);
	ctx->parents_ctx[0].rate = DUMMY_CLOCK_RATE_1;
	ret = clk_hw_register(NULL, &ctx->parents_ctx[0].hw);
	if (ret)
		return ret;

	ctx->parents_ctx[1].hw.init = CLK_HW_INIT_NO_PARENT("parent-1",
							    &clk_dummy_rate_ops,
							    0);
	ctx->parents_ctx[1].rate = DUMMY_CLOCK_RATE_2;
	ret = clk_hw_register(NULL, &ctx->parents_ctx[1].hw);
	if (ret)
		return ret;

	ctx->current_parent = 0;
	ctx->hw.init = CLK_HW_INIT_PARENTS("test-mux", parents,
					   &clk_multiple_parents_no_reparent_mux_ops,
					   0);
	ret = clk_hw_register(NULL, &ctx->hw);
	if (ret)
		return ret;

	return 0;
}

static void
clk_mux_no_reparent_test_exit(struct kunit *test)
{
	struct clk_multiple_parent_ctx *ctx = test->priv;

	clk_hw_unregister(&ctx->hw);
	clk_hw_unregister(&ctx->parents_ctx[0].hw);
	clk_hw_unregister(&ctx->parents_ctx[1].hw);
}

/*
 * Test that if the we have a mux that cannot change parent and we call
 * clk_round_rate() on it with a rate that should cause it to change
 * parent, it won't.
 */
static void clk_mux_no_reparent_round_rate(struct kunit *test)
{
	struct clk_multiple_parent_ctx *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	struct clk *other_parent, *parent;
	unsigned long other_parent_rate;
	unsigned long parent_rate;
	long rounded_rate;

	parent = clk_get_parent(clk);
	KUNIT_ASSERT_PTR_NE(test, parent, NULL);

	parent_rate = clk_get_rate(parent);
	KUNIT_ASSERT_GT(test, parent_rate, 0);

	other_parent = clk_hw_get_clk(&ctx->parents_ctx[1].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, other_parent);
	KUNIT_ASSERT_FALSE(test, clk_is_match(parent, other_parent));

	other_parent_rate = clk_get_rate(other_parent);
	KUNIT_ASSERT_GT(test, other_parent_rate, 0);
	clk_put(other_parent);

	rounded_rate = clk_round_rate(clk, other_parent_rate);
	KUNIT_ASSERT_GT(test, rounded_rate, 0);
	KUNIT_EXPECT_EQ(test, rounded_rate, parent_rate);

	clk_put(clk);
}

/*
 * Test that if the we have a mux that cannot change parent and we call
 * clk_set_rate() on it with a rate that should cause it to change
 * parent, it won't.
 */
static void clk_mux_no_reparent_set_rate(struct kunit *test)
{
	struct clk_multiple_parent_ctx *ctx = test->priv;
	struct clk_hw *hw = &ctx->hw;
	struct clk *clk = clk_hw_get_clk(hw, NULL);
	struct clk *other_parent, *parent;
	unsigned long other_parent_rate;
	unsigned long parent_rate;
	unsigned long rate;
	int ret;

	parent = clk_get_parent(clk);
	KUNIT_ASSERT_PTR_NE(test, parent, NULL);

	parent_rate = clk_get_rate(parent);
	KUNIT_ASSERT_GT(test, parent_rate, 0);

	other_parent = clk_hw_get_clk(&ctx->parents_ctx[1].hw, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, other_parent);
	KUNIT_ASSERT_FALSE(test, clk_is_match(parent, other_parent));

	other_parent_rate = clk_get_rate(other_parent);
	KUNIT_ASSERT_GT(test, other_parent_rate, 0);
	clk_put(other_parent);

	ret = clk_set_rate(clk, other_parent_rate);
	KUNIT_ASSERT_EQ(test, ret, 0);

	rate = clk_get_rate(clk);
	KUNIT_ASSERT_GT(test, rate, 0);
	KUNIT_EXPECT_EQ(test, rate, parent_rate);

	clk_put(clk);
}

static struct kunit_case clk_mux_no_reparent_test_cases[] = {
	KUNIT_CASE(clk_mux_no_reparent_round_rate),
	KUNIT_CASE(clk_mux_no_reparent_set_rate),
	{}
};

/*
 * Test suite for a clock mux that isn't allowed to change parent, using
 * the clk_hw_determine_rate_no_reparent() helper.
 *
 * These tests exercise that helper, and the proper selection of
 * rates and parents.
 */
static struct kunit_suite clk_mux_no_reparent_test_suite = {
	.name = "clk-mux-no-reparent",
	.init = clk_mux_no_reparent_test_init,
	.exit = clk_mux_no_reparent_test_exit,
	.test_cases = clk_mux_no_reparent_test_cases,
};

struct clk_register_clk_parent_data_test_case {
	const char *desc;
	struct clk_parent_data pdata;
};

static void
clk_register_clk_parent_data_test_case_to_desc(
		const struct clk_register_clk_parent_data_test_case *t, char *desc)
{
	strscpy(desc, t->desc, KUNIT_PARAM_DESC_SIZE);
}

static const struct clk_register_clk_parent_data_test_case
clk_register_clk_parent_data_of_cases[] = {
	{
		/*
		 * Test that a clk registered with a struct device_node can
		 * find a parent based on struct clk_parent_data::index.
		 */
		.desc = "clk_parent_data_of_index_test",
		.pdata.index = 0,
	},
	{
		/*
		 * Test that a clk registered with a struct device_node can
		 * find a parent based on struct clk_parent_data::fwname.
		 */
		.desc = "clk_parent_data_of_fwname_test",
		.pdata.fw_name = CLK_PARENT_DATA_PARENT1,
	},
	{
		/*
		 * Test that a clk registered with a struct device_node can
		 * find a parent based on struct clk_parent_data::name.
		 */
		.desc = "clk_parent_data_of_name_test",
		/* The index must be negative to indicate firmware not used */
		.pdata.index = -1,
		.pdata.name = CLK_PARENT_DATA_1MHZ_NAME,
	},
	{
		/*
		 * Test that a clk registered with a struct device_node can
		 * find a parent based on struct
		 * clk_parent_data::{fw_name,name}.
		 */
		.desc = "clk_parent_data_of_fwname_name_test",
		.pdata.fw_name = CLK_PARENT_DATA_PARENT1,
		.pdata.name = "not_matching",
	},
	{
		/*
		 * Test that a clk registered with a struct device_node can
		 * find a parent based on struct clk_parent_data::{index,name}.
		 * Index takes priority.
		 */
		.desc = "clk_parent_data_of_index_name_priority_test",
		.pdata.index = 0,
		.pdata.name = "not_matching",
	},
	{
		/*
		 * Test that a clk registered with a struct device_node can
		 * find a parent based on struct
		 * clk_parent_data::{index,fwname,name}. The fw_name takes
		 * priority over index and name.
		 */
		.desc = "clk_parent_data_of_index_fwname_name_priority_test",
		.pdata.index = 1,
		.pdata.fw_name = CLK_PARENT_DATA_PARENT1,
		.pdata.name = "not_matching",
	},
};

KUNIT_ARRAY_PARAM(clk_register_clk_parent_data_of_test, clk_register_clk_parent_data_of_cases,
		  clk_register_clk_parent_data_test_case_to_desc)

/**
 * struct clk_register_clk_parent_data_of_ctx - Context for clk_parent_data OF tests
 * @np: device node of clk under test
 * @hw: clk_hw for clk under test
 */
struct clk_register_clk_parent_data_of_ctx {
	struct device_node *np;
	struct clk_hw hw;
};

static int clk_register_clk_parent_data_of_test_init(struct kunit *test)
{
	struct clk_register_clk_parent_data_of_ctx *ctx;

	KUNIT_ASSERT_EQ(test, 0,
			of_overlay_apply_kunit(test, kunit_clk_parent_data_test));

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	test->priv = ctx;

	ctx->np = of_find_compatible_node(NULL, NULL, "test,clk-parent-data");
	if (!ctx->np)
		return -ENODEV;

	of_node_put_kunit(test, ctx->np);

	return 0;
}

/*
 * Test that a clk registered with a struct device_node can find a parent based on
 * struct clk_parent_data when the hw member isn't set.
 */
static void clk_register_clk_parent_data_of_test(struct kunit *test)
{
	struct clk_register_clk_parent_data_of_ctx *ctx = test->priv;
	struct clk_hw *parent_hw;
	const struct clk_register_clk_parent_data_test_case *test_param;
	struct clk_init_data init = { };
	struct clk *expected_parent, *actual_parent;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx->np);

	expected_parent = of_clk_get_kunit(test, ctx->np, 0);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, expected_parent);

	test_param = test->param_value;
	init.parent_data = &test_param->pdata;
	init.num_parents = 1;
	init.name = "parent_data_of_test_clk";
	init.ops = &clk_dummy_single_parent_ops;
	ctx->hw.init = &init;
	KUNIT_ASSERT_EQ(test, 0, of_clk_hw_register_kunit(test, ctx->np, &ctx->hw));

	parent_hw = clk_hw_get_parent(&ctx->hw);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent_hw);

	actual_parent = clk_hw_get_clk_kunit(test, parent_hw, __func__);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, actual_parent);

	KUNIT_EXPECT_TRUE(test, clk_is_match(expected_parent, actual_parent));
}

static struct kunit_case clk_register_clk_parent_data_of_test_cases[] = {
	KUNIT_CASE_PARAM(clk_register_clk_parent_data_of_test,
			 clk_register_clk_parent_data_of_test_gen_params),
	{}
};

/*
 * Test suite for registering clks with struct clk_parent_data and a struct
 * device_node.
 */
static struct kunit_suite clk_register_clk_parent_data_of_suite = {
	.name = "clk_register_clk_parent_data_of",
	.init = clk_register_clk_parent_data_of_test_init,
	.test_cases = clk_register_clk_parent_data_of_test_cases,
};

/**
 * struct platform_driver_dev_ctx - Context to stash platform device
 * @dev: device under test
 * @pdrv: driver to attach to find @dev
 */
struct platform_driver_dev_ctx {
	struct device *dev;
	struct platform_driver pdrv;
};

static inline struct platform_driver_dev_ctx *
pdev_to_platform_driver_dev_ctx(struct platform_device *pdev)
{
	return container_of(to_platform_driver(pdev->dev.driver),
			    struct platform_driver_dev_ctx, pdrv);
}

static int kunit_platform_driver_dev_probe(struct platform_device *pdev)
{
	struct platform_driver_dev_ctx *ctx;

	ctx = pdev_to_platform_driver_dev_ctx(pdev);
	ctx->dev = &pdev->dev;

	return 0;
}

static struct device *
kunit_of_platform_driver_dev(struct kunit *test, const struct of_device_id *match_table)
{
	struct platform_driver_dev_ctx *ctx;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);

	ctx->pdrv.probe = kunit_platform_driver_dev_probe;
	ctx->pdrv.driver.of_match_table = match_table;
	ctx->pdrv.driver.name = __func__;
	ctx->pdrv.driver.owner = THIS_MODULE;

	KUNIT_ASSERT_EQ(test, 0, kunit_platform_driver_register(test, &ctx->pdrv));
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx->dev);

	return ctx->dev;
}

static const struct clk_register_clk_parent_data_test_case
clk_register_clk_parent_data_device_cases[] = {
	{
		/*
		 * Test that a clk registered with a struct device can find a
		 * parent based on struct clk_parent_data::index.
		 */
		.desc = "clk_parent_data_device_index_test",
		.pdata.index = 1,
	},
	{
		/*
		 * Test that a clk registered with a struct device can find a
		 * parent based on struct clk_parent_data::fwname.
		 */
		.desc = "clk_parent_data_device_fwname_test",
		.pdata.fw_name = CLK_PARENT_DATA_PARENT2,
	},
	{
		/*
		 * Test that a clk registered with a struct device can find a
		 * parent based on struct clk_parent_data::name.
		 */
		.desc = "clk_parent_data_device_name_test",
		/* The index must be negative to indicate firmware not used */
		.pdata.index = -1,
		.pdata.name = CLK_PARENT_DATA_50MHZ_NAME,
	},
	{
		/*
		 * Test that a clk registered with a struct device can find a
		 * parent based on struct clk_parent_data::{fw_name,name}.
		 */
		.desc = "clk_parent_data_device_fwname_name_test",
		.pdata.fw_name = CLK_PARENT_DATA_PARENT2,
		.pdata.name = "not_matching",
	},
	{
		/*
		 * Test that a clk registered with a struct device can find a
		 * parent based on struct clk_parent_data::{index,name}. Index
		 * takes priority.
		 */
		.desc = "clk_parent_data_device_index_name_priority_test",
		.pdata.index = 1,
		.pdata.name = "not_matching",
	},
	{
		/*
		 * Test that a clk registered with a struct device can find a
		 * parent based on struct clk_parent_data::{index,fwname,name}.
		 * The fw_name takes priority over index and name.
		 */
		.desc = "clk_parent_data_device_index_fwname_name_priority_test",
		.pdata.index = 0,
		.pdata.fw_name = CLK_PARENT_DATA_PARENT2,
		.pdata.name = "not_matching",
	},
};

KUNIT_ARRAY_PARAM(clk_register_clk_parent_data_device_test,
		  clk_register_clk_parent_data_device_cases,
		  clk_register_clk_parent_data_test_case_to_desc)

/*
 * Test that a clk registered with a struct device can find a parent based on
 * struct clk_parent_data when the hw member isn't set.
 */
static void clk_register_clk_parent_data_device_test(struct kunit *test)
{
	struct device *dev;
	struct clk_hw *hw;
	const struct clk_register_clk_parent_data_test_case *test_param;
	struct clk_hw *parent_hw;
	struct clk_init_data init = { };
	struct clk *expected_parent, *actual_parent;
	static const struct of_device_id match_table[] = {
		{ .compatible = "test,clk-parent-data" },
		{ }
	};

	dev = kunit_of_platform_driver_dev(test, match_table);

	expected_parent = clk_get_kunit(test, dev, "50");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, expected_parent);

	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, hw);

	test_param = test->param_value;
	init.parent_data = &test_param->pdata;
	init.num_parents = 1;
	init.name = "parent_data_device_test_clk";
	init.ops = &clk_dummy_single_parent_ops;
	hw->init = &init;
	KUNIT_ASSERT_EQ(test, 0, clk_hw_register_kunit(test, dev, hw));

	parent_hw = clk_hw_get_parent(hw);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent_hw);

	actual_parent = clk_hw_get_clk_kunit(test, parent_hw, __func__);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, actual_parent);

	KUNIT_EXPECT_TRUE(test, clk_is_match(expected_parent, actual_parent));
}

static const struct clk_register_clk_parent_data_test_case
clk_register_clk_parent_data_device_hw_cases[] = {
	{
		/*
		 * Test that a clk registered with a struct device can find a
		 * parent based on struct clk_parent_data::hw.
		 */
		.desc = "clk_parent_data_device_hw_index_test",
		/* The index must be negative to indicate firmware not used */
		.pdata.index = -1,
	},
	{
		/*
		 * Test that a clk registered with a struct device can find a
		 * parent based on struct clk_parent_data::hw when
		 * struct clk_parent_data::fw_name is set.
		 */
		.desc = "clk_parent_data_device_hw_fwname_test",
		.pdata.fw_name = CLK_PARENT_DATA_PARENT2,
	},
	{
		/*
		 * Test that a clk registered with a struct device can find a
		 * parent based on struct clk_parent_data::hw when struct
		 * clk_parent_data::name is set.
		 */
		.desc = "clk_parent_data_device_hw_name_test",
		/* The index must be negative to indicate firmware not used */
		.pdata.index = -1,
		.pdata.name = CLK_PARENT_DATA_50MHZ_NAME,
	},
	{
		/*
		 * Test that a clk registered with a struct device can find a
		 * parent based on struct clk_parent_data::hw when struct
		 * clk_parent_data::{fw_name,name} are set.
		 */
		.desc = "clk_parent_data_device_hw_fwname_name_test",
		.pdata.fw_name = CLK_PARENT_DATA_PARENT2,
		.pdata.name = "not_matching",
	},
	{
		/*
		 * Test that a clk registered with a struct device can find a
		 * parent based on struct clk_parent_data::hw when struct
		 * clk_parent_data::index is set. The hw pointer takes
		 * priority.
		 */
		.desc = "clk_parent_data_device_hw_index_priority_test",
		.pdata.index = 0,
	},
	{
		/*
		 * Test that a clk registered with a struct device can find a
		 * parent based on struct clk_parent_data::hw when
		 * struct clk_parent_data::{index,fwname,name} are set.
		 * The hw pointer takes priority over everything else.
		 */
		.desc = "clk_parent_data_device_hw_index_fwname_name_priority_test",
		.pdata.index = 0,
		.pdata.fw_name = CLK_PARENT_DATA_PARENT2,
		.pdata.name = "not_matching",
	},
};

KUNIT_ARRAY_PARAM(clk_register_clk_parent_data_device_hw_test,
		  clk_register_clk_parent_data_device_hw_cases,
		  clk_register_clk_parent_data_test_case_to_desc)

/*
 * Test that a clk registered with a struct device can find a
 * parent based on struct clk_parent_data::hw.
 */
static void clk_register_clk_parent_data_device_hw_test(struct kunit *test)
{
	struct device *dev;
	struct clk_hw *hw;
	const struct clk_register_clk_parent_data_test_case *test_param;
	struct clk_dummy_context *parent;
	struct clk_hw *parent_hw;
	struct clk_parent_data pdata = { };
	struct clk_init_data init = { };
	static const struct of_device_id match_table[] = {
		{ .compatible = "test,clk-parent-data" },
		{ }
	};

	dev = kunit_of_platform_driver_dev(test, match_table);

	parent = kunit_kzalloc(test, sizeof(*parent), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);

	parent_hw = &parent->hw;
	parent_hw->init = CLK_HW_INIT_NO_PARENT("parent-clk",
						&clk_dummy_rate_ops, 0);

	KUNIT_ASSERT_EQ(test, 0, clk_hw_register_kunit(test, dev, parent_hw));

	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, hw);

	test_param = test->param_value;
	memcpy(&pdata, &test_param->pdata, sizeof(pdata));
	pdata.hw = parent_hw;
	init.parent_data = &pdata;
	init.num_parents = 1;
	init.ops = &clk_dummy_single_parent_ops;
	init.name = "parent_data_device_hw_test_clk";
	hw->init = &init;
	KUNIT_ASSERT_EQ(test, 0, clk_hw_register_kunit(test, dev, hw));

	KUNIT_EXPECT_PTR_EQ(test, parent_hw, clk_hw_get_parent(hw));
}

static struct kunit_case clk_register_clk_parent_data_device_test_cases[] = {
	KUNIT_CASE_PARAM(clk_register_clk_parent_data_device_test,
			 clk_register_clk_parent_data_device_test_gen_params),
	KUNIT_CASE_PARAM(clk_register_clk_parent_data_device_hw_test,
			 clk_register_clk_parent_data_device_hw_test_gen_params),
	{}
};

static int clk_register_clk_parent_data_device_init(struct kunit *test)
{
	KUNIT_ASSERT_EQ(test, 0,
			of_overlay_apply_kunit(test, kunit_clk_parent_data_test));

	return 0;
}

/*
 * Test suite for registering clks with struct clk_parent_data and a struct
 * device.
 */
static struct kunit_suite clk_register_clk_parent_data_device_suite = {
	.name = "clk_register_clk_parent_data_device",
	.init = clk_register_clk_parent_data_device_init,
	.test_cases = clk_register_clk_parent_data_device_test_cases,
};

struct clk_assigned_rates_context {
	struct clk_dummy_context clk0;
	struct clk_dummy_context clk1;
};

/*
 * struct clk_assigned_rates_test_param - Test parameters for clk_assigned_rates test
 * @desc: Test description
 * @overlay_begin: Pointer to start of DT overlay to apply for test
 * @overlay_end: Pointer to end of DT overlay to apply for test
 * @rate0: Initial rate of first clk
 * @rate1: Initial rate of second clk
 * @sscs: Initial spread spectrum settings
 * @consumer_test: true if a consumer is being tested
 */
struct clk_assigned_rates_test_param {
	const char *desc;
	u8 *overlay_begin;
	u8 *overlay_end;
	unsigned long rate0;
	unsigned long rate1;
	struct clk_spread_spectrum sscs;
	bool consumer_test;
};

#define TEST_PARAM_OVERLAY(overlay_name)				\
	.overlay_begin = of_overlay_begin(overlay_name),		\
	.overlay_end = of_overlay_end(overlay_name)

static void
clk_assigned_rates_register_clk(struct kunit *test,
				struct clk_dummy_context *ctx,
				struct device_node *np, const char *name,
				unsigned long rate, const struct clk_spread_spectrum *sscs)
{
	struct clk_init_data init = { };

	init.name = name;
	init.ops = &clk_dummy_rate_ops;
	ctx->hw.init = &init;
	ctx->rate = rate;
	ctx->sscs = *sscs;

	KUNIT_ASSERT_EQ(test, 0, of_clk_hw_register_kunit(test, np, &ctx->hw));
	KUNIT_ASSERT_EQ(test, ctx->rate, rate);
}

/*
 * Does most of the work of the test:
 *
 * 1. Apply the overlay to test
 * 2. Register the clk or clks to test
 * 3. Register the clk provider
 * 4. Apply clk defaults to the consumer device if this is a consumer test
 *
 * The tests will set different test_param values to test different scenarios
 * and validate that in their test functions.
 */
static int clk_assigned_rates_test_init(struct kunit *test)
{
	struct device_node *np, *consumer;
	struct clk_hw_onecell_data *data;
	struct clk_assigned_rates_context *ctx;
	u32 clk_cells;
	const struct clk_assigned_rates_test_param *test_param;

	test_param = test->param_value;

	KUNIT_ASSERT_EQ(test, 0, __of_overlay_apply_kunit(test,
							  test_param->overlay_begin,
							  test_param->overlay_end));

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test,
		ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL));
	test->priv = ctx;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test,
		np = of_find_compatible_node(NULL, NULL, "test,clk-assigned-rates"));
	of_node_put_kunit(test, np);

	KUNIT_ASSERT_EQ(test, 0, of_property_read_u32(np, "#clock-cells", &clk_cells));
	/* Only support #clock-cells = <0> or <1> */
	KUNIT_ASSERT_LT(test, clk_cells, 2);

	clk_assigned_rates_register_clk(test, &ctx->clk0, np,
					"test_assigned_rate0", test_param->rate0,
					&test_param->sscs);
	if (clk_cells == 0) {
		KUNIT_ASSERT_EQ(test, 0,
				of_clk_add_hw_provider_kunit(test, np, of_clk_hw_simple_get,
							     &ctx->clk0.hw));
	} else if (clk_cells == 1) {
		clk_assigned_rates_register_clk(test, &ctx->clk1, np,
						"test_assigned_rate1", test_param->rate1,
						&test_param->sscs);

		KUNIT_ASSERT_NOT_ERR_OR_NULL(test,
			data = kunit_kzalloc(test, struct_size(data, hws, 2), GFP_KERNEL));
		data->num = 2;
		data->hws[0] = &ctx->clk0.hw;
		data->hws[1] = &ctx->clk1.hw;

		KUNIT_ASSERT_EQ(test, 0,
				of_clk_add_hw_provider_kunit(test, np, of_clk_hw_onecell_get, data));
	}

	/* Consumers are optional */
	if (test_param->consumer_test) {
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test,
			consumer = of_find_compatible_node(NULL, NULL, "test,clk-consumer"));
		of_node_put_kunit(test, consumer);

		KUNIT_ASSERT_EQ(test, 0, of_clk_set_defaults(consumer, false));
	}

	return 0;
}

static void clk_assigned_rates_assigns_one(struct kunit *test)
{
	struct clk_assigned_rates_context *ctx = test->priv;

	KUNIT_EXPECT_EQ(test, ctx->clk0.rate, ASSIGNED_RATES_0_RATE);
}

static void clk_assigned_rates_assigns_multiple(struct kunit *test)
{
	struct clk_assigned_rates_context *ctx = test->priv;

	KUNIT_EXPECT_EQ(test, ctx->clk0.rate, ASSIGNED_RATES_0_RATE);
	KUNIT_EXPECT_EQ(test, ctx->clk1.rate, ASSIGNED_RATES_1_RATE);
}

static void clk_assigned_rates_skips(struct kunit *test)
{
	struct clk_assigned_rates_context *ctx = test->priv;
	const struct clk_assigned_rates_test_param *test_param = test->param_value;

	KUNIT_EXPECT_NE(test, ctx->clk0.rate, ASSIGNED_RATES_0_RATE);
	KUNIT_EXPECT_EQ(test, ctx->clk0.rate, test_param->rate0);
}

OF_OVERLAY_DECLARE(kunit_clk_assigned_rates_one);
OF_OVERLAY_DECLARE(kunit_clk_assigned_rates_one_consumer);
OF_OVERLAY_DECLARE(kunit_clk_assigned_rates_u64_one);
OF_OVERLAY_DECLARE(kunit_clk_assigned_rates_u64_one_consumer);

/* Test cases that assign one rate */
static const struct clk_assigned_rates_test_param clk_assigned_rates_assigns_one_test_params[] = {
	{
		/*
		 * Test that a single cell assigned-clock-rates property
		 * assigns the rate when the property is in the provider.
		 */
		.desc = "provider assigns",
		TEST_PARAM_OVERLAY(kunit_clk_assigned_rates_one),
	},
	{
		/*
		 * Test that a single cell assigned-clock-rates property
		 * assigns the rate when the property is in the consumer.
		 */
		.desc = "consumer assigns",
		TEST_PARAM_OVERLAY(kunit_clk_assigned_rates_one_consumer),
		.consumer_test = true,
	},
	{
		/*
		 * Test that a single cell assigned-clock-rates-u64 property
		 * assigns the rate when the property is in the provider.
		 */
		.desc = "provider assigns u64",
		TEST_PARAM_OVERLAY(kunit_clk_assigned_rates_u64_one),
	},
	{
		/*
		 * Test that a single cell assigned-clock-rates-u64 property
		 * assigns the rate when the property is in the consumer.
		 */
		.desc = "consumer assigns u64",
		TEST_PARAM_OVERLAY(kunit_clk_assigned_rates_u64_one_consumer),
		.consumer_test = true,
	},
};
KUNIT_ARRAY_PARAM_DESC(clk_assigned_rates_assigns_one,
		       clk_assigned_rates_assigns_one_test_params, desc)

OF_OVERLAY_DECLARE(kunit_clk_assigned_rates_multiple);
OF_OVERLAY_DECLARE(kunit_clk_assigned_rates_multiple_consumer);
OF_OVERLAY_DECLARE(kunit_clk_assigned_rates_u64_multiple);
OF_OVERLAY_DECLARE(kunit_clk_assigned_rates_u64_multiple_consumer);

/* Test cases that assign multiple rates */
static const struct clk_assigned_rates_test_param clk_assigned_rates_assigns_multiple_test_params[] = {
	{
		/*
		 * Test that a multiple cell assigned-clock-rates property
		 * assigns the rates when the property is in the provider.
		 */
		.desc = "provider assigns",
		TEST_PARAM_OVERLAY(kunit_clk_assigned_rates_multiple),
	},
	{
		/*
		 * Test that a multiple cell assigned-clock-rates property
		 * assigns the rates when the property is in the consumer.
		 */
		.desc = "consumer assigns",
		TEST_PARAM_OVERLAY(kunit_clk_assigned_rates_multiple_consumer),
		.consumer_test = true,
	},
	{
		/*
		 * Test that a single cell assigned-clock-rates-u64 property
		 * assigns the rate when the property is in the provider.
		 */
		.desc = "provider assigns u64",
		TEST_PARAM_OVERLAY(kunit_clk_assigned_rates_u64_multiple),
	},
	{
		/*
		 * Test that a multiple cell assigned-clock-rates-u64 property
		 * assigns the rates when the property is in the consumer.
		 */
		.desc = "consumer assigns u64",
		TEST_PARAM_OVERLAY(kunit_clk_assigned_rates_u64_multiple_consumer),
		.consumer_test = true,
	},
};
KUNIT_ARRAY_PARAM_DESC(clk_assigned_rates_assigns_multiple,
		       clk_assigned_rates_assigns_multiple_test_params,
		       desc)

OF_OVERLAY_DECLARE(kunit_clk_assigned_rates_without);
OF_OVERLAY_DECLARE(kunit_clk_assigned_rates_without_consumer);
OF_OVERLAY_DECLARE(kunit_clk_assigned_rates_zero);
OF_OVERLAY_DECLARE(kunit_clk_assigned_rates_zero_consumer);
OF_OVERLAY_DECLARE(kunit_clk_assigned_rates_null);
OF_OVERLAY_DECLARE(kunit_clk_assigned_rates_null_consumer);

/* Test cases that skip changing the rate due to malformed DT */
static const struct clk_assigned_rates_test_param clk_assigned_rates_skips_test_params[] = {
	{
		/*
		 * Test that an assigned-clock-rates property without an assigned-clocks
		 * property fails when the property is in the provider.
		 */
		.desc = "provider missing assigned-clocks",
		TEST_PARAM_OVERLAY(kunit_clk_assigned_rates_without),
		.rate0 = 3000,
	},
	{
		/*
		 * Test that an assigned-clock-rates property without an assigned-clocks
		 * property fails when the property is in the consumer.
		 */
		.desc = "consumer missing assigned-clocks",
		TEST_PARAM_OVERLAY(kunit_clk_assigned_rates_without_consumer),
		.rate0 = 3000,
		.consumer_test = true,
	},
	{
		/*
		 * Test that an assigned-clock-rates property of zero doesn't
		 * set a rate when the property is in the provider.
		 */
		.desc = "provider assigned-clock-rates of zero",
		TEST_PARAM_OVERLAY(kunit_clk_assigned_rates_zero),
		.rate0 = 3000,
	},
	{
		/*
		 * Test that an assigned-clock-rates property of zero doesn't
		 * set a rate when the property is in the consumer.
		 */
		.desc = "consumer assigned-clock-rates of zero",
		TEST_PARAM_OVERLAY(kunit_clk_assigned_rates_zero_consumer),
		.rate0 = 3000,
		.consumer_test = true,
	},
	{
		/*
		 * Test that an assigned-clocks property with a null phandle
		 * doesn't set a rate when the property is in the provider.
		 */
		.desc = "provider assigned-clocks null phandle",
		TEST_PARAM_OVERLAY(kunit_clk_assigned_rates_null),
		.rate0 = 3000,
	},
	{
		/*
		 * Test that an assigned-clocks property with a null phandle
		 * doesn't set a rate when the property is in the consumer.
		 */
		.desc = "provider assigned-clocks null phandle",
		TEST_PARAM_OVERLAY(kunit_clk_assigned_rates_null_consumer),
		.rate0 = 3000,
		.consumer_test = true,
	},
};
KUNIT_ARRAY_PARAM_DESC(clk_assigned_rates_skips,
		       clk_assigned_rates_skips_test_params,
		       desc)

static struct kunit_case clk_assigned_rates_test_cases[] = {
	KUNIT_CASE_PARAM(clk_assigned_rates_assigns_one,
			 clk_assigned_rates_assigns_one_gen_params),
	KUNIT_CASE_PARAM(clk_assigned_rates_assigns_multiple,
			 clk_assigned_rates_assigns_multiple_gen_params),
	KUNIT_CASE_PARAM(clk_assigned_rates_skips,
			 clk_assigned_rates_skips_gen_params),
	{}
};

/*
 * Test suite for assigned-clock-rates{-u64} DT property.
 */
static struct kunit_suite clk_assigned_rates_suite = {
	.name = "clk_assigned_rates",
	.test_cases = clk_assigned_rates_test_cases,
	.init = clk_assigned_rates_test_init,
};

OF_OVERLAY_DECLARE(kunit_clk_assigned_sscs_one);
OF_OVERLAY_DECLARE(kunit_clk_assigned_sscs_one_consumer);
OF_OVERLAY_DECLARE(kunit_clk_assigned_sscs_multiple);
OF_OVERLAY_DECLARE(kunit_clk_assigned_sscs_multiple_consumer);
OF_OVERLAY_DECLARE(kunit_clk_assigned_sscs_without);
OF_OVERLAY_DECLARE(kunit_clk_assigned_sscs_without_consumer);
OF_OVERLAY_DECLARE(kunit_clk_assigned_sscs_zero);
OF_OVERLAY_DECLARE(kunit_clk_assigned_sscs_zero_consumer);
OF_OVERLAY_DECLARE(kunit_clk_assigned_sscs_null);
OF_OVERLAY_DECLARE(kunit_clk_assigned_sscs_null_consumer);

static void clk_assigned_sscs_assigns_one(struct kunit *test)
{
	struct clk_assigned_rates_context *ctx = test->priv;

	KUNIT_EXPECT_EQ(test, ctx->clk0.sscs.modfreq_hz, ASSIGNED_SSCS_0_MODFREQ);
	KUNIT_EXPECT_EQ(test, ctx->clk0.sscs.spread_bp, ASSIGNED_SSCS_0_SPREAD);
	KUNIT_EXPECT_EQ(test, ctx->clk0.sscs.method, ASSIGNED_SSCS_0_METHOD);
}

/* Test cases that assign sscs for one clk */
static const struct clk_assigned_rates_test_param clk_assigned_sscs_assigns_one_test_params[] = {
	{
		/*
		 * Test that a single cell assigned-clock-sscs property
		 * assigns the sscs when the property is in the provider.
		 */
		.desc = "provider assigns",
		TEST_PARAM_OVERLAY(kunit_clk_assigned_sscs_one),
	},
	{
		/*
		 * Test that a single cell assigned-clock-sscs property
		 * assigns the sscs when the property is in the consumer.
		 */
		.desc = "consumer assigns",
		TEST_PARAM_OVERLAY(kunit_clk_assigned_sscs_one_consumer),
		.consumer_test = true,
	},
};
KUNIT_ARRAY_PARAM_DESC(clk_assigned_sscs_assigns_one,
		       clk_assigned_sscs_assigns_one_test_params, desc)

static void clk_assigned_sscs_assigns_multiple(struct kunit *test)
{
	struct clk_assigned_rates_context *ctx = test->priv;

	KUNIT_EXPECT_EQ(test, ctx->clk0.sscs.modfreq_hz, ASSIGNED_SSCS_0_MODFREQ);
	KUNIT_EXPECT_EQ(test, ctx->clk0.sscs.spread_bp, ASSIGNED_SSCS_0_SPREAD);
	KUNIT_EXPECT_EQ(test, ctx->clk0.sscs.method, ASSIGNED_SSCS_0_METHOD);
	KUNIT_EXPECT_EQ(test, ctx->clk1.sscs.modfreq_hz, ASSIGNED_SSCS_1_MODFREQ);
	KUNIT_EXPECT_EQ(test, ctx->clk1.sscs.spread_bp, ASSIGNED_SSCS_1_SPREAD);
	KUNIT_EXPECT_EQ(test, ctx->clk1.sscs.method, ASSIGNED_SSCS_1_METHOD);
}

/* Test cases that assign sscs for multiple clks */
static const
struct clk_assigned_rates_test_param clk_assigned_sscs_assigns_multiple_test_params[] = {
	{
		/*
		 * Test that a multiple cell assigned-clock-sscs property
		 * assigns the sscs when the property is in the provider.
		 */
		.desc = "provider assigns",
		TEST_PARAM_OVERLAY(kunit_clk_assigned_sscs_multiple),
	},
	{
		/*
		 * Test that a multiple cell assigned-clock-sscs property
		 * assigns the sscs when the property is in the consumer.
		 */
		.desc = "consumer assigns",
		TEST_PARAM_OVERLAY(kunit_clk_assigned_sscs_multiple_consumer),
		.consumer_test = true,
	},
};
KUNIT_ARRAY_PARAM_DESC(clk_assigned_sscs_assigns_multiple,
		       clk_assigned_sscs_assigns_multiple_test_params,
		       desc)

static void clk_assigned_sscs_skips(struct kunit *test)
{
	struct clk_assigned_rates_context *ctx = test->priv;
	const struct clk_assigned_rates_test_param *test_param = test->param_value;

	KUNIT_EXPECT_NE(test, ctx->clk0.sscs.modfreq_hz, ASSIGNED_SSCS_0_MODFREQ);
	KUNIT_EXPECT_NE(test, ctx->clk0.sscs.spread_bp, ASSIGNED_SSCS_0_SPREAD);
	KUNIT_EXPECT_NE(test, ctx->clk0.sscs.method, ASSIGNED_SSCS_0_METHOD);
	KUNIT_EXPECT_EQ(test, ctx->clk0.sscs.modfreq_hz, test_param->sscs.modfreq_hz);
	KUNIT_EXPECT_EQ(test, ctx->clk0.sscs.spread_bp, test_param->sscs.spread_bp);
	KUNIT_EXPECT_EQ(test, ctx->clk0.sscs.method, test_param->sscs.method);
}

/* Test cases that skip changing the sscs due to malformed DT */
static const struct clk_assigned_rates_test_param clk_assigned_sscs_skips_test_params[] = {
	{
		/*
		 * Test that an assigned-clock-sscs property without an assigned-clocks
		 * property fails when the property is in the provider.
		 */
		.desc = "provider missing assigned-clocks",
		TEST_PARAM_OVERLAY(kunit_clk_assigned_sscs_without),
		.sscs = {50000, 600, 3},
	},
	{
		/*
		 * Test that an assigned-clock-sscs property without an assigned-clocks
		 * property fails when the property is in the consumer.
		 */
		.desc = "consumer missing assigned-clocks",
		TEST_PARAM_OVERLAY(kunit_clk_assigned_sscs_without_consumer),
		.sscs = {50000, 600, 3},
		.consumer_test = true,
	},
	{
		/*
		 * Test that an assigned-clock-sscs property of zero doesn't
		 * set sscs when the property is in the provider.
		 */
		.desc = "provider assigned-clock-sscs of zero",
		TEST_PARAM_OVERLAY(kunit_clk_assigned_sscs_zero),
		.sscs = {50000, 600, 3},
	},
	{
		/*
		 * Test that an assigned-clock-sscs property of zero doesn't
		 * set sscs when the property is in the consumer.
		 */
		.desc = "consumer assigned-clock-sscs of zero",
		TEST_PARAM_OVERLAY(kunit_clk_assigned_sscs_zero_consumer),
		.sscs = {50000, 600, 3},
		.consumer_test = true,
	},
	{
		/*
		 * Test that an assigned-clocks property with a null phandle
		 * doesn't set sscs when the property is in the provider.
		 */
		.desc = "provider assigned-clocks null phandle",
		TEST_PARAM_OVERLAY(kunit_clk_assigned_sscs_null),
		.sscs = {50000, 600, 3},
	},
	{
		/*
		 * Test that an assigned-clocks property with a null phandle
		 * doesn't set sscs when the property is in the consumer.
		 */
		.desc = "consumer assigned-clocks null phandle",
		TEST_PARAM_OVERLAY(kunit_clk_assigned_sscs_null_consumer),
		.sscs = {50000, 600, 3},
		.consumer_test = true,
	},
};
KUNIT_ARRAY_PARAM_DESC(clk_assigned_sscs_skips,
		       clk_assigned_sscs_skips_test_params,
		       desc)

static struct kunit_case clk_assigned_sscs_test_cases[] = {
	KUNIT_CASE_PARAM(clk_assigned_sscs_assigns_one,
			 clk_assigned_sscs_assigns_one_gen_params),
	KUNIT_CASE_PARAM(clk_assigned_sscs_assigns_multiple,
			 clk_assigned_sscs_assigns_multiple_gen_params),
	KUNIT_CASE_PARAM(clk_assigned_sscs_skips,
			 clk_assigned_sscs_skips_gen_params),
	{}
};

/*
 * Test suite for assigned-clock-sscs DT property.
 */
static struct kunit_suite clk_assigned_sscs_suite = {
	.name = "clk_assigned_sscs",
	.test_cases = clk_assigned_sscs_test_cases,
	.init = clk_assigned_rates_test_init,
};

static const struct clk_init_data clk_hw_get_dev_of_node_init_data = {
	.name = "clk_hw_get_dev_of_node",
	.ops = &empty_clk_ops,
};

/*
 * Test that a clk registered with a struct device returns the device from
 * clk_hw_get_dev() and the node from clk_hw_get_of_node()
 */
static void clk_hw_register_dev_get_dev_returns_dev(struct kunit *test)
{
	struct device *dev;
	struct clk_hw *hw;
	static const struct of_device_id match_table[] = {
		{ .compatible = "test,clk-hw-get-dev-of-node" },
		{ }
	};

	KUNIT_ASSERT_EQ(test, 0, of_overlay_apply_kunit(test, kunit_clk_hw_get_dev_of_node));

	dev = kunit_of_platform_driver_dev(test, match_table);

	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, hw);

	hw->init = &clk_hw_get_dev_of_node_init_data;
	KUNIT_ASSERT_EQ(test, 0, clk_hw_register_kunit(test, dev, hw));

	KUNIT_EXPECT_PTR_EQ(test, dev, clk_hw_get_dev(hw));
	KUNIT_EXPECT_PTR_EQ(test, dev_of_node(dev), clk_hw_get_of_node(hw));
}

/*
 * Test that a clk registered with a struct device that's not associated with
 * an OF node returns the device from clk_hw_get_dev() and NULL from
 * clk_hw_get_of_node()
 */
static void clk_hw_register_dev_no_node_get_dev_returns_dev(struct kunit *test)
{
	struct platform_device *pdev;
	struct device *dev;
	struct clk_hw *hw;

	pdev = kunit_platform_device_alloc(test, "clk_hw_register_dev_no_node", -1);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	KUNIT_ASSERT_EQ(test, 0, kunit_platform_device_add(test, pdev));
	dev = &pdev->dev;

	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, hw);

	hw->init = &clk_hw_get_dev_of_node_init_data;
	KUNIT_ASSERT_EQ(test, 0, clk_hw_register_kunit(test, dev, hw));

	KUNIT_EXPECT_PTR_EQ(test, dev, clk_hw_get_dev(hw));
	KUNIT_EXPECT_PTR_EQ(test, NULL, clk_hw_get_of_node(hw));
}

/*
 * Test that a clk registered without a struct device returns NULL from
 * clk_hw_get_dev()
 */
static void clk_hw_register_NULL_get_dev_of_node_returns_NULL(struct kunit *test)
{
	struct clk_hw *hw;

	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, hw);

	hw->init = &clk_hw_get_dev_of_node_init_data;

	KUNIT_ASSERT_EQ(test, 0, clk_hw_register_kunit(test, NULL, hw));

	KUNIT_EXPECT_PTR_EQ(test, NULL, clk_hw_get_dev(hw));
	KUNIT_EXPECT_PTR_EQ(test, NULL, clk_hw_get_of_node(hw));
}

/*
 * Test that a clk registered with an of_node returns the node from
 * clk_hw_get_of_node() and NULL from clk_hw_get_dev()
 */
static void of_clk_hw_register_node_get_of_node_returns_node(struct kunit *test)
{
	struct device_node *np;
	struct clk_hw *hw;

	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, hw);

	KUNIT_ASSERT_EQ(test, 0, of_overlay_apply_kunit(test, kunit_clk_hw_get_dev_of_node));

	np = of_find_compatible_node(NULL, NULL, "test,clk-hw-get-dev-of-node");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, np);
	of_node_put_kunit(test, np);

	hw->init = &clk_hw_get_dev_of_node_init_data;
	KUNIT_ASSERT_EQ(test, 0, of_clk_hw_register_kunit(test, np, hw));

	KUNIT_EXPECT_PTR_EQ(test, NULL, clk_hw_get_dev(hw));
	KUNIT_EXPECT_PTR_EQ(test, np, clk_hw_get_of_node(hw));
}

/*
 * Test that a clk registered without an of_node returns the node from
 * clk_hw_get_of_node() and clk_hw_get_dev()
 */
static void of_clk_hw_register_NULL_get_of_node_returns_NULL(struct kunit *test)
{
	struct clk_hw *hw;

	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, hw);

	hw->init = &clk_hw_get_dev_of_node_init_data;
	KUNIT_ASSERT_EQ(test, 0, of_clk_hw_register_kunit(test, NULL, hw));

	KUNIT_EXPECT_PTR_EQ(test, NULL, clk_hw_get_dev(hw));
	KUNIT_EXPECT_PTR_EQ(test, NULL, clk_hw_get_of_node(hw));
}

static struct kunit_case clk_hw_get_dev_of_node_test_cases[] = {
	KUNIT_CASE(clk_hw_register_dev_get_dev_returns_dev),
	KUNIT_CASE(clk_hw_register_dev_no_node_get_dev_returns_dev),
	KUNIT_CASE(clk_hw_register_NULL_get_dev_of_node_returns_NULL),
	KUNIT_CASE(of_clk_hw_register_node_get_of_node_returns_node),
	KUNIT_CASE(of_clk_hw_register_NULL_get_of_node_returns_NULL),
	{}
};

/*
 * Test suite to verify clk_hw_get_dev() and clk_hw_get_of_node() when clk
 * registered with clk_hw_register() and of_clk_hw_register()
 */
static struct kunit_suite clk_hw_get_dev_of_node_test_suite = {
	.name = "clk_hw_get_dev_of_node_test_suite",
	.test_cases = clk_hw_get_dev_of_node_test_cases,
};

static const struct clk_init_data clk_parse_clkspec_1_init_data = {
	.name = "clk_parse_clkspec_1",
	.ops = &empty_clk_ops,
};

static const struct clk_init_data clk_parse_clkspec_2_init_data = {
	.name = "clk_parse_clkspec_2",
	.ops = &empty_clk_ops,
};

struct clk_parse_clkspec_ctx {
	struct device_node *cons_np;
};

static int clk_parse_clkspec_init(struct kunit *test)
{
	struct device_node *prov1_np, *prov2_np;
	struct clk_parse_clkspec_ctx *ctx;
	struct clk_hw *hw1, *hw2;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);
	test->priv = ctx;

	KUNIT_ASSERT_EQ(test, 0, of_overlay_apply_kunit(test, kunit_clk_parse_clkspec));

	/* Register provider 1 */
	hw1 = kunit_kzalloc(test, sizeof(*hw1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, hw1);
	hw1->init = &clk_parse_clkspec_1_init_data;

	prov1_np = of_find_compatible_node(NULL, NULL, "test,clock-provider1");
	KUNIT_ASSERT_NOT_NULL(test, prov1_np);
	of_node_put_kunit(test, prov1_np);

	KUNIT_ASSERT_EQ(test, 0, of_clk_hw_register_kunit(test, prov1_np, hw1));
	KUNIT_ASSERT_EQ(test, 0, of_clk_add_hw_provider_kunit(test, prov1_np, of_clk_hw_simple_get, hw1));

	/* Register provider 2 */
	hw2 = kunit_kzalloc(test, sizeof(*hw2), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, hw2);
	hw2->init = &clk_parse_clkspec_2_init_data;

	prov2_np = of_find_compatible_node(NULL, NULL, "test,clock-provider2");
	KUNIT_ASSERT_NOT_NULL(test, prov2_np);
	of_node_put_kunit(test, prov2_np);

	KUNIT_ASSERT_EQ(test, 0, of_clk_hw_register_kunit(test, prov2_np, hw2));
	KUNIT_ASSERT_EQ(test, 0, of_clk_add_hw_provider_kunit(test, prov2_np, of_clk_hw_simple_get, hw2));

	ctx->cons_np = of_find_compatible_node(NULL, NULL, "test,clock-consumer");
	KUNIT_ASSERT_NOT_NULL(test, ctx->cons_np);
	of_node_put_kunit(test, ctx->cons_np);

	return 0;
}

/* Test DT phandle lookups using correct index or name succeed */
static void clk_parse_clkspec_with_correct_index_and_name(struct kunit *test)
{
	struct clk_parse_clkspec_ctx *ctx = test->priv;
	struct clk_hw *hw1, *hw2, *hw3, *hw4;

	/* Get clocks by index */
	hw1 = of_clk_get_hw(ctx->cons_np, 0, NULL);
	KUNIT_EXPECT_NOT_ERR_OR_NULL(test, hw1);

	hw2 = of_clk_get_hw(ctx->cons_np, 1, NULL);
	KUNIT_EXPECT_NOT_ERR_OR_NULL(test, hw2);
	KUNIT_EXPECT_PTR_NE(test, hw1, hw2);

	/* Get clocks by name */
	hw3 = of_clk_get_hw(ctx->cons_np, 0, "first_clock");
	KUNIT_EXPECT_NOT_ERR_OR_NULL(test, hw3);
	KUNIT_EXPECT_PTR_EQ(test, hw1, hw3);

	hw4 = of_clk_get_hw(ctx->cons_np, 0, "second_clock");
	KUNIT_EXPECT_NOT_ERR_OR_NULL(test, hw4);
	KUNIT_EXPECT_PTR_EQ(test, hw2, hw4);
}

/* Test DT phandle lookups using wrong index or name fail */
static void clk_parse_clkspec_with_incorrect_index_and_name(struct kunit *test)
{
	struct clk_parse_clkspec_ctx *ctx = test->priv;
	struct clk_hw *hw;

	/* Get clock by index */
	hw = of_clk_get_hw(ctx->cons_np, 2, NULL);
	KUNIT_EXPECT_TRUE(test, IS_ERR(hw));

	/* Get clock by name */
	hw = of_clk_get_hw(ctx->cons_np, 0, "third_clock");
	KUNIT_EXPECT_TRUE(test, IS_ERR(hw));
}

/*
 * Verify that of_clk_get_parent_name() returns the correct clock name when
 * looking up by index through the consumer's clocks property.
 */
static void of_clk_get_parent_name_gets_parent_name(struct kunit *test)
{
	struct clk_parse_clkspec_ctx *ctx = test->priv;
	const char *expected_name = "clk_parse_clkspec_1";

	KUNIT_EXPECT_STREQ(test, expected_name,
			   of_clk_get_parent_name(ctx->cons_np, 0));
}

static void of_clk_get_hw_maps_thru_nexus(struct kunit *test)
{
	struct clk_parse_clkspec_ctx *ctx = test->priv;
	struct clk_hw *expected;
	struct device_node *np;

	np = clk_of_find_node_by_name_kunit(test, NULL, "kunit-clock-nexus-child");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, np);
	expected = of_clk_get_hw(ctx->cons_np, 1, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, expected);

	KUNIT_EXPECT_PTR_EQ(test, expected, of_clk_get_hw(np, 0, NULL));
}

static struct kunit_case clk_parse_clkspec_test_cases[] = {
	KUNIT_CASE(clk_parse_clkspec_with_correct_index_and_name),
	KUNIT_CASE(clk_parse_clkspec_with_incorrect_index_and_name),
	KUNIT_CASE(of_clk_get_parent_name_gets_parent_name),
	KUNIT_CASE(of_clk_get_hw_maps_thru_nexus),
	{}
};

/* Test suite to verify clk_parse_clkspec() */
static struct kunit_suite clk_parse_clkspec_test_suite = {
	.name = "clk_parse_clkspec",
	.init = clk_parse_clkspec_init,
	.test_cases = clk_parse_clkspec_test_cases,
};

kunit_test_suites(
	&clk_assigned_rates_suite,
	&clk_assigned_sscs_suite,
	&clk_hw_get_dev_of_node_test_suite,
	&clk_parse_clkspec_test_suite,
	&clk_leaf_mux_set_rate_parent_test_suite,
	&clk_test_suite,
	&clk_multiple_parents_mux_test_suite,
	&clk_mux_no_reparent_test_suite,
	&clk_mux_notifier_test_suite,
	&clk_orphan_transparent_multiple_parent_mux_test_suite,
	&clk_orphan_transparent_single_parent_test_suite,
	&clk_orphan_two_level_root_last_test_suite,
	&clk_range_test_suite,
	&clk_range_maximize_test_suite,
	&clk_range_minimize_test_suite,
	&clk_register_clk_parent_data_of_suite,
	&clk_register_clk_parent_data_device_suite,
	&clk_single_parent_mux_test_suite,
	&clk_uncached_test_suite,
);
MODULE_DESCRIPTION("Kunit tests for clk framework");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
MODULE_LICENSE("GPL v2");
