// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the runtime IRQ isolation policy.
 *
 * The pure policy cores are called with synthetic masks, so the tests need
 * neither a live cpuset partition nor the static key nor a real irqchip.
 * The descriptor wrapper and the explicit-request hardware path are
 * exercised on a live irqchip by the kselftest.
 */

#include <linux/cpumask.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/irqdomain.h>
#include <kunit/test.h>

#include "internals.h"

struct iso_test_ctx {
	struct irq_desc *desc;
	int virq;
	/* Requested mask of the case, and the masks the cores receive. */
	struct cpumask *src;
	struct cpumask *req;
	struct cpumask *def;
	struct cpumask *hk;
	struct cpumask *onl;
	/* Runtime-isolated set of a case. */
	struct cpumask *iso;
	struct cpumask *out;
};

static irqreturn_t noop_handler(int irq, void *data)
{
	return IRQ_HANDLED;
}

static void noop(struct irq_data *data) { }
static unsigned int noop_ret(struct irq_data *data) { return 0; }

static int fake_set_affinity(struct irq_data *data, const struct cpumask *dest,
			     bool force)
{
	irq_data_update_effective_affinity(data, dest);

	return IRQ_SET_MASK_OK;
}

#define TEST_CHIP(_name, _set_affinity, _flags)				\
	static struct irq_chip _name = {				\
		.name			= #_name,			\
		.irq_startup		= noop_ret,			\
		.irq_shutdown		= noop,				\
		.irq_enable		= noop,				\
		.irq_disable		= noop,				\
		.irq_ack		= noop,				\
		.irq_mask		= noop,				\
		.irq_unmask		= noop,				\
		.irq_set_affinity	= _set_affinity,		\
		.flags			= IRQCHIP_SKIP_SET_WAKE | (_flags), \
	}

TEST_CHIP(filterable_chip, fake_set_affinity, IRQCHIP_AFFINITY_FILTERABLE);
TEST_CHIP(passthrough_chip, fake_set_affinity, IRQCHIP_AFFINITY_PASSTHROUGH);
TEST_CHIP(unmarked_chip, fake_set_affinity, 0);
TEST_CHIP(forwarder_chip, irq_chip_set_affinity_parent, 0);

static int iso_test_init(struct kunit *test)
{
	struct iso_test_ctx *ctx;
	int virq;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->virq = -1;
	ctx->src = kunit_kzalloc(test, cpumask_size(), GFP_KERNEL);
	ctx->req = kunit_kzalloc(test, cpumask_size(), GFP_KERNEL);
	ctx->def = kunit_kzalloc(test, cpumask_size(), GFP_KERNEL);
	ctx->hk = kunit_kzalloc(test, cpumask_size(), GFP_KERNEL);
	ctx->onl = kunit_kzalloc(test, cpumask_size(), GFP_KERNEL);
	ctx->iso = kunit_kzalloc(test, cpumask_size(), GFP_KERNEL);
	ctx->out = kunit_kzalloc(test, cpumask_size(), GFP_KERNEL);
	if (!ctx->src || !ctx->req || !ctx->def || !ctx->hk || !ctx->onl ||
	    !ctx->iso || !ctx->out)
		return -ENOMEM;

	virq = irq_domain_alloc_descs(-1, 1, 0, NUMA_NO_NODE, NULL);
	if (virq < 0)
		return virq;

	ctx->virq = virq;
	/* Publish the context before irq_to_desc() can fail, so .exit frees. */
	test->priv = ctx;
	ctx->desc = irq_to_desc(virq);
	if (!ctx->desc)
		return -ENODEV;

	/* On some architectures, IRQs are NOREQUEST | NOPROBE by default. */
	irq_settings_clr_norequest(ctx->desc);

	return 0;
}

