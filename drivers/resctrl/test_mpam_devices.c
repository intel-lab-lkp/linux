// SPDX-License-Identifier: GPL-2.0
// Copyright (C) 2025 Arm Ltd.
/* This file is intended to be included into mpam_devices.c */

#include <kunit/test.h>

/*
 * This test catches fields that aren't being sanitised - but can't tell you
 * which one...
 */
static void test__props_mismatch(struct kunit *test)
{
	struct mpam_props parent = { 0 };
	struct mpam_props child;

	memset(&child, 0xff, sizeof(child));
	__props_mismatch(&parent, &child, false);

	memset(&child, 0, sizeof(child));
	KUNIT_EXPECT_EQ(test, memcmp(&parent, &child, sizeof(child)), 0);

	memset(&child, 0xff, sizeof(child));
	__props_mismatch(&parent, &child, true);

	KUNIT_EXPECT_EQ(test, memcmp(&parent, &child, sizeof(child)), 0);
}

static struct list_head fake_classes_list;
static struct mpam_class fake_class = { 0 };
static struct mpam_component fake_comp1 = { 0 };
static struct mpam_component fake_comp2 = { 0 };
static struct mpam_vmsc fake_vmsc1 = { 0 };
static struct mpam_vmsc fake_vmsc2 = { 0 };
static struct mpam_msc fake_msc1 = { 0 };
static struct mpam_msc fake_msc2 = { 0 };
static struct mpam_msc_ris fake_ris1 = { 0 };
static struct mpam_msc_ris fake_ris2 = { 0 };
static struct platform_device fake_pdev = { 0 };

static inline void reset_fake_hierarchy(void)
{
	INIT_LIST_HEAD(&fake_classes_list);

	memset(&fake_class, 0, sizeof(fake_class));
	fake_class.level = 3;
	fake_class.type = MPAM_CLASS_CACHE;
	INIT_LIST_HEAD_RCU(&fake_class.components);
	INIT_LIST_HEAD(&fake_class.classes_list);

	memset(&fake_comp1, 0, sizeof(fake_comp1));
	memset(&fake_comp2, 0, sizeof(fake_comp2));
	fake_comp1.comp_id = 1;
	fake_comp2.comp_id = 2;
	INIT_LIST_HEAD(&fake_comp1.vmsc);
	INIT_LIST_HEAD(&fake_comp1.class_list);
	INIT_LIST_HEAD(&fake_comp2.vmsc);
	INIT_LIST_HEAD(&fake_comp2.class_list);

	memset(&fake_vmsc1, 0, sizeof(fake_vmsc1));
	memset(&fake_vmsc2, 0, sizeof(fake_vmsc2));
	INIT_LIST_HEAD(&fake_vmsc1.ris);
	INIT_LIST_HEAD(&fake_vmsc1.comp_list);
	fake_vmsc1.msc = &fake_msc1;
	INIT_LIST_HEAD(&fake_vmsc2.ris);
	INIT_LIST_HEAD(&fake_vmsc2.comp_list);
	fake_vmsc2.msc = &fake_msc2;

	memset(&fake_msc1, 0, sizeof(fake_msc1));
	memset(&fake_msc2, 0, sizeof(fake_msc2));
	INIT_LIST_HEAD(&fake_msc1.ris);
	INIT_LIST_HEAD(&fake_msc2.ris);
	mutex_init(&fake_msc1.cfg_lock);
	mutex_init(&fake_msc2.cfg_lock);
	mutex_init(&fake_msc1.part_sel_lock);
	mutex_init(&fake_msc2.part_sel_lock);
	fake_msc1.pdev = &fake_pdev;
	fake_msc2.pdev = &fake_pdev;

	memset(&fake_ris1, 0, sizeof(fake_ris1));
	memset(&fake_ris2, 0, sizeof(fake_ris2));
	fake_ris1.ris_idx = 1;
	INIT_LIST_HEAD(&fake_ris1.msc_list);
	fake_ris2.ris_idx = 2;
	INIT_LIST_HEAD(&fake_ris2.msc_list);

	list_add(&fake_class.classes_list, &fake_classes_list);
}

