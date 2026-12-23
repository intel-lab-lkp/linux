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

	memset(&fake_ris1, 0, sizeof(fake_ris1));
	memset(&fake_ris2, 0, sizeof(fake_ris2));
	fake_ris1.ris_idx = 1;
	INIT_LIST_HEAD(&fake_ris1.msc_list);
	fake_ris2.ris_idx = 2;
	INIT_LIST_HEAD(&fake_ris2.msc_list);

	fake_msc1.pdev = &fake_pdev;
	fake_msc2.pdev = &fake_pdev;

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

struct mpam_scope_test {
	struct list_head classes;
	struct list_head mscs;
	struct mpam_class class;
	struct mpam_component components[3];
	struct mpam_config defaults[3];
	struct mpam_msc msc[2];
	struct mpam_vmsc vmsc[4];
	struct mpam_msc_ris ris[4];
};

static void mpam_scope_test_finish(void *data)
{
	struct mpam_scope_test *topology = data;
	int i;

	for (i = 0; i < ARRAY_SIZE(topology->components); i++)
		mpam_destroy_policies(&topology->components[i]);
	for (i = 0; i < ARRAY_SIZE(topology->msc); i++)
		mutex_destroy(&topology->msc[i].cfg_lock);
}

static struct mpam_scope_test *mpam_scope_test_init(struct kunit *test)
{
	struct mpam_scope_test *topology;
	int i;

	topology = kunit_kzalloc(test, sizeof(*topology), GFP_KERNEL);
	if (!topology)
		return NULL;

	INIT_LIST_HEAD(&topology->classes);
	INIT_LIST_HEAD(&topology->mscs);
	INIT_LIST_HEAD(&topology->class.components);
	list_add_tail(&topology->class.classes_list, &topology->classes);

	for (i = 0; i < ARRAY_SIZE(topology->components); i++) {
		struct mpam_component *comp = &topology->components[i];

		INIT_LIST_HEAD(&comp->vmsc);
		mpam_init_policies(comp);
		comp->class = &topology->class;
		comp->cfg = &topology->defaults[i];
		list_add_tail(&comp->class_list, &topology->class.components);
	}

	for (i = 0; i < ARRAY_SIZE(topology->msc); i++) {
		topology->msc[i].id = i;
		topology->msc[i].partid_max = 7;
		INIT_LIST_HEAD(&topology->msc[i].ris);
		mutex_init(&topology->msc[i].cfg_lock);
		list_add_tail(&topology->msc[i].all_msc_list, &topology->mscs);
	}

	if (kunit_add_action_or_reset(test, mpam_scope_test_finish, topology))
		return NULL;

	return topology;
}

static void mpam_scope_test_add_ris(struct mpam_scope_test *topology, int id,
				    int component, int msc_id, u32 nr_intpartids)
{
	struct mpam_component *comp = &topology->components[component];
	struct mpam_msc_ris *ris = &topology->ris[id];
	struct mpam_vmsc *vmsc = &topology->vmsc[id];
	struct mpam_msc *msc = &topology->msc[msc_id];

	INIT_LIST_HEAD(&vmsc->ris);
	vmsc->msc = msc;
	vmsc->comp = comp;
	list_add_tail(&vmsc->comp_list, &comp->vmsc);

	ris->vmsc = vmsc;
	ris->nr_intpartids = nr_intpartids;
	if (nr_intpartids)
		ris->idr = MPAMF_IDR_HAS_PARTID_NRW;
	list_add_tail(&ris->msc_list, &msc->ris);
	list_add_tail(&ris->vmsc_list, &vmsc->ris);
}

static void test_mpam_partid_scopes_share_msc(struct kunit *test)
{
	struct mpam_scope_test *topology = mpam_scope_test_init(test);
	struct mpam_component *components;

	KUNIT_ASSERT_NOT_NULL(test, topology);
	components = topology->components;
	mpam_scope_test_add_ris(topology, 0, 0, 0, 32);
	mpam_scope_test_add_ris(topology, 1, 1, 0, 32);

	scoped_guard(mutex, &mpam_list_lock)
		mpam_build_partid_scopes(&topology->classes, &topology->mscs);

	KUNIT_EXPECT_NOT_NULL(test, components[0].partid_scope);
	KUNIT_EXPECT_PTR_EQ(test, components[0].partid_scope,
			    components[1].partid_scope);
}

static void test_mpam_partid_scopes_independent_mscs(struct kunit *test)
{
	struct mpam_scope_test *topology = mpam_scope_test_init(test);
	struct mpam_component *components;

	KUNIT_ASSERT_NOT_NULL(test, topology);
	components = topology->components;
	mpam_scope_test_add_ris(topology, 0, 0, 0, 65536);
	mpam_scope_test_add_ris(topology, 1, 1, 1, 8);

	scoped_guard(mutex, &mpam_list_lock)
		mpam_build_partid_scopes(&topology->classes, &topology->mscs);

	KUNIT_EXPECT_PTR_EQ(test, components[0].partid_scope, &components[0]);
	KUNIT_EXPECT_PTR_EQ(test, components[1].partid_scope, &components[1]);
	KUNIT_EXPECT_EQ(test, components[0].scope_nr_intpartids, 65536);
	KUNIT_EXPECT_EQ(test, components[1].scope_nr_intpartids, 8);
}