static void iso_test_exit(struct kunit *test)
{
	struct iso_test_ctx *ctx = test->priv;

	if (!ctx || ctx->virq < 0)
		return;

	/*
	 * A case which failed an assertion may still hold the action and
	 * an affinity hint; release both before the descriptor goes away.
	 */
	irq_update_affinity_hint(ctx->virq, NULL);
	if (ctx->desc && ctx->desc->action)
		free_irq(ctx->virq, NULL);
	irq_free_descs(ctx->virq, 1);
	ctx->virq = -1;
}

/*
 * The mask helpers are pure set operations, so the CPU numbers used by a
 * case have to exist on the test machine.  The fallback cases need one
 * housekeeping CPU outside the request.
 */
static void need_two_cpus(struct kunit *test)
{
	if (nr_cpu_ids < 2)
		kunit_skip(test, "requires at least 2 CPUs");
}

static bool can_filter_chain(struct irq_chip *leaf, struct irq_chip *parent)
{
	struct irq_data parent_data = { .chip = parent };
	struct irq_data data = {
		.chip = leaf,
		.parent_data = parent ? &parent_data : NULL,
	};

	return irq_isolation_can_filter(&data);
}

static bool run_select(struct kunit *test, const struct cpumask *src,
		       const struct cpumask *iso, bool auto_placed)
{
	struct iso_test_ctx *ctx = test->priv;

	cpumask_copy(ctx->out, iso);
	if (auto_placed)
		irq_affinity_set_auto(ctx->desc);
	else
		irq_affinity_clr_auto(ctx->desc);

	return __irq_isolation_select_mask(&ctx->desc->irq_data, src, ctx->out,
					   ctx->def, ctx->hk, ctx->onl);
}

static int request_test_irq(struct kunit *test, unsigned long flags)
{
	struct iso_test_ctx *ctx = test->priv;

	irq_set_chip_and_handler(ctx->virq, &filterable_chip, handle_simple_irq);

	return request_irq(ctx->virq, noop_handler, flags, "iso_test", NULL);
}

/* 1: the delivery level alone declares FILTERABLE. */
static void can_filter_leaf_test(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, can_filter_chain(&filterable_chip, NULL));
}

/* 2: a PASSTHROUGH level above the FILTERABLE terminal. */
static void can_filter_passthrough_parent_test(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test,
			  can_filter_chain(&passthrough_chip,
					   &filterable_chip));
}

/* 3: the walk stops at FILTERABLE; an unmarked level below is not seen. */
static void can_filter_filterable_terminates_test(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test,
			  can_filter_chain(&filterable_chip, &unmarked_chip));
}

/* 4: an unmarked level above the terminal disables filtering. */
static void can_filter_unmarked_above_test(struct kunit *test)
{
	KUNIT_EXPECT_FALSE(test,
			   can_filter_chain(&unmarked_chip, &filterable_chip));
}

/* 5: the generic parent forwarder above the terminal needs no mark. */
static void can_filter_generic_forwarder_test(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test,
			  can_filter_chain(&forwarder_chip, &filterable_chip));
}

/* 6: no runtime-isolated CPU, the request is not touched. */
static void select_unaffected_test(struct kunit *test)
{
	struct iso_test_ctx *ctx = test->priv;

	need_two_cpus(test);
	cpumask_set_cpu(0, ctx->src);
	cpumask_set_cpu(1, ctx->src);
	cpumask_set_cpu(0, ctx->onl);
	cpumask_set_cpu(1, ctx->onl);

	KUNIT_EXPECT_FALSE(test, run_select(test, ctx->src, ctx->iso, true));
}

/* 7: an isolated CPU is removed, a remaining online target is kept. */
static void select_isolated_removed_test(struct kunit *test)
{
	struct iso_test_ctx *ctx = test->priv;

	need_two_cpus(test);
	cpumask_set_cpu(0, ctx->src);
	cpumask_set_cpu(1, ctx->src);
	cpumask_set_cpu(1, ctx->iso);
	cpumask_set_cpu(0, ctx->onl);
	cpumask_set_cpu(1, ctx->onl);

	KUNIT_EXPECT_TRUE(test, run_select(test, ctx->src, ctx->iso, true));
	KUNIT_EXPECT_TRUE(test, cpumask_equal(ctx->out, cpumask_of(0)));
}