static void test_mpam_enable_merge_features(struct kunit *test)
{
	reset_fake_hierarchy();

	mutex_lock(&mpam_list_lock);

	/* One Class+Comp, two RIS in one vMSC with common features */
	fake_comp1.class = &fake_class;
	list_add(&fake_comp1.class_list, &fake_class.components);
	fake_comp2.class = NULL;
	fake_vmsc1.comp = &fake_comp1;
	list_add(&fake_vmsc1.comp_list, &fake_comp1.vmsc);
	fake_vmsc2.comp = NULL;
	fake_ris1.vmsc = &fake_vmsc1;
	list_add(&fake_ris1.vmsc_list, &fake_vmsc1.ris);
	fake_ris2.vmsc = &fake_vmsc1;
	list_add(&fake_ris2.vmsc_list, &fake_vmsc1.ris);

	mpam_set_feature(mpam_feat_cpor_part, &fake_ris1.props);
	mpam_set_feature(mpam_feat_cpor_part, &fake_ris2.props);
	fake_ris1.props.cpbm_wd = 4;
	fake_ris2.props.cpbm_wd = 4;

	mpam_enable_merge_features(&fake_classes_list);

	KUNIT_EXPECT_TRUE(test, mpam_has_feature(mpam_feat_cpor_part, &fake_class.props));
	KUNIT_EXPECT_EQ(test, fake_class.props.cpbm_wd, 4);

	reset_fake_hierarchy();

	/* One Class+Comp, two RIS in one vMSC with non-overlapping features */
	fake_comp1.class = &fake_class;
	list_add(&fake_comp1.class_list, &fake_class.components);
	fake_comp2.class = NULL;
	fake_vmsc1.comp = &fake_comp1;
	list_add(&fake_vmsc1.comp_list, &fake_comp1.vmsc);
	fake_vmsc2.comp = NULL;
	fake_ris1.vmsc = &fake_vmsc1;
	list_add(&fake_ris1.vmsc_list, &fake_vmsc1.ris);
	fake_ris2.vmsc = &fake_vmsc1;
	list_add(&fake_ris2.vmsc_list, &fake_vmsc1.ris);

	mpam_set_feature(mpam_feat_cpor_part, &fake_ris1.props);
	mpam_set_feature(mpam_feat_cmax_cmin, &fake_ris2.props);
	fake_ris1.props.cpbm_wd = 4;
	fake_ris2.props.cmax_wd = 4;

	mpam_enable_merge_features(&fake_classes_list);

	/* Multiple RIS within one MSC controlling the same resource can be mismatched */
	KUNIT_EXPECT_TRUE(test, mpam_has_feature(mpam_feat_cpor_part, &fake_class.props));
	KUNIT_EXPECT_TRUE(test, mpam_has_feature(mpam_feat_cmax_cmin, &fake_class.props));
	KUNIT_EXPECT_TRUE(test, mpam_has_feature(mpam_feat_cmax_cmin, &fake_vmsc1.props));
	KUNIT_EXPECT_EQ(test, fake_class.props.cpbm_wd, 4);
	KUNIT_EXPECT_EQ(test, fake_vmsc1.props.cmax_wd, 4);
	KUNIT_EXPECT_EQ(test, fake_class.props.cmax_wd, 4);

	reset_fake_hierarchy();

	/* One Class+Comp, two MSC with overlapping features */
	fake_comp1.class = &fake_class;
	list_add(&fake_comp1.class_list, &fake_class.components);
	fake_comp2.class = NULL;
	fake_vmsc1.comp = &fake_comp1;
	list_add(&fake_vmsc1.comp_list, &fake_comp1.vmsc);
	fake_vmsc2.comp = &fake_comp1;
	list_add(&fake_vmsc2.comp_list, &fake_comp1.vmsc);
	fake_ris1.vmsc = &fake_vmsc1;
	list_add(&fake_ris1.vmsc_list, &fake_vmsc1.ris);
	fake_ris2.vmsc = &fake_vmsc2;
	list_add(&fake_ris2.vmsc_list, &fake_vmsc2.ris);

	mpam_set_feature(mpam_feat_cpor_part, &fake_ris1.props);
	mpam_set_feature(mpam_feat_cpor_part, &fake_ris2.props);
	fake_ris1.props.cpbm_wd = 4;
	fake_ris2.props.cpbm_wd = 4;

	mpam_enable_merge_features(&fake_classes_list);

	KUNIT_EXPECT_TRUE(test, mpam_has_feature(mpam_feat_cpor_part, &fake_class.props));
	KUNIT_EXPECT_EQ(test, fake_class.props.cpbm_wd, 4);

	reset_fake_hierarchy();

	/* One Class+Comp, two MSC with non-overlapping features */
	fake_comp1.class = &fake_class;
	list_add(&fake_comp1.class_list, &fake_class.components);
	fake_comp2.class = NULL;
	fake_vmsc1.comp = &fake_comp1;
	list_add(&fake_vmsc1.comp_list, &fake_comp1.vmsc);
	fake_vmsc2.comp = &fake_comp1;
	list_add(&fake_vmsc2.comp_list, &fake_comp1.vmsc);
	fake_ris1.vmsc = &fake_vmsc1;
	list_add(&fake_ris1.vmsc_list, &fake_vmsc1.ris);
	fake_ris2.vmsc = &fake_vmsc2;
	list_add(&fake_ris2.vmsc_list, &fake_vmsc2.ris);

	mpam_set_feature(mpam_feat_cpor_part, &fake_ris1.props);
	mpam_set_feature(mpam_feat_cmax_cmin, &fake_ris2.props);
	fake_ris1.props.cpbm_wd = 4;
	fake_ris2.props.cmax_wd = 4;

	mpam_enable_merge_features(&fake_classes_list);

	/*
	 * Multiple RIS in different MSC can't control the same resource,
	 * mismatched features can not be supported.
	 */
	KUNIT_EXPECT_FALSE(test, mpam_has_feature(mpam_feat_cpor_part, &fake_class.props));
	KUNIT_EXPECT_FALSE(test, mpam_has_feature(mpam_feat_cmax_cmin, &fake_class.props));
	KUNIT_EXPECT_EQ(test, fake_class.props.cpbm_wd, 0);
	KUNIT_EXPECT_EQ(test, fake_class.props.cmax_wd, 0);

	reset_fake_hierarchy();

	/* One Class+Comp, two MSC with incompatible overlapping features */
	fake_comp1.class = &fake_class;
	list_add(&fake_comp1.class_list, &fake_class.components);
	fake_comp2.class = NULL;
	fake_vmsc1.comp = &fake_comp1;
	list_add(&fake_vmsc1.comp_list, &fake_comp1.vmsc);
	fake_vmsc2.comp = &fake_comp1;
	list_add(&fake_vmsc2.comp_list, &fake_comp1.vmsc);
	fake_ris1.vmsc = &fake_vmsc1;
	list_add(&fake_ris1.vmsc_list, &fake_vmsc1.ris);
	fake_ris2.vmsc = &fake_vmsc2;
	list_add(&fake_ris2.vmsc_list, &fake_vmsc2.ris);

	mpam_set_feature(mpam_feat_cpor_part, &fake_ris1.props);
	mpam_set_feature(mpam_feat_cpor_part, &fake_ris2.props);
	mpam_set_feature(mpam_feat_mbw_part, &fake_ris1.props);
	mpam_set_feature(mpam_feat_mbw_part, &fake_ris2.props);
	fake_ris1.props.cpbm_wd = 5;
	fake_ris2.props.cpbm_wd = 3;
	fake_ris1.props.mbw_pbm_bits = 5;
	fake_ris2.props.mbw_pbm_bits = 3;

	mpam_enable_merge_features(&fake_classes_list);

	/*
	 * Multiple RIS in different MSC can't control the same resource,
	 * mismatched features can not be supported.
	 */
	KUNIT_EXPECT_FALSE(test, mpam_has_feature(mpam_feat_cpor_part, &fake_class.props));
	KUNIT_EXPECT_FALSE(test, mpam_has_feature(mpam_feat_mbw_part, &fake_class.props));
	KUNIT_EXPECT_EQ(test, fake_class.props.cpbm_wd, 0);
	KUNIT_EXPECT_EQ(test, fake_class.props.mbw_pbm_bits, 0);

	reset_fake_hierarchy();

	/* One Class+Comp, two MSC with overlapping features that need tweaking */
	fake_comp1.class = &fake_class;
	list_add(&fake_comp1.class_list, &fake_class.components);
	fake_comp2.class = NULL;
	fake_vmsc1.comp = &fake_comp1;
	list_add(&fake_vmsc1.comp_list, &fake_comp1.vmsc);
	fake_vmsc2.comp = &fake_comp1;
	list_add(&fake_vmsc2.comp_list, &fake_comp1.vmsc);
	fake_ris1.vmsc = &fake_vmsc1;
	list_add(&fake_ris1.vmsc_list, &fake_vmsc1.ris);
	fake_ris2.vmsc = &fake_vmsc2;
	list_add(&fake_ris2.vmsc_list, &fake_vmsc2.ris);

	mpam_set_feature(mpam_feat_mbw_min, &fake_ris1.props);
	mpam_set_feature(mpam_feat_mbw_min, &fake_ris2.props);
	mpam_set_feature(mpam_feat_cmax_cmax, &fake_ris1.props);
	mpam_set_feature(mpam_feat_cmax_cmax, &fake_ris2.props);
	fake_ris1.props.bwa_wd = 5;
	fake_ris2.props.bwa_wd = 3;
	fake_ris1.props.cmax_wd = 5;
	fake_ris2.props.cmax_wd = 3;

	mpam_enable_merge_features(&fake_classes_list);

	/*
	 * RIS with different control properties need to be sanitised so the
	 * class has the common set of properties.
	 */
	KUNIT_EXPECT_TRUE(test, mpam_has_feature(mpam_feat_mbw_min, &fake_class.props));
	KUNIT_EXPECT_TRUE(test, mpam_has_feature(mpam_feat_cmax_cmax, &fake_class.props));
	KUNIT_EXPECT_EQ(test, fake_class.props.bwa_wd, 3);
	KUNIT_EXPECT_EQ(test, fake_class.props.cmax_wd, 3);

	reset_fake_hierarchy();

	/* One Class Two Comp with overlapping features */
	fake_comp1.class = &fake_class;
	list_add(&fake_comp1.class_list, &fake_class.components);
	fake_comp2.class = &fake_class;
	list_add(&fake_comp2.class_list, &fake_class.components);
	fake_vmsc1.comp = &fake_comp1;
	list_add(&fake_vmsc1.comp_list, &fake_comp1.vmsc);
	fake_vmsc2.comp = &fake_comp2;
	list_add(&fake_vmsc2.comp_list, &fake_comp2.vmsc);
	fake_ris1.vmsc = &fake_vmsc1;
	list_add(&fake_ris1.vmsc_list, &fake_vmsc1.ris);
	fake_ris2.vmsc = &fake_vmsc2;
	list_add(&fake_ris2.vmsc_list, &fake_vmsc2.ris);

	mpam_set_feature(mpam_feat_cpor_part, &fake_ris1.props);
	mpam_set_feature(mpam_feat_cpor_part, &fake_ris2.props);
	fake_ris1.props.cpbm_wd = 4;
	fake_ris2.props.cpbm_wd = 4;

	mpam_enable_merge_features(&fake_classes_list);

	KUNIT_EXPECT_TRUE(test, mpam_has_feature(mpam_feat_cpor_part, &fake_class.props));
	KUNIT_EXPECT_EQ(test, fake_class.props.cpbm_wd, 4);

	reset_fake_hierarchy();

	/* One Class Two Comp with non-overlapping features */
	fake_comp1.class = &fake_class;
	list_add(&fake_comp1.class_list, &fake_class.components);
	fake_comp2.class = &fake_class;
	list_add(&fake_comp2.class_list, &fake_class.components);
	fake_vmsc1.comp = &fake_comp1;
	list_add(&fake_vmsc1.comp_list, &fake_comp1.vmsc);
	fake_vmsc2.comp = &fake_comp2;
	list_add(&fake_vmsc2.comp_list, &fake_comp2.vmsc);
	fake_ris1.vmsc = &fake_vmsc1;
	list_add(&fake_ris1.vmsc_list, &fake_vmsc1.ris);
	fake_ris2.vmsc = &fake_vmsc2;
	list_add(&fake_ris2.vmsc_list, &fake_vmsc2.ris);

	mpam_set_feature(mpam_feat_cpor_part, &fake_ris1.props);
	mpam_set_feature(mpam_feat_cmax_cmin, &fake_ris2.props);
	fake_ris1.props.cpbm_wd = 4;
	fake_ris2.props.cmax_wd = 4;

	mpam_enable_merge_features(&fake_classes_list);

	/*
	 * Multiple components can't control the same resource, mismatched features can
	 * not be supported.
	 */
	KUNIT_EXPECT_FALSE(test, mpam_has_feature(mpam_feat_cpor_part, &fake_class.props));
	KUNIT_EXPECT_FALSE(test, mpam_has_feature(mpam_feat_cmax_cmin, &fake_class.props));
	KUNIT_EXPECT_EQ(test, fake_class.props.cpbm_wd, 0);
	KUNIT_EXPECT_EQ(test, fake_class.props.cmax_wd, 0);

	mutex_unlock(&mpam_list_lock);
}