static void test_mpam_partid_scopes_join_through_component(struct kunit *test)
{
	struct mpam_scope_test *topology = mpam_scope_test_init(test);
	struct mpam_component *components;

	KUNIT_ASSERT_NOT_NULL(test, topology);
	components = topology->components;
	mpam_scope_test_add_ris(topology, 0, 0, 0, 32);
	mpam_scope_test_add_ris(topology, 1, 1, 0, 32);
	mpam_scope_test_add_ris(topology, 2, 1, 1, 8);
	mpam_scope_test_add_ris(topology, 3, 2, 1, 8);

	scoped_guard(mutex, &mpam_list_lock)
		mpam_build_partid_scopes(&topology->classes, &topology->mscs);

	KUNIT_ASSERT_NOT_NULL(test, components[1].partid_scope);
	KUNIT_EXPECT_PTR_EQ(test, components[0].partid_scope,
			    components[1].partid_scope);
	KUNIT_EXPECT_PTR_EQ(test, components[1].partid_scope,
			    components[2].partid_scope);
	KUNIT_EXPECT_EQ(test, components[1].partid_scope->scope_nr_intpartids, 8);
}

static void test_mpam_partid_scope_excludes_direct_ris(struct kunit *test)
{
	struct mpam_scope_test *topology = mpam_scope_test_init(test);
	struct mpam_component *components;

	KUNIT_ASSERT_NOT_NULL(test, topology);
	components = topology->components;
	mpam_scope_test_add_ris(topology, 0, 0, 0, 32);
	mpam_scope_test_add_ris(topology, 1, 1, 0, 0);

	scoped_guard(mutex, &mpam_list_lock)
		mpam_build_partid_scopes(&topology->classes, &topology->mscs);

	KUNIT_EXPECT_PTR_EQ(test, components[0].partid_scope, &components[0]);
	KUNIT_EXPECT_PTR_EQ(test, components[1].partid_scope, &components[1]);
	KUNIT_EXPECT_EQ(test, components[0].scope_nr_intpartids, 32);
	KUNIT_EXPECT_EQ(test, components[1].scope_nr_intpartids, 0);
}

static void test_mpam_partid_scope_requires_narrowing(struct kunit *test)
{
	struct mpam_scope_test *topology = mpam_scope_test_init(test);
	struct mpam_component *components;

	KUNIT_ASSERT_NOT_NULL(test, topology);
	components = topology->components;
	mpam_scope_test_add_ris(topology, 0, 0, 0, 32);
	mpam_scope_test_add_ris(topology, 1, 1, 0, 32);
	mpam_scope_test_add_ris(topology, 2, 1, 1, 0);

	scoped_guard(mutex, &mpam_list_lock)
		mpam_build_partid_scopes(&topology->classes, &topology->mscs);

	KUNIT_ASSERT_NOT_NULL(test, components[0].partid_scope);
	KUNIT_EXPECT_PTR_EQ(test, components[0].partid_scope,
			    components[1].partid_scope);
	KUNIT_EXPECT_EQ(test, components[0].partid_scope->scope_nr_intpartids, 0);
}

static void test_mpam_policy_exhausts_shared_scope(struct kunit *test)
{
	struct mpam_scope_test *topology = mpam_scope_test_init(test);
	struct mpam_policy *first, *second, *replacement;
	struct mpam_component *components;

	KUNIT_ASSERT_NOT_NULL(test, topology);
	components = topology->components;
	mpam_scope_test_add_ris(topology, 0, 0, 0, 3);
	mpam_scope_test_add_ris(topology, 1, 1, 0, 3);
	scoped_guard(mutex, &mpam_list_lock)
		mpam_build_partid_scopes(&topology->classes, &topology->mscs);

	first = mpam_alloc_policy(&components[0]);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, first);
	second = mpam_alloc_policy(&components[1]);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, second);

	KUNIT_EXPECT_EQ(test, first->intpartid, 1);
	KUNIT_EXPECT_EQ(test, second->intpartid, 2);
	KUNIT_EXPECT_EQ(test, PTR_ERR(mpam_alloc_policy(&components[0])),
			-ENOSPC);

	KUNIT_ASSERT_EQ(test, mpam_free_policy(first), 0);
	replacement = mpam_alloc_policy(&components[1]);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, replacement);
	KUNIT_EXPECT_EQ(test, replacement->intpartid, 1);
}

static void test_mpam_policies_use_independent_pools(struct kunit *test)
{
	struct mpam_scope_test *topology = mpam_scope_test_init(test);
	struct mpam_policy *first, *second;
	struct mpam_component *components;

	KUNIT_ASSERT_NOT_NULL(test, topology);
	components = topology->components;
	mpam_scope_test_add_ris(topology, 0, 0, 0, 2);
	mpam_scope_test_add_ris(topology, 1, 1, 1, 2);
	scoped_guard(mutex, &mpam_list_lock)
		mpam_build_partid_scopes(&topology->classes, &topology->mscs);

	first = mpam_alloc_policy(&components[0]);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, first);
	second = mpam_alloc_policy(&components[1]);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, second);

	KUNIT_EXPECT_EQ(test, first->intpartid, 1);
	KUNIT_EXPECT_EQ(test, second->intpartid, 1);
	KUNIT_EXPECT_PTR_NE(test, first->scope, second->scope);
}