/* 8: an automatic request which lost every target falls back to hk. */
static void select_fallback_test(struct kunit *test)
{
	struct iso_test_ctx *ctx = test->priv;

	need_two_cpus(test);
	cpumask_set_cpu(0, ctx->src);
	cpumask_set_cpu(0, ctx->iso);
	cpumask_set_cpu(1, ctx->def);
	cpumask_set_cpu(1, ctx->hk);
	cpumask_set_cpu(1, ctx->onl);

	KUNIT_EXPECT_TRUE(test, run_select(test, ctx->src, ctx->iso, true));
	KUNIT_EXPECT_TRUE(test, cpumask_equal(ctx->out, cpumask_of(1)));
}

/* 9: an explicit request which lost every target is kept as requested. */
static void select_explicit_all_isolated_test(struct kunit *test)
{
	struct iso_test_ctx *ctx = test->priv;

	need_two_cpus(test);
	cpumask_set_cpu(0, ctx->src);
	cpumask_set_cpu(0, ctx->iso);
	cpumask_set_cpu(1, ctx->def);
	cpumask_set_cpu(1, ctx->hk);
	cpumask_set_cpu(0, ctx->onl);
	cpumask_set_cpu(1, ctx->onl);

	KUNIT_EXPECT_FALSE(test, run_select(test, ctx->src, ctx->iso, false));
}

/* 10: an automatic request whose targets are all offline is relocated. */
static void select_offline_fallback_test(struct kunit *test)
{
	struct iso_test_ctx *ctx = test->priv;

	need_two_cpus(test);
	cpumask_set_cpu(0, ctx->src);
	cpumask_set_cpu(0, ctx->def);
	cpumask_set_cpu(1, ctx->hk);
	cpumask_set_cpu(1, ctx->onl);

	KUNIT_EXPECT_TRUE(test, run_select(test, ctx->src, ctx->iso, true));
	KUNIT_EXPECT_TRUE(test, cpumask_equal(ctx->out, cpumask_of(1)));
}

/* 11: a boot isolcpus=domain CPU stays while an online target remains. */
static void select_boot_isolated_kept_test(struct kunit *test)
{
	struct iso_test_ctx *ctx = test->priv;

	need_two_cpus(test);
	/*
	 * CPU 0 is the boot isolcpus=domain target: it is not in the
	 * runtime-isolated set and, like every boot-isolated CPU, not in
	 * HK_TYPE_DOMAIN.  @out keeps CPU 0 and still intersects @onl, so
	 * the case pins that an unaffected online target survives the
	 * subtraction.  A wrong hk intersection empties @out and makes
	 * run_select() return false, which the negative run relies on.
	 */
	cpumask_set_cpu(0, ctx->src);
	cpumask_set_cpu(1, ctx->src);
	cpumask_set_cpu(1, ctx->iso);
	cpumask_set_cpu(0, ctx->onl);
	cpumask_set_cpu(1, ctx->onl);

	KUNIT_EXPECT_TRUE(test, run_select(test, ctx->src, ctx->iso, true));
	KUNIT_EXPECT_TRUE(test, cpumask_test_cpu(0, ctx->out));
	KUNIT_EXPECT_FALSE(test, cpumask_test_cpu(1, ctx->out));
}

/* 12: the first widening stage adds a def/hk CPU the placement missed. */
static void widen_default_stage_test(struct kunit *test)
{
	struct iso_test_ctx *ctx = test->priv;

	need_two_cpus(test);
	cpumask_set_cpu(0, ctx->def);
	cpumask_set_cpu(1, ctx->def);
	cpumask_set_cpu(0, ctx->hk);
	cpumask_set_cpu(1, ctx->hk);
	cpumask_set_cpu(0, ctx->onl);
	cpumask_set_cpu(1, ctx->onl);
	cpumask_set_cpu(0, ctx->out);

	KUNIT_EXPECT_TRUE(test, __irq_isolation_widen_mask(true, false,
							   ctx->req, ctx->def,
							   ctx->hk, ctx->onl,
							   ctx->out));
	KUNIT_EXPECT_TRUE(test, cpumask_equal(ctx->out, ctx->hk));

	/* An explicit request is never widened, even with a candidate. */
	cpumask_clear(ctx->out);
	KUNIT_EXPECT_FALSE(test, __irq_isolation_widen_mask(false, false,
							    ctx->req, ctx->def,
							    ctx->hk, ctx->onl,
							    ctx->out));
}