static void __test_mpam_reset_msc_bitmap(struct mpam_msc *msc, u16 reg, u16 wd)
{
	/* Avoid warnings when running with CONFIG_DEBUG_PREEMPT */
	guard(preempt)();

	mpam_reset_msc_bitmap(msc, reg, wd);
}

static void test_mpam_reset_msc_bitmap(struct kunit *test)
{
	char __iomem *buf = (__force char __iomem *)kunit_kzalloc(test, SZ_16K, GFP_KERNEL);
	struct mpam_msc fake_msc = {};
	u32 *test_result;

	if (!buf)
		return;

	fake_msc.mapped_hwpage = buf;
	fake_msc.mapped_hwpage_sz = SZ_16K;
	cpumask_copy(&fake_msc.accessibility, cpu_possible_mask);

	/* Satisfy lockdep checks */
	mutex_init(&fake_msc.part_sel_lock);
	mutex_lock(&fake_msc.part_sel_lock);

	test_result = (__force u32 *)(buf + MPAMCFG_CPBM);

	__test_mpam_reset_msc_bitmap(&fake_msc, MPAMCFG_CPBM, 0);
	KUNIT_EXPECT_EQ(test, test_result[0], 0);
	KUNIT_EXPECT_EQ(test, test_result[1], 0);
	test_result[0] = 0;
	test_result[1] = 0;

	__test_mpam_reset_msc_bitmap(&fake_msc, MPAMCFG_CPBM, 1);
	KUNIT_EXPECT_EQ(test, test_result[0], 1);
	KUNIT_EXPECT_EQ(test, test_result[1], 0);
	test_result[0] = 0;
	test_result[1] = 0;

	__test_mpam_reset_msc_bitmap(&fake_msc, MPAMCFG_CPBM, 16);
	KUNIT_EXPECT_EQ(test, test_result[0], 0xffff);
	KUNIT_EXPECT_EQ(test, test_result[1], 0);
	test_result[0] = 0;
	test_result[1] = 0;

	__test_mpam_reset_msc_bitmap(&fake_msc, MPAMCFG_CPBM, 32);
	KUNIT_EXPECT_EQ(test, test_result[0], 0xffffffff);
	KUNIT_EXPECT_EQ(test, test_result[1], 0);
	test_result[0] = 0;
	test_result[1] = 0;

	__test_mpam_reset_msc_bitmap(&fake_msc, MPAMCFG_CPBM, 33);
	KUNIT_EXPECT_EQ(test, test_result[0], 0xffffffff);
	KUNIT_EXPECT_EQ(test, test_result[1], 1);
	test_result[0] = 0;
	test_result[1] = 0;

	mutex_unlock(&fake_msc.part_sel_lock);
}