static void test_mpam_policy_reserves_default_entry(struct kunit *test)
{
	struct mpam_scope_test *topology = mpam_scope_test_init(test);

	KUNIT_ASSERT_NOT_NULL(test, topology);
	mpam_scope_test_add_ris(topology, 0, 0, 0, 1);
	scoped_guard(mutex, &mpam_list_lock)
		mpam_build_partid_scopes(&topology->classes, &topology->mscs);

	KUNIT_EXPECT_EQ(test, PTR_ERR(mpam_alloc_policy(&topology->components[0])),
			-ENOSPC);
}

struct mpam_map_test {
	struct mpam_scope_test *topology;
	struct mpam_component *fail_config_comp;
	u16 mappings[2][8];
	u32 cpbm[3][4];
	u32 replay_cpbm[2][5];
	u16 mbw_max[3][4];
	u16 fail_reqpartid;
	bool fail_write;
	bool fail_restore;
	bool restoring;
};

static int mpam_test_access_policy_map(struct mpam_msc *msc, u16 reqpartid,
				       u16 *intpartid, bool write)
{
	struct mpam_map_test *test = kunit_get_current_test()->priv;
	u16 *mapping;

	if (reqpartid >= ARRAY_SIZE(test->mappings[0]))
		return -EINVAL;
	mapping = &test->mappings[msc->id][reqpartid];

	if (!write) {
		*intpartid = *mapping;
		return 0;
	}

	if (msc->id == 1 && test->restoring && test->fail_restore)
		return -ETIMEDOUT;
	*mapping = *intpartid;
	if (msc->id == 1 && !test->restoring && test->fail_write &&
	    (!test->fail_reqpartid || reqpartid == test->fail_reqpartid)) {
		test->restoring = true;
		return -ETIMEDOUT;
	}

	return 0;
}

static int mpam_test_write_policy_config(struct mpam_component *comp,
					 u16 intpartid, struct mpam_config *cfg)
{
	struct mpam_map_test *test = kunit_get_current_test()->priv;
	unsigned int index = comp - test->topology->components;

	if (intpartid >= ARRAY_SIZE(test->cpbm[0]))
		return -EINVAL;

	test->cpbm[index][intpartid] = cfg->cpbm;
	test->mbw_max[index][intpartid] = cfg->mbw_max;
	if (comp == test->fail_config_comp) {
		test->fail_config_comp = NULL;
		return -ETIMEDOUT;
	}

	return 0;
}

static u16 mpam_test_legacy_partid_max(void)
{
	return 3;
}

static struct mpam_map_test *mpam_map_test_init(struct kunit *test, bool shared)
{
	struct mpam_scope_test *topology = mpam_scope_test_init(test);
	struct mpam_map_test *maps;

	if (!topology)
		return NULL;
	maps = kunit_kzalloc(test, sizeof(*maps), GFP_KERNEL);
	if (!maps)
		return NULL;

	maps->topology = topology;
	mpam_scope_test_add_ris(topology, 0, 0, 0, 4);
	mpam_scope_test_add_ris(topology, 1, shared ? 0 : 1, 1, 4);
	scoped_guard(mutex, &mpam_list_lock)
		mpam_build_partid_scopes(&topology->classes, &topology->mscs);

	test->priv = maps;
	kunit_activate_static_stub(test, mpam_legacy_partid_max,
				   mpam_test_legacy_partid_max);
	kunit_activate_static_stub(test, mpam_access_policy_map,
				   mpam_test_access_policy_map);
	kunit_activate_static_stub(test, mpam_write_policy_config,
				   mpam_test_write_policy_config);
	return maps;
}

static int mpam_map_test_bind(struct mpam_map_test *maps, u16 reqpartid,
			      struct mpam_policy *policy)
{
	struct mpam_scope_test *topology = maps->topology;
	struct mpam_policy_selection selection = {
		.comp = &topology->components[0],
		.policy = policy,
	};

	return mpam_change_policy_scopes(reqpartid, &selection, 1, false,
					 &topology->mscs);
}

static int mpam_map_test_configure(struct mpam_map_test *maps,
				   struct mpam_policy *policy, u32 cpbm)
{
	struct mpam_scope_test *topology = maps->topology;
	struct mpam_config cfg = { .cpbm = cpbm };

	mpam_set_feature(mpam_feat_cpor_part, &cfg);
	return mpam_configure_policy_scope(policy, policy->scope, &cfg,
					   &topology->classes);
}

static void test_mpam_bindings_share_policy_entry(struct kunit *test)
{
	struct mpam_map_test *maps = mpam_map_test_init(test, true);
	struct mpam_scope_test *topology;
	struct mpam_component *comp;
	struct mpam_policy *policy;

	KUNIT_ASSERT_NOT_NULL(test, maps);
	topology = maps->topology;
	comp = &topology->components[0];
	policy = mpam_alloc_policy(comp);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, policy);

	KUNIT_ASSERT_EQ(test, mpam_map_test_configure(maps, policy, 3), 0);
	KUNIT_ASSERT_EQ(test, mpam_map_test_bind(maps, 2, policy), 0);
	KUNIT_ASSERT_EQ(test, mpam_map_test_bind(maps, 5, policy), 0);
	KUNIT_EXPECT_EQ(test, maps->mappings[0][2], 1);
	KUNIT_EXPECT_EQ(test, maps->mappings[1][2], 1);
	KUNIT_EXPECT_EQ(test, maps->mappings[0][5], 1);
	KUNIT_EXPECT_EQ(test, maps->mappings[1][5], 1);
	KUNIT_EXPECT_EQ(test, mpam_free_policy(policy), -EBUSY);

	KUNIT_ASSERT_EQ(test, mpam_map_test_bind(maps, 2, NULL), 0);
	KUNIT_EXPECT_EQ(test, maps->mappings[0][2], 0);
	KUNIT_EXPECT_EQ(test, maps->mappings[1][5], 1);
	KUNIT_EXPECT_EQ(test, mpam_free_policy(policy), -EBUSY);
	KUNIT_ASSERT_EQ(test, mpam_map_test_bind(maps, 5, NULL), 0);
	KUNIT_EXPECT_EQ(test, mpam_free_policy(policy), 0);
}