/* 13: the full stage skips the request CPUs and rebuilds the whole hk set. */
static void widen_full_stage_test(struct kunit *test)
{
	struct iso_test_ctx *ctx = test->priv;

	need_two_cpus(test);
	cpumask_set_cpu(0, ctx->req);
	cpumask_set_cpu(0, ctx->hk);
	cpumask_set_cpu(1, ctx->hk);
	cpumask_set_cpu(0, ctx->onl);
	cpumask_set_cpu(1, ctx->onl);
	cpumask_set_cpu(0, ctx->out);

	KUNIT_EXPECT_TRUE(test, __irq_isolation_widen_mask(true, true,
							   ctx->req, ctx->def,
							   ctx->hk, ctx->onl,
							   ctx->out));
	KUNIT_EXPECT_TRUE(test, cpumask_equal(ctx->out, ctx->hk));

	/* The only candidate is in the request: no progress. */
	cpumask_clear(ctx->hk);
	cpumask_clear(ctx->onl);
	cpumask_clear(ctx->out);
	cpumask_set_cpu(0, ctx->hk);
	cpumask_set_cpu(0, ctx->onl);

	KUNIT_EXPECT_FALSE(test, __irq_isolation_widen_mask(true, true,
							    ctx->req, ctx->def,
							    ctx->hk, ctx->onl,
							    ctx->out));
}

/* 14: a mask which adds no CPU outside the failed placement is not used. */
static void widen_no_progress_test(struct kunit *test)
{
	struct iso_test_ctx *ctx = test->priv;

	need_two_cpus(test);
	cpumask_set_cpu(0, ctx->def);
	cpumask_set_cpu(0, ctx->hk);
	cpumask_set_cpu(0, ctx->onl);
	/* CPU 1 is not in the candidate mask and must survive the failure. */
	cpumask_set_cpu(0, ctx->out);
	cpumask_set_cpu(1, ctx->out);

	KUNIT_EXPECT_FALSE(test, __irq_isolation_widen_mask(true, false,
							    ctx->req, ctx->def,
							    ctx->hk, ctx->onl,
							    ctx->out));
	KUNIT_EXPECT_TRUE(test, cpumask_test_cpu(0, ctx->out));
	KUNIT_EXPECT_TRUE(test, cpumask_test_cpu(1, ctx->out));
}

/* 15: a bare irq_set_affinity() is an explicit pin. */
static void provenance_explicit_test(struct kunit *test)
{
	struct iso_test_ctx *ctx = test->priv;

	/* desc_set_defaults() marks a new descriptor automatic. */
	irq_affinity_clr_auto(ctx->desc);
	KUNIT_ASSERT_EQ(test, request_test_irq(test, 0), 0);
	KUNIT_EXPECT_TRUE(test, irq_affinity_is_auto(ctx->desc));

	KUNIT_EXPECT_EQ(test, irq_set_affinity(ctx->virq, cpumask_of(0)), 0);
	KUNIT_EXPECT_FALSE(test, irq_affinity_is_auto(ctx->desc));
	KUNIT_EXPECT_TRUE(test, irqd_has_set(&ctx->desc->irq_data,
					     IRQD_AFFINITY_SET));

	free_irq(ctx->virq, NULL);
}