static void test_mpam_component_partid_narrowing(struct kunit *test)
{
	reset_fake_hierarchy();
	fake_comp1.class = &fake_class;
	list_add(&fake_comp1.class_list, &fake_class.components);
	fake_vmsc1.comp = &fake_comp1;
	list_add(&fake_vmsc1.comp_list, &fake_comp1.vmsc);
	fake_ris1.vmsc = &fake_vmsc1;
	fake_ris2.vmsc = &fake_vmsc1;
	list_add(&fake_ris1.vmsc_list, &fake_vmsc1.ris);
	list_add(&fake_ris2.vmsc_list, &fake_vmsc1.ris);

	fake_msc1.nr_intpartids = 4;
	KUNIT_EXPECT_TRUE(test, mpam_component_all_mscs_narrow(&fake_comp1));

	fake_msc1.nr_intpartids = 0;
	KUNIT_EXPECT_FALSE(test, mpam_component_all_mscs_narrow(&fake_comp1));

	fake_class.type = MPAM_CLASS_UNKNOWN;
	fake_msc1.nr_intpartids = 4;
	KUNIT_EXPECT_FALSE(test, mpam_component_all_mscs_narrow(&fake_comp1));
}

static void test_mpam_component_safe_partid_max(struct kunit *test)
{
	reset_fake_hierarchy();
	fake_comp1.class = &fake_class;
	list_add(&fake_comp1.class_list, &fake_class.components);
	fake_vmsc1.comp = &fake_comp1;
	list_add(&fake_vmsc1.comp_list, &fake_comp1.vmsc);
	fake_vmsc2.comp = &fake_comp1;
	list_add(&fake_vmsc2.comp_list, &fake_comp1.vmsc);
	fake_msc1.nr_intpartids = 4;
	fake_msc2.nr_intpartids = 4;
	fake_msc1.nr_intpartids = 4;
	fake_msc2.nr_intpartids = 8;

	fake_comp1.uses_partid_narrowing = true;
	KUNIT_EXPECT_EQ(test, mpam_component_safe_partid_max(&fake_comp1, 255),
			255);

	fake_comp1.uses_partid_narrowing = false;
	KUNIT_EXPECT_EQ(test, mpam_component_safe_partid_max(&fake_comp1, 255),
			3);

	fake_msc1.nr_intpartids = 0;
	fake_msc2.nr_intpartids = 0;
	KUNIT_EXPECT_EQ(test, mpam_component_safe_partid_max(&fake_comp1, 255),
			255);
}

static void test_mpam_components_choose_partid_mode(struct kunit *test)
{
	u16 saved_partid_max;

	reset_fake_hierarchy();
	fake_comp1.class = &fake_class;
	fake_comp2.class = &fake_class;
	list_add(&fake_comp1.class_list, &fake_class.components);
	list_add(&fake_comp2.class_list, &fake_class.components);

	fake_vmsc1.comp = &fake_comp1;
	fake_vmsc2.comp = &fake_comp2;
	list_add(&fake_vmsc1.comp_list, &fake_comp1.vmsc);
	list_add(&fake_vmsc2.comp_list, &fake_comp2.vmsc);
	fake_msc1.nr_intpartids = 4;
	fake_msc1.nr_intpartids = 32;
	fake_msc2.nr_intpartids = 0;
	fake_msc2.partid_max = 255;

	mutex_lock(&mpam_list_lock);
	spin_lock(&partid_max_lock);
	saved_partid_max = mpam_partid_max;
	mpam_partid_max = 255;
	spin_unlock(&partid_max_lock);

	mpam_enable_set_partid_narrowing(&fake_classes_list);

	KUNIT_EXPECT_TRUE(test, mpam_has_partid_narrowing());
	KUNIT_EXPECT_TRUE(test, fake_comp1.uses_partid_narrowing);
	KUNIT_EXPECT_FALSE(test, fake_comp2.uses_partid_narrowing);
	KUNIT_EXPECT_EQ(test, mpam_partid_max, 255);

	spin_lock(&partid_max_lock);
	mpam_partid_max = saved_partid_max;
	spin_unlock(&partid_max_lock);
	partid_narrowing_enabled = false;
	mutex_unlock(&mpam_list_lock);
}