static void test_mpam_failed_map_restores_previous_targets(struct kunit *test)
{
	struct mpam_map_test *maps = mpam_map_test_init(test, true);
	struct mpam_scope_test *topology;
	struct mpam_component *comp;
	struct mpam_policy *policy;

	KUNIT_ASSERT_NOT_NULL(test, maps);
	topology = maps->topology;
	comp = &topology->components[0];
	policy = mpam_alloc_policy(comp);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, policy);
	KUNIT_ASSERT_EQ(test, mpam_map_test_configure(maps, policy, 3), 0);
	maps->mappings[0][5] = 2;
	maps->mappings[1][5] = 3;
	maps->fail_write = true;

	KUNIT_EXPECT_EQ(test, mpam_map_test_bind(maps, 5, policy), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, maps->mappings[0][5], 2);
	KUNIT_EXPECT_EQ(test, maps->mappings[1][5], 3);
	KUNIT_EXPECT_NULL(test, xa_load(&comp->partid_scope->policy_bindings, 5));
	KUNIT_EXPECT_EQ(test, mpam_free_policy(policy), 0);
}

static void test_mpam_failed_restore_prevents_entry_reuse(struct kunit *test)
{
	struct mpam_map_test *maps = mpam_map_test_init(test, true);
	struct mpam_scope_test *topology;
	struct mpam_component *comp;
	struct mpam_policy *old, *new;

	KUNIT_ASSERT_NOT_NULL(test, maps);
	topology = maps->topology;
	comp = &topology->components[0];
	old = mpam_alloc_policy(comp);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, old);
	new = mpam_alloc_policy(comp);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, new);
	KUNIT_ASSERT_EQ(test, mpam_map_test_configure(maps, old, 3), 0);
	KUNIT_ASSERT_EQ(test, mpam_map_test_configure(maps, new, 7), 0);
	KUNIT_ASSERT_EQ(test, mpam_map_test_bind(maps, 5, old), 0);
	maps->fail_write = true;
	maps->fail_restore = true;

	KUNIT_EXPECT_EQ(test, mpam_map_test_bind(maps, 5, new), -EIO);
	KUNIT_EXPECT_EQ(test, maps->mappings[0][5], 1);
	KUNIT_EXPECT_EQ(test, maps->mappings[1][5], 2);
	KUNIT_EXPECT_PTR_EQ(test, xa_load(&comp->partid_scope->policy_bindings, 5),
			    old);
	KUNIT_EXPECT_EQ(test, mpam_free_policy(old), -EIO);
	KUNIT_EXPECT_EQ(test, mpam_free_policy(new), -EIO);
	KUNIT_EXPECT_EQ(test, PTR_ERR(mpam_alloc_policy(comp)), -EIO);
}

static void test_mpam_policy_initializes_all_scope_controls(struct kunit *test)
{
	struct mpam_map_test *maps = mpam_map_test_init(test, true);
	struct mpam_scope_test *topology;
	struct mpam_policy *policy;

	KUNIT_ASSERT_NOT_NULL(test, maps);
	topology = maps->topology;
	mpam_scope_test_add_ris(topology, 2, 1, 0, 4);
	scoped_guard(mutex, &mpam_list_lock)
		mpam_build_partid_scopes(&topology->classes, &topology->mscs);

	topology->defaults[1].cpbm = 31;
	mpam_set_feature(mpam_feat_cpor_part, &topology->defaults[1]);
	maps->mappings[0][5] = 2;

	policy = mpam_alloc_policy(&topology->components[0]);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, policy);
	KUNIT_ASSERT_EQ(test, mpam_map_test_configure(maps, policy, 3), 0);
	KUNIT_EXPECT_EQ(test, maps->cpbm[0][1], 3);
	KUNIT_EXPECT_EQ(test, maps->cpbm[1][1], 31);
	KUNIT_EXPECT_EQ(test, maps->mappings[0][5], 2);
}

static void test_mpam_failed_configuration_prevents_binding(struct kunit *test)
{
	struct mpam_map_test *maps = mpam_map_test_init(test, true);
	struct mpam_policy *policy;

	KUNIT_ASSERT_NOT_NULL(test, maps);
	policy = mpam_alloc_policy(&maps->topology->components[0]);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, policy);
	maps->fail_config_comp = &maps->topology->components[0];

	KUNIT_EXPECT_EQ(test, mpam_map_test_configure(maps, policy, 3),
			-ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, mpam_map_test_bind(maps, 5, policy), -EINVAL);
	KUNIT_EXPECT_EQ(test, maps->mappings[0][5], 0);
	KUNIT_EXPECT_EQ(test, mpam_free_policy(policy), 0);
}