/* 16: irq_set_affinity_and_hint() keeps the placement automatic. */
static void provenance_hint_test(struct kunit *test)
{
	struct iso_test_ctx *ctx = test->priv;

	KUNIT_ASSERT_EQ(test, request_test_irq(test, 0), 0);
	KUNIT_ASSERT_EQ(test, irq_set_affinity(ctx->virq, cpumask_of(0)), 0);
	KUNIT_EXPECT_FALSE(test, irq_affinity_is_auto(ctx->desc));

	KUNIT_EXPECT_EQ(test,
			irq_set_affinity_and_hint(ctx->virq, cpumask_of(0)), 0);
	KUNIT_EXPECT_TRUE(test, irq_affinity_is_auto(ctx->desc));

	irq_update_affinity_hint(ctx->virq, NULL);
	free_irq(ctx->virq, NULL);
}

/* 17: irq_restore_affinity_auto() leaves an explicit pin explicit. */
static void provenance_restore_auto_test(struct kunit *test)
{
	struct iso_test_ctx *ctx = test->priv;

	KUNIT_ASSERT_EQ(test, request_test_irq(test, 0), 0);
	KUNIT_ASSERT_EQ(test, irq_set_affinity(ctx->virq, cpumask_of(0)), 0);
	KUNIT_EXPECT_FALSE(test, irq_affinity_is_auto(ctx->desc));

	KUNIT_EXPECT_EQ(test,
			irq_restore_affinity_auto(ctx->virq, cpumask_of(0)), 0);
	KUNIT_EXPECT_FALSE(test, irq_affinity_is_auto(ctx->desc));

	free_irq(ctx->virq, NULL);
}

/* 18: a reallocated descriptor starts automatic again. */
static void provenance_new_desc_test(struct kunit *test)
{
	struct iso_test_ctx *ctx = test->priv;

	KUNIT_ASSERT_EQ(test, request_test_irq(test, 0), 0);
	KUNIT_ASSERT_EQ(test, irq_set_affinity(ctx->virq, cpumask_of(0)), 0);
	KUNIT_EXPECT_FALSE(test, irq_affinity_is_auto(ctx->desc));
	free_irq(ctx->virq, NULL);

	irq_free_descs(ctx->virq, 1);
	ctx->virq = irq_domain_alloc_descs(-1, 1, 0, NUMA_NO_NODE, NULL);
	KUNIT_ASSERT_GE(test, ctx->virq, 0);
	ctx->desc = irq_to_desc(ctx->virq);
	KUNIT_ASSERT_PTR_NE(test, ctx->desc, NULL);

	KUNIT_EXPECT_TRUE(test, irq_affinity_is_auto(ctx->desc));
}

static struct kunit_case iso_test_cases[] = {
	KUNIT_CASE(can_filter_leaf_test),
	KUNIT_CASE(can_filter_passthrough_parent_test),
	KUNIT_CASE(can_filter_filterable_terminates_test),
	KUNIT_CASE(can_filter_unmarked_above_test),
	KUNIT_CASE(can_filter_generic_forwarder_test),
	KUNIT_CASE(select_unaffected_test),
	KUNIT_CASE(select_isolated_removed_test),
	KUNIT_CASE(select_fallback_test),
	KUNIT_CASE(select_explicit_all_isolated_test),
	KUNIT_CASE(select_offline_fallback_test),
	KUNIT_CASE(select_boot_isolated_kept_test),
	KUNIT_CASE(widen_default_stage_test),
	KUNIT_CASE(widen_full_stage_test),
	KUNIT_CASE(widen_no_progress_test),
	KUNIT_CASE(provenance_explicit_test),
	KUNIT_CASE(provenance_hint_test),
	KUNIT_CASE(provenance_restore_auto_test),
	KUNIT_CASE(provenance_new_desc_test),
	{}
};

static struct kunit_suite iso_test_suite = {
	.name = "irq_isolation_policy",
	.init = iso_test_init,
	.exit = iso_test_exit,
	.test_cases = iso_test_cases,
};

kunit_test_suite(iso_test_suite);
MODULE_DESCRIPTION("Runtime IRQ isolation policy KUnit tests");
MODULE_LICENSE("GPL");