static void test_mpam_logical_partid_allocator(struct kunit *test)
{
	unsigned long entries[BITS_TO_LONGS(8)] = {};
	unsigned long pending[BITS_TO_LONGS(8)] = {};
	unsigned long intpartids[BITS_TO_LONGS(4)] = {};
	u16 map[8] = {};
	u16 pair[] = { 1, 2 };
	u16 partid;
	int ret;

	reset_fake_hierarchy();
	fake_comp1.class = &fake_class;
	fake_comp1.uses_partid_narrowing = true;
	list_add(&fake_comp1.class_list, &fake_class.components);
	fake_vmsc1.comp = &fake_comp1;
	list_add(&fake_vmsc1.comp_list, &fake_comp1.vmsc);
	fake_ris1.vmsc = &fake_vmsc1;
	fake_ris2.vmsc = &fake_vmsc1;
	list_add(&fake_ris1.vmsc_list, &fake_vmsc1.ris);
	list_add(&fake_ris2.vmsc_list, &fake_vmsc1.ris);

	fake_msc1.nr_intpartids = 4;
	fake_msc1.partid_to_intpartid = map;
	fake_msc1.intpartid_allocated = intpartids;
	fake_msc1.partid_has_entry = entries;
	fake_msc1.partid_pending = pending;
	__set_bit(0, intpartids);
	__set_bit(0, entries);

	ret = mpam_prepare_partid_entries(&fake_comp1, pair, ARRAY_SIZE(pair));
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, map[1], 1);
	KUNIT_EXPECT_EQ(test, map[2], 2);
	KUNIT_EXPECT_TRUE(test,
			  mpam_component_has_partid_entries(&fake_comp1, 1));
	KUNIT_EXPECT_TRUE(test, test_bit(1, pending));
	KUNIT_EXPECT_EQ(test, bitmap_weight(intpartids, 4), 3);

	partid = 3;
	KUNIT_ASSERT_EQ(test, mpam_prepare_partid_entries(&fake_comp1, &partid, 1), 0);
	partid = 4;
	KUNIT_EXPECT_EQ(test, mpam_prepare_partid_entries(&fake_comp1, &partid, 1),
			-ENOSPC);
}

struct test_partid_maps {
	DECLARE_BITMAP(entries1, 8);
	DECLARE_BITMAP(entries2, 8);
	DECLARE_BITMAP(pending1, 8);
	DECLARE_BITMAP(pending2, 8);
	DECLARE_BITMAP(intpartids1, 4);
	DECLARE_BITMAP(intpartids2, 4);
	u16 map1[8];
	u16 map2[8];
};

static struct test_partid_maps *setup_test_partid_maps(struct kunit *test)
{
	struct test_partid_maps *maps;

	maps = kunit_kzalloc(test, sizeof(*maps), GFP_KERNEL);
	if (!maps)
		return NULL;

	reset_fake_hierarchy();
	fake_comp1.class = &fake_class;
	fake_comp1.uses_partid_narrowing = true;
	list_add(&fake_comp1.class_list, &fake_class.components);
	fake_vmsc1.comp = &fake_comp1;
	fake_vmsc2.comp = &fake_comp1;
	fake_vmsc1.msc = &fake_msc1;
	fake_vmsc2.msc = &fake_msc2;
	list_add(&fake_vmsc1.comp_list, &fake_comp1.vmsc);
	list_add(&fake_vmsc2.comp_list, &fake_comp1.vmsc);
	fake_ris1.vmsc = &fake_vmsc1;
	fake_ris2.vmsc = &fake_vmsc2;
	list_add(&fake_ris1.vmsc_list, &fake_vmsc1.ris);
	list_add(&fake_ris2.vmsc_list, &fake_vmsc2.ris);
	list_add(&fake_ris1.msc_list, &fake_msc1.ris);
	list_add(&fake_ris2.msc_list, &fake_msc2.ris);
	fake_msc1.nr_intpartids = 4;
	fake_msc2.nr_intpartids = 4;
	fake_msc1.partid_to_intpartid = maps->map1;
	fake_msc2.partid_to_intpartid = maps->map2;
	fake_msc1.partid_has_entry = maps->entries1;
	fake_msc2.partid_has_entry = maps->entries2;
	fake_msc1.partid_pending = maps->pending1;
	fake_msc2.partid_pending = maps->pending2;
	fake_msc1.intpartid_allocated = maps->intpartids1;
	fake_msc2.intpartid_allocated = maps->intpartids2;
	fake_msc1.partid_max = 7;
	fake_msc2.partid_max = 7;
	fake_msc1.iface = MPAM_IFACE_MMIO;
	fake_msc2.iface = MPAM_IFACE_MMIO;
	__set_bit(0, maps->intpartids1);
	__set_bit(0, maps->intpartids2);
	__set_bit(0, maps->entries1);
	__set_bit(0, maps->entries2);
	return maps;
}

static void test_mpam_partid_pair_preflight(struct kunit *test)
{
	struct test_partid_maps *maps = setup_test_partid_maps(test);
	u16 pair[] = { 6, 7 };
	u16 repeated[] = { 6, 6 };
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, maps);
	__set_bit(1, maps->intpartids2);
	__set_bit(2, maps->intpartids2);
	ret = mpam_prepare_partid_entries(&fake_comp1, pair, ARRAY_SIZE(pair));
	KUNIT_EXPECT_EQ(test, ret, -ENOSPC);
	KUNIT_EXPECT_EQ(test, bitmap_weight(maps->intpartids1, 4), 1);
	KUNIT_EXPECT_EQ(test, bitmap_weight(maps->intpartids2, 4), 3);
	KUNIT_EXPECT_FALSE(test, test_bit(6, maps->entries1));
	KUNIT_EXPECT_FALSE(test, test_bit(6, maps->entries2));

	ret = mpam_prepare_partid_entries(&fake_comp1, repeated, ARRAY_SIZE(repeated));
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_TRUE(test, test_bit(6, maps->entries1));
	KUNIT_EXPECT_TRUE(test, test_bit(6, maps->entries2));
}