static void test_mpam_failed_policy_update_restores_controls(struct kunit *test)
{
	struct mpam_map_test *maps = mpam_map_test_init(test, true);
	struct mpam_policy_config *config;
	struct mpam_policy *policy;

	KUNIT_ASSERT_NOT_NULL(test, maps);
	policy = mpam_alloc_policy(&maps->topology->components[0]);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, policy);
	KUNIT_ASSERT_EQ(test, mpam_map_test_configure(maps, policy, 3), 0);
	KUNIT_ASSERT_EQ(test, mpam_map_test_bind(maps, 5, policy), 0);
	maps->fail_config_comp = &maps->topology->components[0];

	KUNIT_EXPECT_EQ(test, mpam_map_test_configure(maps, policy, 7),
			-ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, maps->cpbm[0][1], 3);
	KUNIT_EXPECT_EQ(test, maps->mappings[0][5], 1);
	config = list_first_entry(&policy->configs, struct mpam_policy_config, list);
	KUNIT_EXPECT_EQ(test, config->cfg.cpbm, 3);
}

static void test_mpam_configure_explicit_zero(struct kunit *test)
{
	struct mpam_config new = {};
	struct mpam_config old = {};

	mpam_set_feature(mpam_feat_mbw_max, &new);
	KUNIT_EXPECT_TRUE(test, mpam_update_config(&old, &new));
	KUNIT_EXPECT_TRUE(test, mpam_has_feature(mpam_feat_mbw_max, &old));
	KUNIT_EXPECT_EQ(test, old.mbw_max, 0);
}

static void test_mpam_policy_retirement_keeps_entry_on_error(struct kunit *test)
{
	struct mpam_map_test *maps = mpam_map_test_init(test, true);
	struct mpam_scope_test *topology;
	struct mpam_component *comp;
	struct mpam_policy_selection selection;
	struct mpam_policy *policy;

	KUNIT_ASSERT_NOT_NULL(test, maps);
	topology = maps->topology;
	comp = &topology->components[0];
	selection = (struct mpam_policy_selection) { .comp = comp };
	policy = mpam_alloc_policy(comp);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, policy);
	KUNIT_ASSERT_EQ(test, mpam_map_test_configure(maps, policy, 3), 0);
	KUNIT_ASSERT_EQ(test, mpam_map_test_bind(maps, 5, policy), 0);

	maps->fail_write = true;
	KUNIT_EXPECT_EQ(test, mpam_change_policy_scopes(5, &selection, 1, true,
							&topology->mscs), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, maps->mappings[0][5], 1);
	KUNIT_EXPECT_EQ(test, maps->mappings[1][5], 1);
	KUNIT_EXPECT_EQ(test, mpam_free_policy(policy), -EBUSY);

	maps->fail_write = false;
	KUNIT_ASSERT_EQ(test, mpam_change_policy_scopes(5, &selection, 1, true,
							&topology->mscs), 0);
	KUNIT_EXPECT_EQ(test, maps->mappings[0][5], 0);
	KUNIT_EXPECT_EQ(test, maps->mappings[1][5], 0);
	KUNIT_EXPECT_NULL(test, xa_load(&comp->partid_scope->policy_bindings, 5));
	KUNIT_EXPECT_EQ(test, mpam_free_policy(policy), 0);
}

static void test_mpam_retirement_restores_legacy_mapping(struct kunit *test)
{
	struct mpam_map_test *maps = mpam_map_test_init(test, true);
	struct mpam_scope_test *topology;
	struct mpam_policy_selection selection;

	KUNIT_ASSERT_NOT_NULL(test, maps);
	topology = maps->topology;
	selection = (struct mpam_policy_selection) { .comp = &topology->components[0] };
	maps->mappings[0][3] = 3;
	maps->mappings[1][3] = 3;
	KUNIT_ASSERT_EQ(test, mpam_map_test_bind(maps, 3, NULL), 0);
	KUNIT_EXPECT_EQ(test, maps->mappings[0][3], 0);
	KUNIT_EXPECT_EQ(test, maps->mappings[1][3], 0);

	KUNIT_ASSERT_EQ(test, mpam_change_policy_scopes(3, &selection, 1, true,
							&topology->mscs), 0);
	KUNIT_EXPECT_EQ(test, maps->mappings[0][3], 3);
	KUNIT_EXPECT_EQ(test, maps->mappings[1][3], 3);
	KUNIT_EXPECT_NULL(test, xa_load(&selection.comp->partid_scope->policy_bindings, 3));
}

static int mpam_test_replay_ris_policy(struct mpam_msc_ris *ris, u16 intpartid,
				       struct mpam_config *cfg)
{
	struct mpam_map_test *maps = kunit_get_current_test()->priv;

	if (intpartid >= ARRAY_SIZE(maps->replay_cpbm[0]))
		return -EINVAL;

	maps->replay_cpbm[ris->vmsc->msc->id][intpartid] = cfg->cpbm;
	return 0;
}

static int mpam_test_replay(struct mpam_map_test *maps)
{
	struct mpam_msc_ris *ris = &maps->topology->ris[0];
	struct mpam_component *scope = ris->vmsc->comp->partid_scope;
	struct mpam_msc *msc = ris->vmsc->msc;
	int ret;

	guard(mutex)(&mpam_policy_lock);
	scoped_guard(mutex, &msc->cfg_lock)
		ret = mpam_replay_policy_controls(ris);
	if (ret)
		return ret;

	return mpam_replay_policy_bindings(msc, scope, msc->partid_max);
}