static void test_mpam_partid_pair_allocation(struct kunit *test)
{
	struct test_partid_maps *maps = setup_test_partid_maps(test);
	u16 pair[] = { 6, 7 };
	u16 partid = 4;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, maps);
	__set_bit(1, maps->intpartids2);
	ret = mpam_prepare_partid_entries(&fake_comp1, pair, ARRAY_SIZE(pair));
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, maps->map1[6], 1);
	KUNIT_EXPECT_EQ(test, maps->map2[6], 2);
	KUNIT_EXPECT_EQ(test, maps->map1[7], 2);
	KUNIT_EXPECT_EQ(test, maps->map2[7], 3);
	ret = mpam_prepare_partid_entries(&fake_comp1, pair, ARRAY_SIZE(pair));
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, bitmap_weight(maps->intpartids1, 4), 3);
	KUNIT_EXPECT_EQ(test, bitmap_weight(maps->intpartids2, 4), 4);
	KUNIT_EXPECT_EQ(test, mpam_prepare_partid_entries(&fake_comp1, &partid, 1),
			-ENOSPC);
}

static void test_mpam_default_partid_selection(struct kunit *test)
{
	for (u16 partid = 0; partid < 8; partid++) {
		KUNIT_EXPECT_EQ(test, mpam_default_partid(partid, false), 0);
		KUNIT_EXPECT_EQ(test, mpam_default_partid(partid, true),
				partid & 1);
	}
}

static void test_mpam_cleanup_srcu(void *arg)
{
	struct srcu_struct *srcu = arg;

	cleanup_srcu_struct(srcu);
	memset(srcu, 0, sizeof(*srcu));
}

static void test_mpam_partid_release_retry(struct kunit *test)
{
	struct test_partid_maps *maps = setup_test_partid_maps(test);
	void *regs1, *regs2;
	u16 partid = 6;
	int ret;

	if (!IS_ENABLED(CONFIG_SMP)) {
		kunit_skip(test, "Requires an unavailable CPU target");
		return;
	}
	KUNIT_ASSERT_NOT_NULL(test, maps);
	/* The driver skips SRCU setup when the virtual CPU has no MPAM. */
	if (!mpam_srcu.sda) {
		KUNIT_ASSERT_EQ(test, init_srcu_struct(&mpam_srcu), 0);
		ret = kunit_add_action_or_reset(test, test_mpam_cleanup_srcu,
						&mpam_srcu);
		KUNIT_ASSERT_EQ(test, ret, 0);
	}
	regs1 = kunit_kzalloc(test, SZ_64K, GFP_KERNEL);
	regs2 = kunit_kzalloc(test, SZ_64K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs1);
	KUNIT_ASSERT_NOT_NULL(test, regs2);
	fake_msc1.mapped_hwpage = (void __iomem *)regs1;
	fake_msc2.mapped_hwpage = (void __iomem *)regs2;
	fake_msc1.mapped_hwpage_sz = SZ_64K;
	fake_msc2.mapped_hwpage_sz = SZ_64K;
	KUNIT_ASSERT_EQ(test, mpam_prepare_partid_entries(&fake_comp1, &partid, 1), 0);
	cpus_read_lock();
	cpumask_set_cpu(raw_smp_processor_id(), &fake_msc1.accessibility);
	cpumask_clear(&fake_msc2.accessibility);
	ret = mpam_release_partid(&fake_comp1, 6, 0);
	cpus_read_unlock();
	KUNIT_EXPECT_LT(test, ret, 0);
	KUNIT_EXPECT_TRUE(test, test_bit(1, maps->intpartids1));
	KUNIT_EXPECT_TRUE(test, test_bit(1, maps->intpartids2));
	KUNIT_EXPECT_TRUE(test, test_bit(6, maps->entries1));
	KUNIT_EXPECT_TRUE(test, test_bit(6, maps->entries2));

	cpus_read_lock();
	cpumask_set_cpu(raw_smp_processor_id(), &fake_msc2.accessibility);
	ret = mpam_release_partid(&fake_comp1, 6, 0);
	cpus_read_unlock();
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_FALSE(test, test_bit(1, maps->intpartids1));
	KUNIT_EXPECT_FALSE(test, test_bit(1, maps->intpartids2));
	KUNIT_EXPECT_FALSE(test, test_bit(6, maps->entries1));
	KUNIT_EXPECT_FALSE(test, test_bit(6, maps->entries2));
	KUNIT_EXPECT_EQ(test, maps->map1[6], 0);
	KUNIT_EXPECT_EQ(test, maps->map2[6], 0);
	partid = 4;
	KUNIT_ASSERT_EQ(test, mpam_prepare_partid_entries(&fake_comp1, &partid, 1), 0);
	KUNIT_EXPECT_EQ(test, maps->map1[4], 1);
	KUNIT_EXPECT_EQ(test, maps->map2[4], 1);
}

struct test_mapping_update {
	struct test_partid_maps *maps;
	struct list_head saved_classes;
	struct list_head saved_mscs;
	unsigned int saved_count;
	u16 saved_partid_max;
	bool saved_published;
	bool saved_enabled;
	bool saved_failed;
	bool fail_config;
	int fail_enable;
	int fail_restore;
	unsigned int map_writes;
	unsigned int config_writes;
	bool published_without_config;
	unsigned int code_removals;
	u16 hardware_map[2][8];
};