static void test_mpam_replay_initializes_empty_policy_scope(struct kunit *test)
{
	struct mpam_map_test *maps = mpam_map_test_init(test, true);
	struct mpam_scope_test *topology;
	struct mpam_config *legacy;

	KUNIT_ASSERT_NOT_NULL(test, maps);
	topology = maps->topology;
	legacy = kunit_kcalloc(test, 4, sizeof(*legacy), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, legacy);
	topology->components[0].cfg = legacy;
	legacy[3].cpbm = 7;
	mpam_set_feature(mpam_feat_cpor_part, &legacy[3]);
	topology->ris[0].nr_intpartids = 5;
	topology->msc[0].partid_max = 7;
	maps->replay_cpbm[0][4] = 9;
	maps->mappings[0][7] = 3;
	kunit_activate_static_stub(test, mpam_write_ris_policy,
				   mpam_test_replay_ris_policy);

	KUNIT_ASSERT_EQ(test, mpam_test_replay(maps), 0);
	KUNIT_EXPECT_EQ(test, maps->replay_cpbm[0][3], 7);
	KUNIT_EXPECT_EQ(test, maps->replay_cpbm[0][4], 0);
	KUNIT_EXPECT_EQ(test, maps->mappings[0][3], 3);
	KUNIT_EXPECT_EQ(test, maps->mappings[0][7], 0);
}

static void test_mpam_replay_preserves_default_and_named_groups(struct kunit *test)
{
	struct mpam_map_test *maps = mpam_map_test_init(test, true);
	struct mpam_config *legacy;
	struct mpam_scope_test *topology;
	struct mpam_component *comp;
	struct mpam_policy *policy;

	KUNIT_ASSERT_NOT_NULL(test, maps);
	topology = maps->topology;
	comp = &topology->components[0];
	legacy = kunit_kcalloc(test, 4, sizeof(*legacy), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, legacy);
	comp->cfg = legacy;
	legacy[0].cpbm = 15;
	mpam_set_feature(mpam_feat_cpor_part, &legacy[0]);
	legacy[3].cpbm = 7;
	mpam_set_feature(mpam_feat_cpor_part, &legacy[3]);

	policy = mpam_alloc_policy(comp);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, policy);
	KUNIT_ASSERT_EQ(test, mpam_map_test_configure(maps, policy, 3), 0);
	KUNIT_ASSERT_EQ(test, mpam_map_test_bind(maps, 2, NULL), 0);
	KUNIT_ASSERT_EQ(test, mpam_map_test_bind(maps, 5, policy), 0);

	topology->ris[0].nr_intpartids = 5;
	topology->msc[0].partid_max = 7;
	maps->replay_cpbm[0][4] = 9;
	maps->mappings[0][2] = 2;
	maps->mappings[0][3] = 0;
	maps->mappings[0][5] = 3;
	maps->mappings[0][7] = 2;
	kunit_activate_static_stub(test, mpam_write_ris_policy,
				   mpam_test_replay_ris_policy);

	KUNIT_ASSERT_EQ(test, mpam_test_replay(maps), 0);
	KUNIT_EXPECT_EQ(test, maps->replay_cpbm[0][0], 15);
	KUNIT_EXPECT_EQ(test, maps->replay_cpbm[0][1], 3);
	KUNIT_EXPECT_EQ(test, maps->replay_cpbm[0][3], 7);
	KUNIT_EXPECT_EQ(test, maps->replay_cpbm[0][4], 0);
	KUNIT_EXPECT_EQ(test, maps->replay_cpbm[1][1], 0);
	KUNIT_EXPECT_EQ(test, maps->mappings[0][2], 0);
	KUNIT_EXPECT_EQ(test, maps->mappings[0][3], 3);
	KUNIT_EXPECT_EQ(test, maps->mappings[0][5], 1);
	KUNIT_EXPECT_EQ(test, maps->mappings[0][7], 0);
}

static void test_mpam_batch_bind_rolls_back_other_scopes(struct kunit *test)
{
	struct mpam_map_test *maps = mpam_map_test_init(test, false);
	struct mpam_policy_selection selection[2];
	struct mpam_scope_test *topology;
	struct mpam_policy *first, *second;

	KUNIT_ASSERT_NOT_NULL(test, maps);
	topology = maps->topology;
	first = mpam_alloc_policy(&topology->components[0]);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, first);
	second = mpam_alloc_policy(&topology->components[1]);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, second);
	KUNIT_ASSERT_EQ(test, mpam_map_test_configure(maps, first, 3), 0);
	KUNIT_ASSERT_EQ(test, mpam_map_test_configure(maps, second, 7), 0);
	selection[0] = (struct mpam_policy_selection) { .comp = first->scope,
							.policy = first };
	selection[1] = (struct mpam_policy_selection) { .comp = second->scope,
							.policy = second };
	maps->mappings[0][5] = 2;
	maps->mappings[1][5] = 3;
	maps->fail_write = true;

	KUNIT_EXPECT_EQ(test, mpam_change_policy_scopes(5, selection,
							ARRAY_SIZE(selection),
							false, &topology->mscs),
			-ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, maps->mappings[0][5], 2);
	KUNIT_EXPECT_EQ(test, maps->mappings[1][5], 3);
	KUNIT_EXPECT_NULL(test, xa_load(&first->scope->policy_bindings, 5));
	KUNIT_EXPECT_NULL(test, xa_load(&second->scope->policy_bindings, 5));
	KUNIT_EXPECT_EQ(test, mpam_free_policy(first), 0);
	KUNIT_EXPECT_EQ(test, mpam_free_policy(second), 0);
}