static void test_restore_mapping_state(void *arg)
{
	struct test_mapping_update *state = arg;

	list_splice_init(&mpam_classes, &fake_classes_list);
	list_splice_init(&state->saved_classes, &mpam_classes);
	list_del_init(&fake_msc1.all_msc_list);
	list_del_init(&fake_msc2.all_msc_list);
	list_splice_init(&state->saved_mscs, &mpam_all_msc);
	default_partid_count = state->saved_count;
	partid_narrowing_enabled = state->saved_enabled;
	partid_mapping_failed = state->saved_failed;
	spin_lock(&partid_max_lock);
	mpam_partid_max = state->saved_partid_max;
	partid_max_published = state->saved_published;
	spin_unlock(&partid_max_lock);
}

static void test_mapping_failure_stub(void)
{
	WRITE_ONCE(partid_mapping_failed, true);
}

static int test_mapping_touch_stub(struct mpam_msc *msc,
				   int (*fn)(void *arg), void *arg)
{
	struct kunit *test = kunit_get_current_test();
	struct test_mapping_update *state = test->priv;

	if (fn == __write_internal_config) {
		state->config_writes++;
		return state->fail_config ? -EIO : 0;
	}
	if (fn == __mpam_set_partid_map) {
		struct mpam_partid_map_arg *map = arg;
		unsigned int index = msc == &fake_msc1 ? 0 : 1;

		state->map_writes++;
		if (!state->config_writes)
			state->published_without_config = true;
		if (default_partid_count == 2 && map->partid == state->fail_enable) {
			state->fail_enable = -1;
			return -EIO;
		}
		if (default_partid_count == 1 && map->partid == state->fail_restore) {
			state->fail_restore = -1;
			return -EIO;
		}
		if (default_partid_count == 1 && map->partid == 1 &&
		    map->intpartid == 0)
			state->code_removals++;
		state->hardware_map[index][map->partid] = map->intpartid;
	}

	return 0;
}

static struct test_mapping_update *setup_mapping_update(struct kunit *test)
{
	struct test_mapping_update *state;
	int ret;

	state = kunit_kzalloc(test, sizeof(*state), GFP_KERNEL);
	if (!state)
		return NULL;
	if (!mpam_srcu.sda) {
		if (init_srcu_struct(&mpam_srcu))
			return NULL;
		ret = kunit_add_action_or_reset(test, test_mpam_cleanup_srcu,
						&mpam_srcu);
		if (ret)
			return NULL;
	}
	state->maps = setup_test_partid_maps(test);
	if (!state->maps)
		return NULL;
	fake_comp1.cfg = kunit_kcalloc(test, 8, sizeof(*fake_comp1.cfg), GFP_KERNEL);
	if (!fake_comp1.cfg)
		return NULL;
	fake_ris1.in_reset_state = true;
	fake_ris2.in_reset_state = true;
	state->saved_count = default_partid_count;
	state->saved_enabled = partid_narrowing_enabled;
	state->saved_failed = partid_mapping_failed;
	spin_lock(&partid_max_lock);
	state->saved_partid_max = mpam_partid_max;
	state->saved_published = partid_max_published;
	mpam_partid_max = 7;
	partid_max_published = true;
	spin_unlock(&partid_max_lock);
	INIT_LIST_HEAD(&state->saved_classes);
	list_splice_init(&mpam_classes, &state->saved_classes);
	list_splice_init(&fake_classes_list, &mpam_classes);
	INIT_LIST_HEAD(&state->saved_mscs);
	list_splice_init(&mpam_all_msc, &state->saved_mscs);
	INIT_LIST_HEAD(&fake_msc1.all_msc_list);
	INIT_LIST_HEAD(&fake_msc2.all_msc_list);
	list_add_tail(&fake_msc1.all_msc_list, &mpam_all_msc);
	list_add_tail(&fake_msc2.all_msc_list, &mpam_all_msc);
	default_partid_count = 1;
	partid_narrowing_enabled = true;
	partid_mapping_failed = false;
	state->fail_enable = -1;
	state->fail_restore = -1;
	test->priv = state;
	ret = kunit_add_action_or_reset(test, test_restore_mapping_state, state);
	if (ret)
		return NULL;
	kunit_activate_static_stub(test, mpam_touch_msc, test_mapping_touch_stub);
	kunit_activate_static_stub(test, mpam_fail_partid_mapping,
				   test_mapping_failure_stub);

	return state;
}

static void test_mpam_cdp_disable_restore_failure(struct kunit *test)
{
	struct test_mapping_update *state = setup_mapping_update(test);
	u16 code_partid = 1;
	unsigned int i;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, state);
	KUNIT_ASSERT_EQ(test, mpam_prepare_partid_entries(&fake_comp1, &code_partid, 1), 0);
	mpam_finish_partid(&fake_comp1, code_partid);
	default_partid_count = 2;
	for (i = 0; i < 8; i++) {
		state->hardware_map[0][i] = i & 1;
		state->hardware_map[1][i] = i & 1;
	}
	state->fail_restore = 3;
	cpus_read_lock();
	ret = mpam_set_cdp_mapping(false);
	cpus_read_unlock();

	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_TRUE(test, mpam_partid_mapping_failed());
	KUNIT_EXPECT_EQ(test, state->hardware_map[0][3], 1);
	KUNIT_EXPECT_EQ(test, state->code_removals, 0);
	KUNIT_EXPECT_TRUE(test, test_bit(1, state->maps->intpartids1));
	KUNIT_EXPECT_TRUE(test, test_bit(1, state->maps->intpartids2));
	KUNIT_EXPECT_TRUE(test, test_bit(1, state->maps->entries1));
	KUNIT_EXPECT_TRUE(test, test_bit(1, state->maps->entries2));
}