static void test_mpam_batch_rejects_conflicting_scope_targets(struct kunit *test)
{
	struct mpam_map_test *maps = mpam_map_test_init(test, true);
	struct mpam_policy_selection selection[2];
	struct mpam_scope_test *topology;
	struct mpam_policy *policy;

	KUNIT_ASSERT_NOT_NULL(test, maps);
	topology = maps->topology;
	policy = mpam_alloc_policy(&topology->components[0]);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, policy);
	KUNIT_ASSERT_EQ(test, mpam_map_test_configure(maps, policy, 3), 0);
	selection[0] = (struct mpam_policy_selection) { .comp = policy->scope,
							.policy = policy };
	selection[1] = (struct mpam_policy_selection) { .comp = policy->scope };

	KUNIT_EXPECT_EQ(test, mpam_change_policy_scopes(5, selection,
							ARRAY_SIZE(selection),
							false, &topology->mscs),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, maps->mappings[0][5], 0);
	KUNIT_EXPECT_EQ(test, maps->mappings[1][5], 0);
	KUNIT_EXPECT_EQ(test, mpam_free_policy(policy), 0);
}

static void test_mpam_policy_partid_limit_accepts_direct_index_ris(struct kunit *test)
{
	struct mpam_scope_test *topology = mpam_scope_test_init(test);
	u16 limit;

	KUNIT_ASSERT_NOT_NULL(test, topology);
	mpam_scope_test_add_ris(topology, 0, 0, 0, 8);
	mpam_scope_test_add_ris(topology, 1, 1, 1, 0);
	topology->msc[0].partid_max = 255;
	topology->msc[1].partid_max = 63;
	scoped_guard(mutex, &mpam_list_lock) {
		mpam_build_partid_scopes(&topology->classes, &topology->mscs);
		limit = mpam_limit_policy_partids(&topology->mscs, 7);
	}

	KUNIT_EXPECT_EQ(test, limit, 63);
}

static void test_mpam_policy_partid_limit_respects_identity_narrowing(struct kunit *test)
{
	struct mpam_scope_test *topology = mpam_scope_test_init(test);
	u16 limit;

	KUNIT_ASSERT_NOT_NULL(test, topology);
	mpam_scope_test_add_ris(topology, 0, 0, 0, 8);
	mpam_scope_test_add_ris(topology, 1, 1, 1, 16);
	mpam_scope_test_add_ris(topology, 2, 1, 0, 0);
	topology->msc[0].partid_max = 255;
	topology->msc[1].partid_max = 255;
	scoped_guard(mutex, &mpam_list_lock) {
		mpam_build_partid_scopes(&topology->classes, &topology->mscs);
		limit = mpam_limit_policy_partids(&topology->mscs, 7);
	}

	KUNIT_EXPECT_EQ(test, limit, 15);
}

static void test_mpam_unknown_narrowing_preserves_legacy_bound(struct kunit *test)
{
	struct mpam_scope_test *topology = mpam_scope_test_init(test);
	u16 limit;

	KUNIT_ASSERT_NOT_NULL(test, topology);
	mpam_scope_test_add_ris(topology, 0, 0, 0, 8);
	mpam_scope_test_add_ris(topology, 1, 1, 1, 0);
	topology->ris[1].idr |= MPAMF_IDR_HAS_PARTID_NRW;
	topology->msc[0].partid_max = 255;
	topology->msc[1].partid_max = 255;
	scoped_guard(mutex, &mpam_list_lock) {
		mpam_build_partid_scopes(&topology->classes, &topology->mscs);
		limit = mpam_limit_policy_partids(&topology->mscs, 7);
	}

	KUNIT_EXPECT_EQ(test, limit, 7);
}

static void test_mpam_batch_bind_restores_other_requests(struct kunit *test)
{
	struct mpam_map_test *maps = mpam_map_test_init(test, true);
	struct mpam_policy_selection selection;
	struct mpam_policy_binding bindings[2];
	struct mpam_component *comp;
	struct mpam_policy *old, *next;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, maps);
	comp = &maps->topology->components[0];
	old = mpam_alloc_policy(comp);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, old);
	next = mpam_alloc_policy(comp);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, next);
	KUNIT_ASSERT_EQ(test, mpam_map_test_configure(maps, old, 3), 0);
	KUNIT_ASSERT_EQ(test, mpam_map_test_configure(maps, next, 7), 0);
	KUNIT_ASSERT_EQ(test, mpam_map_test_bind(maps, 5, old), 0);
	KUNIT_ASSERT_EQ(test, mpam_map_test_bind(maps, 6, old), 0);

	selection = (struct mpam_policy_selection) { .comp = comp, .policy = next };
	bindings[0] = (struct mpam_policy_binding) {
		.reqpartid = 5, .selection = &selection, .count = 1,
	};
	bindings[1] = bindings[0];
	bindings[1].reqpartid = 6;
	maps->fail_write = true;
	maps->fail_reqpartid = 6;

	ret = mpam_change_policy_sets(bindings, ARRAY_SIZE(bindings), &maps->topology->mscs);
	KUNIT_EXPECT_EQ(test, ret, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, maps->mappings[0][5], old->intpartid);
	KUNIT_EXPECT_EQ(test, maps->mappings[1][5], old->intpartid);
	KUNIT_EXPECT_EQ(test, maps->mappings[0][6], old->intpartid);
	KUNIT_EXPECT_EQ(test, maps->mappings[1][6], old->intpartid);
	KUNIT_EXPECT_EQ(test, old->nr_bindings, 2);
	KUNIT_EXPECT_EQ(test, next->nr_bindings, 0);
}

static void test_mpam_compose_controls_in_shared_entry(struct kunit *test)
{
	struct mpam_map_test *maps = mpam_map_test_init(test, true);
	struct mpam_policy_control controls[2] = {};
	struct mpam_policy *first, *same, *different;
	struct mpam_scope_test *topology;
	struct mpam_component *policy_scope;
	unsigned int count = ARRAY_SIZE(controls);

	KUNIT_ASSERT_NOT_NULL(test, maps);
	topology = maps->topology;
	mpam_scope_test_add_ris(topology, 2, 1, 0, 4);
	scoped_guard(mutex, &mpam_list_lock)
		mpam_build_partid_scopes(&topology->classes, &topology->mscs);

	policy_scope = topology->components[0].partid_scope;
	controls[0].comp = &topology->components[0];
	controls[0].cfg.cpbm = 3;
	mpam_set_feature(mpam_feat_cpor_part, &controls[0].cfg);
	controls[1].comp = &topology->components[1];
	controls[1].cfg.mbw_max = 60;
	mpam_set_feature(mpam_feat_mbw_max, &controls[1].cfg);

	scoped_guard(mutex, &mpam_policy_lock) {
		first = mpam_get_shared_policy_locked(policy_scope, controls, count,
						      &topology->classes);
		same = mpam_get_shared_policy_locked(policy_scope, controls, count,
						     &topology->classes);
		controls[1].cfg.mbw_max = 30;
		different = mpam_get_shared_policy_locked(policy_scope, controls, count,
							  &topology->classes);
	}

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, first);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, different);
	KUNIT_EXPECT_PTR_EQ(test, first, same);
	KUNIT_EXPECT_NE(test, first->intpartid, different->intpartid);
	KUNIT_EXPECT_EQ(test, maps->cpbm[0][first->intpartid], 3);
	KUNIT_EXPECT_EQ(test, maps->mbw_max[1][first->intpartid], 60);
	KUNIT_EXPECT_EQ(test, maps->cpbm[0][different->intpartid], 3);
	KUNIT_EXPECT_EQ(test, maps->mbw_max[1][different->intpartid], 30);
}

static struct kunit_case mpam_devices_test_cases[] = {
	KUNIT_CASE(test_mpam_reset_msc_bitmap),
	KUNIT_CASE(test_mpam_enable_merge_features),
	KUNIT_CASE(test__props_mismatch),
	KUNIT_CASE(test_mpam_partid_scopes_share_msc),
	KUNIT_CASE(test_mpam_partid_scopes_independent_mscs),
	KUNIT_CASE(test_mpam_partid_scopes_join_through_component),
	KUNIT_CASE(test_mpam_partid_scope_excludes_direct_ris),
	KUNIT_CASE(test_mpam_partid_scope_requires_narrowing),
	KUNIT_CASE(test_mpam_policy_exhausts_shared_scope),
	KUNIT_CASE(test_mpam_policies_use_independent_pools),
	KUNIT_CASE(test_mpam_policy_reserves_default_entry),
	KUNIT_CASE(test_mpam_bindings_share_policy_entry),
	KUNIT_CASE(test_mpam_failed_map_restores_previous_targets),
	KUNIT_CASE(test_mpam_failed_restore_prevents_entry_reuse),
	KUNIT_CASE(test_mpam_policy_initializes_all_scope_controls),
	KUNIT_CASE(test_mpam_failed_configuration_prevents_binding),
	KUNIT_CASE(test_mpam_failed_policy_update_restores_controls),
	KUNIT_CASE(test_mpam_configure_explicit_zero),
	KUNIT_CASE(test_mpam_policy_retirement_keeps_entry_on_error),
	KUNIT_CASE(test_mpam_retirement_restores_legacy_mapping),
	KUNIT_CASE(test_mpam_replay_initializes_empty_policy_scope),
	KUNIT_CASE(test_mpam_replay_preserves_default_and_named_groups),
	KUNIT_CASE(test_mpam_batch_bind_rolls_back_other_scopes),
	KUNIT_CASE(test_mpam_batch_bind_restores_other_requests),
	KUNIT_CASE(test_mpam_compose_controls_in_shared_entry),
	KUNIT_CASE(test_mpam_batch_rejects_conflicting_scope_targets),
	KUNIT_CASE(test_mpam_policy_partid_limit_accepts_direct_index_ris),
	KUNIT_CASE(test_mpam_policy_partid_limit_respects_identity_narrowing),
	KUNIT_CASE(test_mpam_unknown_narrowing_preserves_legacy_bound),
	{}
};

static struct kunit_suite mpam_devices_test_suite = {
	.name = "mpam_devices_test_suite",
	.test_cases = mpam_devices_test_cases,
};

kunit_test_suites(&mpam_devices_test_suite);