static void test_mpam_cdp_enable_rollback_failure(struct kunit *test)
{
	struct test_mapping_update *state = setup_mapping_update(test);
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, state);
	state->fail_enable = 5;
	state->fail_restore = 3;
	cpus_read_lock();
	ret = mpam_set_cdp_mapping(true);
	cpus_read_unlock();

	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_TRUE(test, mpam_partid_mapping_failed());
	KUNIT_EXPECT_EQ(test, state->hardware_map[0][3], 1);
	KUNIT_EXPECT_EQ(test, state->code_removals, 0);
	KUNIT_EXPECT_TRUE(test, test_bit(1, state->maps->intpartids1));
	KUNIT_EXPECT_TRUE(test, test_bit(1, state->maps->intpartids2));
	KUNIT_EXPECT_TRUE(test, test_bit(1, state->maps->pending1));
	KUNIT_EXPECT_TRUE(test, test_bit(1, state->maps->pending2));
}

static void test_mpam_config_restore_failure(struct kunit *test)
{
	struct test_mapping_update *state = setup_mapping_update(test);

	KUNIT_ASSERT_NOT_NULL(test, state);
	state->fail_config = true;
	cpus_read_lock();
	scoped_guard(srcu, &mpam_srcu)
		mpam_reprogram_msc(&fake_msc1);
	cpus_read_unlock();

	KUNIT_EXPECT_EQ(test, state->map_writes, 0);
	KUNIT_EXPECT_TRUE(test, mpam_partid_mapping_failed());
}

static void test_mpam_mapping_restore_failure(struct kunit *test)
{
	struct test_mapping_update *state = setup_mapping_update(test);

	KUNIT_ASSERT_NOT_NULL(test, state);
	state->fail_restore = 3;
	cpus_read_lock();
	scoped_guard(srcu, &mpam_srcu)
		mpam_reprogram_msc(&fake_msc1);
	cpus_read_unlock();

	KUNIT_EXPECT_EQ(test, state->map_writes, 4);
	KUNIT_EXPECT_TRUE(test, mpam_partid_mapping_failed());
}

static void test_mpam_initial_root_mapping(struct kunit *test)
{
	struct test_mapping_update *state = setup_mapping_update(test);
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, state);
	state->hardware_map[0][0] = 3;
	cpus_read_lock();
	scoped_guard(srcu, &mpam_srcu)
		ret = mpam_init_msc_partid_mappings(&fake_msc1);
	cpus_read_unlock();
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, state->hardware_map[0][0], 0);
	KUNIT_EXPECT_GT(test, state->config_writes, 0);
	KUNIT_EXPECT_FALSE(test, state->published_without_config);
}

static void test_mpam_shared_msc_mode(struct kunit *test)
{
	struct mpam_vmsc *shared;
	u16 saved_max;
	bool saved_enabled;

	reset_fake_hierarchy();
	shared = kunit_kzalloc(test, sizeof(*shared), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, shared);
	fake_comp1.class = &fake_class;
	fake_comp2.class = &fake_class;
	list_add(&fake_comp1.class_list, &fake_class.components);
	list_add(&fake_comp2.class_list, &fake_class.components);
	fake_vmsc1.comp = &fake_comp1;
	fake_vmsc2.comp = &fake_comp2;
	list_add(&fake_vmsc1.comp_list, &fake_comp1.vmsc);
	list_add(&fake_vmsc2.comp_list, &fake_comp2.vmsc);
	shared->comp = &fake_comp2;
	shared->msc = &fake_msc1;
	INIT_LIST_HEAD(&shared->ris);
	INIT_LIST_HEAD(&shared->comp_list);
	list_add(&shared->comp_list, &fake_comp2.vmsc);
	fake_ris1.vmsc = &fake_vmsc1;
	fake_ris2.vmsc = shared;
	list_add(&fake_ris1.msc_list, &fake_msc1.ris);
	list_add(&fake_ris2.msc_list, &fake_msc1.ris);
	fake_msc1.nr_intpartids = 4;
	fake_msc1.nr_intpartids = 32;
	fake_msc2.nr_intpartids = 0;

	mutex_lock(&mpam_list_lock);
	spin_lock(&partid_max_lock);
	saved_max = mpam_partid_max;
	mpam_partid_max = 255;
	spin_unlock(&partid_max_lock);
	saved_enabled = partid_narrowing_enabled;
	mpam_enable_set_partid_narrowing(&fake_classes_list);
	KUNIT_EXPECT_FALSE(test, fake_comp1.uses_partid_narrowing);
	KUNIT_EXPECT_FALSE(test, fake_comp2.uses_partid_narrowing);
	KUNIT_EXPECT_FALSE(test, mpam_has_partid_narrowing());
	KUNIT_EXPECT_EQ(test, mpam_partid_max, 31);
	spin_lock(&partid_max_lock);
	mpam_partid_max = saved_max;
	spin_unlock(&partid_max_lock);
	partid_narrowing_enabled = saved_enabled;
	mutex_unlock(&mpam_list_lock);
}

static struct kunit_case mpam_devices_test_cases[] = {
	KUNIT_CASE(test_mpam_cdp_disable_restore_failure),
	KUNIT_CASE(test_mpam_cdp_enable_rollback_failure),
	KUNIT_CASE(test_mpam_config_restore_failure),
	KUNIT_CASE(test_mpam_mapping_restore_failure),
	KUNIT_CASE(test_mpam_initial_root_mapping),
	KUNIT_CASE(test_mpam_shared_msc_mode),
	KUNIT_CASE(test_mpam_reset_msc_bitmap),
	KUNIT_CASE(test_mpam_enable_merge_features),
	KUNIT_CASE(test_mpam_component_partid_narrowing),
	KUNIT_CASE(test_mpam_component_safe_partid_max),
	KUNIT_CASE(test_mpam_components_choose_partid_mode),
	KUNIT_CASE(test_mpam_logical_partid_allocator),
	KUNIT_CASE(test_mpam_partid_pair_preflight),
	KUNIT_CASE(test_mpam_partid_pair_allocation),
	KUNIT_CASE(test_mpam_default_partid_selection),
	KUNIT_CASE(test_mpam_partid_release_retry),
	KUNIT_CASE(test__props_mismatch),
	{}
};

static struct kunit_suite mpam_devices_test_suite = {
	.name = "mpam_devices_test_suite",
	.test_cases = mpam_devices_test_cases,
};

kunit_test_suites(&mpam_devices_test_suite);
