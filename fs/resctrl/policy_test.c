// SPDX-License-Identifier: GPL-2.0-only
/*
 * This file is included into policy.c so it can exercise the generic policy
 * model directly without adding test-only interfaces to the production code.
 */

#include <linux/cpu.h>
#include <kunit/test.h>

struct policy_test_fixture {
	struct rdt_resource res;
	struct rdt_ctrl_domain dom[2];
	struct resctrl_schema schema;
	struct rdt_resource mb_res;
	struct rdt_ctrl_domain mb_dom;
	struct resctrl_schema mb_schema;
	struct rdtgroup group[2];
	struct resctrl_policy policy;
	struct resctrl_group_policy state[2];
	struct resctrl_policy *selected[2][2];
	bool l3_schema_added;
	bool mb_schema_added;
	bool state_added[2];
};

static bool mock_supports = true;
static u32 mock_num_closid = 8;
static int mock_init_ret;
static int mock_apply_ret;
static int mock_retire_ret;
static int mock_get_ret;
static u32 mock_get_value;
static unsigned int mock_init_calls;
static unsigned int mock_apply_calls;
static unsigned int mock_retire_calls;
static u32 mock_init_closid;
static u32 mock_retire_closid;
static bool mock_init_private;
static bool mock_retire_private;
static unsigned int mock_update_count;
static u32 mock_update_closids[2];
static struct resctrl_policy_control mock_seen[8];
static unsigned int mock_seen_count;

static bool mock_supports_domain(struct rdt_resource *r, struct rdt_ctrl_domain *d)
{
	return mock_supports;
}

static u32 mock_num_closid_fn(void)
{
	return mock_num_closid;
}

static int mock_init(u32 closid, bool private)
{
	mock_init_calls++;
	mock_init_closid = closid;
	mock_init_private = private;
	return mock_init_ret;
}

static int mock_apply(const struct resctrl_policy_update *updates, unsigned int count)
{
	unsigned int i, j;

	mock_apply_calls++;
	mock_update_count = count;
	mock_seen_count = 0;
	for (i = 0; i < count && i < ARRAY_SIZE(mock_update_closids); i++) {
		mock_update_closids[i] = updates[i].closid;
		for (j = 0; j < updates[i].num_controls &&
		     mock_seen_count < ARRAY_SIZE(mock_seen); j++)
			mock_seen[mock_seen_count++] = updates[i].controls[j];
	}
	return mock_apply_ret;
}

static int mock_retire(u32 closid, bool private)
{
	mock_retire_calls++;
	mock_retire_closid = closid;
	mock_retire_private = private;
	return mock_retire_ret;
}

static int mock_get_config(struct rdt_resource *r, struct rdt_ctrl_domain *d,
			   u32 closid, enum resctrl_conf_type type, u32 *value)
{
	if (mock_get_ret)
		return mock_get_ret;
	*value = mock_get_value;
	return 0;
}

static const struct resctrl_policy_ops mock_ops = {
	.supports_domain	= mock_supports_domain,
	.num_closid		= mock_num_closid_fn,
	.init			= mock_init,
	.apply			= mock_apply,
	.retire			= mock_retire,
	.get_config		= mock_get_config,
};

static void mock_reset(void)
{
	mock_supports = true;
	mock_num_closid = 8;
	mock_init_ret = 0;
	mock_apply_ret = 0;
	mock_retire_ret = 0;
	mock_get_ret = 0;
	mock_get_value = 0;
	mock_init_calls = 0;
	mock_apply_calls = 0;
	mock_retire_calls = 0;
	mock_init_closid = 0;
	mock_retire_closid = 0;
	mock_init_private = false;
	mock_retire_private = false;
	mock_update_count = 0;
	mock_seen_count = 0;
	memset(mock_update_closids, 0, sizeof(mock_update_closids));
	memset(mock_seen, 0, sizeof(mock_seen));
}

static void policy_test_lock(void)
{
	cpus_read_lock();
	mutex_lock(&rdtgroup_mutex);
}

static void policy_test_unlock(void)
{
	mutex_unlock(&rdtgroup_mutex);
	cpus_read_unlock();
}

static void policy_test_cleanup(void *ctx)
{
	struct policy_test_fixture *fx = ctx;
	int i;

	policy_test_lock();
	if (!policy_ops)
		policy_ops = &mock_ops;
	for (i = 0; i < 2; i++)
		if (fx->group[i].policy)
			resctrl_policy_retire_group(&fx->group[i]);
	for (i = 0; i < 2; i++) {
		if (fx->state_added[i])
			list_del_init(&fx->state[i].list);
		list_del_init(&fx->dom[i].hdr.list);
	}
	if (fx->l3_schema_added)
		list_del_init(&fx->schema.list);
	if (fx->mb_schema_added)
		list_del_init(&fx->mb_schema.list);
	list_del_init(&fx->mb_dom.hdr.list);

	INIT_LIST_HEAD(&resctrl_policies);
	INIT_LIST_HEAD(&resctrl_policy_groups);
	policy_ops = NULL;
	policy_cleanup_failed = false;
	policies_dir = NULL;
	policy_groups_dir = NULL;
	kfree(fx->policy.controls);
	fx->policy.controls = NULL;
	policy_test_unlock();
}

static struct policy_test_fixture *policy_fixture_init(struct kunit *test)
{
	struct policy_test_fixture *fx;
	int i;

	fx = kunit_kzalloc(test, sizeof(*fx), GFP_KERNEL);
	if (!fx)
		return NULL;

	mock_reset();
	policy_test_lock();
	if (resctrl_mounted || rdtgroup_default.kn || policy_cleanup_failed) {
		policy_test_unlock();
		kunit_skip(test, "resctrl is mounted or quarantined");
	}
	rdt_last_cmd_init();
	INIT_LIST_HEAD(&resctrl_policies);
	INIT_LIST_HEAD(&resctrl_policy_groups);
	policy_ops = &mock_ops;
	policy_cleanup_failed = false;
	policies_dir = NULL;
	policy_groups_dir = NULL;

	INIT_LIST_HEAD(&fx->res.ctrl_domains);
	fx->res.rid = RDT_RESOURCE_L3;
	fx->res.name = "L3";
	fx->res.alloc_capable = true;
	fx->res.schema_fmt = RESCTRL_SCHEMA_BITMAP;
	fx->res.cache.cbm_len = 8;
	fx->res.cache.min_cbm_bits = 1;
	fx->res.cache.arch_has_sparse_bitmasks = true;
	fx->res.policy_ops = &mock_ops;
	for (i = 0; i < 2; i++) {
		fx->dom[i].hdr.id = i;
		fx->dom[i].hdr.type = RESCTRL_CTRL_DOMAIN;
		fx->dom[i].hdr.rid = RDT_RESOURCE_L3;
		INIT_LIST_HEAD(&fx->dom[i].hdr.list);
		list_add_tail(&fx->dom[i].hdr.list, &fx->res.ctrl_domains);
	}
	strscpy(fx->schema.name, "L3", sizeof(fx->schema.name));
	fx->schema.fmt_str = "%d=%x";
	fx->schema.conf_type = CDP_NONE;
	fx->schema.res = &fx->res;
	fx->schema.num_closid = 8;
	INIT_LIST_HEAD(&fx->schema.list);
	list_add_tail(&fx->schema.list, &resctrl_schema_all);
	fx->l3_schema_added = true;

	INIT_LIST_HEAD(&fx->mb_res.ctrl_domains);
	fx->mb_res.rid = RDT_RESOURCE_MBA;
	fx->mb_res.name = "MB";
	fx->mb_res.alloc_capable = true;
	fx->mb_res.schema_fmt = RESCTRL_SCHEMA_RANGE;
	fx->mb_res.membw.min_bw = 0;
	fx->mb_res.membw.max_bw = 100;
	fx->mb_res.membw.bw_gran = 1;
	fx->mb_res.policy_ops = &mock_ops;
	fx->mb_dom.hdr.id = 0;
	fx->mb_dom.hdr.type = RESCTRL_CTRL_DOMAIN;
	fx->mb_dom.hdr.rid = RDT_RESOURCE_MBA;
	INIT_LIST_HEAD(&fx->mb_dom.hdr.list);
	list_add_tail(&fx->mb_dom.hdr.list, &fx->mb_res.ctrl_domains);
	strscpy(fx->mb_schema.name, "MB", sizeof(fx->mb_schema.name));
	fx->mb_schema.fmt_str = "%d=%u";
	fx->mb_schema.conf_type = CDP_NONE;
	fx->mb_schema.res = &fx->mb_res;
	fx->mb_schema.num_closid = 8;
	INIT_LIST_HEAD(&fx->mb_schema.list);
	list_add_tail(&fx->mb_schema.list, &resctrl_schema_all);
	fx->mb_schema_added = true;

	for (i = 0; i < 2; i++) {
		fx->group[i].closid = 3 + i;
		fx->state[i].group = &fx->group[i];
		INIT_LIST_HEAD(&fx->state[i].list);
	}
	INIT_LIST_HEAD(&fx->policy.list);
	policy_test_unlock();

	if (kunit_add_action_or_reset(test, policy_test_cleanup, fx))
		return NULL;
	return fx;
}

static void fixture_add_group(struct policy_test_fixture *fx, int idx,
			      struct resctrl_policy *policy)
{
	fx->selected[idx][0] = policy;
	fx->state[idx].selected = fx->selected[idx];
	fx->state[idx].num_selected = 1;
	fx->state[idx].managed = true;
	policy_test_lock();
	list_add_tail(&fx->state[idx].list, &resctrl_policy_groups);
	fx->state_added[idx] = true;
	policy_test_unlock();
}

static struct resctrl_policy_control *
find_control(struct resctrl_policy_control *controls, unsigned int count,
	     struct rdt_resource *res, u32 domain)
{
	unsigned int i;

	for (i = 0; i < count; i++)
		if (controls[i].res == res && controls[i].domain_id == domain)
			return &controls[i];
	return NULL;
}

static void test_parse_line_valid(struct kunit *test)
{
	struct policy_test_fixture *fx = policy_fixture_init(test);
	struct resctrl_policy_control *controls = NULL;
	unsigned int count = 0;
	char buf[] = " L3 :0= 3 ;";
	char *line = buf;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, fx);
	policy_test_lock();
	ret = resctrl_policy_parse_line(line, &controls, &count);
	policy_test_unlock();

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, count, 1U);
	KUNIT_ASSERT_NOT_NULL(test, controls);
	KUNIT_EXPECT_PTR_EQ(test, controls[0].res, &fx->res);
	KUNIT_EXPECT_EQ(test, controls[0].domain_id, 0U);
	KUNIT_EXPECT_EQ(test, controls[0].value, 3U);
	kfree(controls);
}

KUNIT_DEFINE_ACTION_WRAPPER(policy_test_kfree, kfree, const void *);

static void test_parse_line_multiple_domains(struct kunit *test)
{
	struct policy_test_fixture *fx = policy_fixture_init(test);
	struct resctrl_policy_control *controls = NULL;
	struct resctrl_policy_control *found;
	unsigned int count = 0;
	char buf[] = "L3:0=1;1=2";
	char *line = buf;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, fx);
	policy_test_lock();
	ret = resctrl_policy_parse_line(line, &controls, &count);
	policy_test_unlock();

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, policy_test_kfree,
							controls), 0);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_EQ(test, count, 2U);
	found = find_control(controls, count, &fx->res, 0);
	KUNIT_ASSERT_NOT_NULL(test, found);
	KUNIT_EXPECT_EQ(test, found->value, 1U);
	found = find_control(controls, count, &fx->res, 1);
	KUNIT_ASSERT_NOT_NULL(test, found);
	KUNIT_EXPECT_EQ(test, found->value, 2U);
}

static void test_parse_line_bandwidth(struct kunit *test)
{
	struct policy_test_fixture *fx = policy_fixture_init(test);
	struct resctrl_policy_control *controls = NULL;
	unsigned int count = 0;
	char valid[] = "MB:0=50";
	char invalid[] = "MB:0=101";
	char *line;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, fx);
	line = valid;
	policy_test_lock();
	ret = resctrl_policy_parse_line(line, &controls, &count);
	policy_test_unlock();
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, count, 1U);
	KUNIT_ASSERT_NOT_NULL(test, controls);
	KUNIT_EXPECT_PTR_EQ(test, controls[0].res, &fx->mb_res);
	KUNIT_EXPECT_EQ(test, controls[0].value, 50U);
	kfree(controls);

	controls = NULL;
	count = 0;
	line = invalid;
	policy_test_lock();
	ret = resctrl_policy_parse_line(line, &controls, &count);
	policy_test_unlock();
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);
	kfree(controls);
}

static void test_parse_line_invalid_resource(struct kunit *test)
{
	struct policy_test_fixture *fx = policy_fixture_init(test);
	struct resctrl_policy_control *controls = NULL;
	unsigned int count = 0;
	char unknown[] = "L2:0=1";
	char missing_colon[] = "L3";
	char empty[] = "";
	char *line;

	KUNIT_ASSERT_NOT_NULL(test, fx);
	line = unknown;
	policy_test_lock();
	KUNIT_EXPECT_EQ(test, resctrl_policy_parse_line(line, &controls, &count), -EINVAL);
	policy_test_unlock();
	line = missing_colon;
	policy_test_lock();
	KUNIT_EXPECT_EQ(test, resctrl_policy_parse_line(line, &controls, &count), -EINVAL);
	policy_test_unlock();
	line = empty;
	policy_test_lock();
	KUNIT_EXPECT_EQ(test, resctrl_policy_parse_line(line, &controls, &count), -EINVAL);
	policy_test_unlock();
	kfree(controls);
}

static void test_parse_line_invalid_domain(struct kunit *test)
{
	struct policy_test_fixture *fx = policy_fixture_init(test);
	struct resctrl_policy_control *controls = NULL;
	unsigned int count = 0;
	char missing_domain[] = "L3:2=1";
	char empty_mask[] = "L3:0=0";
	char wide_mask[] = "L3:0=100";
	char unsupported[] = "L3:0=1";
	char *line;

	KUNIT_ASSERT_NOT_NULL(test, fx);
	line = missing_domain;
	policy_test_lock();
	KUNIT_EXPECT_EQ(test, resctrl_policy_parse_line(line, &controls, &count), -ENOENT);
	policy_test_unlock();
	line = empty_mask;
	policy_test_lock();
	KUNIT_EXPECT_EQ(test, resctrl_policy_parse_line(line, &controls, &count), -EINVAL);
	policy_test_unlock();
	line = wide_mask;
	policy_test_lock();
	KUNIT_EXPECT_EQ(test, resctrl_policy_parse_line(line, &controls, &count), -EINVAL);
	policy_test_unlock();

	mock_supports = false;
	line = unsupported;
	policy_test_lock();
	KUNIT_EXPECT_EQ(test, resctrl_policy_parse_line(line, &controls, &count), -EOPNOTSUPP);
	policy_test_unlock();
	mock_supports = true;
	kfree(controls);
}

static void test_parse_line_duplicate_domain(struct kunit *test)
{
	struct policy_test_fixture *fx = policy_fixture_init(test);
	struct resctrl_policy_control *controls = NULL;
	unsigned int count = 0;
	char buf[] = "L3:0=1;0=2";
	char *line = buf;

	KUNIT_ASSERT_NOT_NULL(test, fx);
	policy_test_lock();
	KUNIT_EXPECT_EQ(test, resctrl_policy_parse_line(line, &controls, &count), -EINVAL);
	policy_test_unlock();
	kfree(controls);
}

static void test_merge_controls(struct kunit *test)
{
	struct policy_test_fixture *fx = policy_fixture_init(test);
	struct resctrl_policy_control old_controls[2];
	struct resctrl_policy policy = { 0 };
	struct resctrl_policy_control *controls;
	struct resctrl_policy_control *found;
	unsigned int count;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, fx);
	old_controls[0].res = &fx->res;
	old_controls[0].domain_id = 0;
	old_controls[0].value = 1;
	old_controls[1].res = &fx->res;
	old_controls[1].domain_id = 1;
	old_controls[1].value = 2;
	policy.controls = old_controls;
	policy.num_controls = 2;

	controls = kmalloc_array(1, sizeof(*controls), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, controls);
	controls[0].res = &fx->res;
	controls[0].domain_id = 0;
	controls[0].value = 3;
	count = 1;
	ret = resctrl_policy_merge_controls(&policy, &controls, &count);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, policy_test_kfree,
							controls), 0);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_EQ(test, count, 2U);
	found = find_control(controls, count, &fx->res, 0);
	KUNIT_ASSERT_NOT_NULL(test, found);
	KUNIT_EXPECT_EQ(test, found->value, 3U);
	found = find_control(controls, count, &fx->res, 1);
	KUNIT_ASSERT_NOT_NULL(test, found);
	KUNIT_EXPECT_EQ(test, found->value, 2U);

	controls = kmalloc_array(2, sizeof(*controls), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, controls);
	controls[0].res = &fx->res;
	controls[0].domain_id = 0;
	controls[0].value = 7;
	controls[1].res = &fx->res;
	controls[1].domain_id = 1;
	controls[1].value = 8;
	count = 2;
	ret = resctrl_policy_merge_controls(&policy, &controls, &count);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, policy_test_kfree,
							controls), 0);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_EQ(test, count, 2U);
	found = find_control(controls, count, &fx->res, 0);
	KUNIT_ASSERT_NOT_NULL(test, found);
	KUNIT_EXPECT_EQ(test, found->value, 7U);
	found = find_control(controls, count, &fx->res, 1);
	KUNIT_ASSERT_NOT_NULL(test, found);
	KUNIT_EXPECT_EQ(test, found->value, 8U);
}

static void test_compose_disjoint(struct kunit *test)
{
	struct policy_test_fixture *fx = policy_fixture_init(test);
	struct resctrl_policy_control cache_control;
	struct resctrl_policy_control bw_control;
	struct resctrl_policy cache = { 0 };
	struct resctrl_policy bw = { 0 };
	struct resctrl_policy *selected[2] = { &cache, &bw };
	struct resctrl_policy_update update = { 0 };
	struct resctrl_policy_control *found;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, fx);
	cache_control.res = &fx->res;
	cache_control.domain_id = 0;
	cache_control.value = 1;
	bw_control.res = &fx->mb_res;
	bw_control.domain_id = 0;
	bw_control.value = 2;
	cache.controls = &cache_control;
	cache.num_controls = 1;
	bw.controls = &bw_control;
	bw.num_controls = 1;

	policy_test_lock();
	ret = resctrl_policy_compose(selected, 2, NULL, NULL, 0, &update);
	policy_test_unlock();
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, policy_test_kfree,
							(void *)update.controls), 0);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_EQ(test, update.num_controls, 2U);
	found = find_control((struct resctrl_policy_control *)update.controls,
			     update.num_controls, &fx->res, 0);
	KUNIT_ASSERT_NOT_NULL(test, found);
	KUNIT_EXPECT_EQ(test, found->value, 1U);
	found = find_control((struct resctrl_policy_control *)update.controls,
			     update.num_controls, &fx->mb_res, 0);
	KUNIT_ASSERT_NOT_NULL(test, found);
	KUNIT_EXPECT_EQ(test, found->value, 2U);
}

static void test_compose_overlap(struct kunit *test)
{
	struct policy_test_fixture *fx = policy_fixture_init(test);
	struct resctrl_policy_control first_control;
	struct resctrl_policy_control second_control;
	struct resctrl_policy first = { 0 };
	struct resctrl_policy second = { 0 };
	struct resctrl_policy *selected[2] = { &first, &second };
	struct resctrl_policy_update update = { 0 };
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, fx);
	first_control.res = &fx->res;
	first_control.domain_id = 0;
	first_control.value = 1;
	second_control.res = &fx->res;
	second_control.domain_id = 0;
	second_control.value = 2;
	first.controls = &first_control;
	first.num_controls = 1;
	second.controls = &second_control;
	second.num_controls = 1;

	policy_test_lock();
	ret = resctrl_policy_compose(selected, 2, NULL, NULL, 0, &update);
	policy_test_unlock();
	KUNIT_EXPECT_EQ(test, ret, -EINVAL);
	KUNIT_EXPECT_NULL(test, update.controls);
}

static void test_compose_edited_pending(struct kunit *test)
{
	struct policy_test_fixture *fx = policy_fixture_init(test);
	struct resctrl_policy_control cache_control;
	struct resctrl_policy_control bw_control;
	struct resctrl_policy_control pending;
	struct resctrl_policy cache = { 0 };
	struct resctrl_policy bw = { 0 };
	struct resctrl_policy *selected[2] = { &cache, &bw };
	struct resctrl_policy_update update = { 0 };
	struct resctrl_policy_control *found;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, fx);
	cache_control.res = &fx->res;
	cache_control.domain_id = 0;
	cache_control.value = 1;
	bw_control.res = &fx->mb_res;
	bw_control.domain_id = 0;
	bw_control.value = 2;
	pending.res = &fx->res;
	pending.domain_id = 0;
	pending.value = 9;
	cache.controls = &cache_control;
	cache.num_controls = 1;
	bw.controls = &bw_control;
	bw.num_controls = 1;

	policy_test_lock();
	ret = resctrl_policy_compose(selected, 2, &cache, &pending, 1, &update);
	policy_test_unlock();
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, policy_test_kfree,
							(void *)update.controls), 0);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_EQ(test, update.num_controls, 2U);
	found = find_control((struct resctrl_policy_control *)update.controls,
			     update.num_controls, &fx->res, 0);
	KUNIT_ASSERT_NOT_NULL(test, found);
	KUNIT_EXPECT_EQ(test, found->value, 9U);
	found = find_control((struct resctrl_policy_control *)update.controls,
			     update.num_controls, &fx->mb_res, 0);
	KUNIT_ASSERT_NOT_NULL(test, found);
	KUNIT_EXPECT_EQ(test, found->value, 2U);
}

static void test_edit_propagates_to_groups(struct kunit *test)
{
	struct policy_test_fixture *fx = policy_fixture_init(test);
	struct resctrl_policy_control pending[2];
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, fx);
	pending[0].res = &fx->res;
	pending[0].domain_id = 0;
	pending[0].value = 5;
	pending[1].res = &fx->mb_res;
	pending[1].domain_id = 0;
	pending[1].value = 7;
	fixture_add_group(fx, 0, &fx->policy);
	fixture_add_group(fx, 1, &fx->policy);

	policy_test_lock();
	ret = resctrl_policy_edit(&fx->policy, pending, 2);
	policy_test_unlock();

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, mock_apply_calls, 1U);
	KUNIT_EXPECT_EQ(test, mock_update_count, 2U);
	KUNIT_EXPECT_EQ(test, mock_update_closids[0], 3U);
	KUNIT_EXPECT_EQ(test, mock_update_closids[1], 4U);
	KUNIT_EXPECT_EQ(test, mock_seen_count, 4U);
}

static void test_edit_without_groups(struct kunit *test)
{
	struct policy_test_fixture *fx = policy_fixture_init(test);
	struct resctrl_policy_control pending;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, fx);
	pending.res = &fx->res;
	pending.domain_id = 0;
	pending.value = 5;

	policy_test_lock();
	ret = resctrl_policy_edit(&fx->policy, &pending, 1);
	policy_test_unlock();

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, mock_apply_calls, 0U);
}

static void test_edit_apply_failure(struct kunit *test)
{
	struct policy_test_fixture *fx = policy_fixture_init(test);
	struct resctrl_policy_control pending;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, fx);
	pending.res = &fx->res;
	pending.domain_id = 0;
	pending.value = 5;
	fixture_add_group(fx, 0, &fx->policy);
	mock_apply_ret = -EIO;

	policy_test_lock();
	ret = resctrl_policy_edit(&fx->policy, &pending, 1);
	policy_test_unlock();

	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_EQ(test, mock_apply_calls, 1U);
}

static void test_init_retire_group(struct kunit *test)
{
	struct policy_test_fixture *fx = policy_fixture_init(test);
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, fx);
	policy_test_lock();
	ret = resctrl_policy_init_group(&fx->group[0], true);
	policy_test_unlock();
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_ASSERT_NOT_NULL(test, fx->group[0].policy);
	KUNIT_EXPECT_TRUE(test, fx->group[0].policy->managed);
	KUNIT_EXPECT_EQ(test, mock_init_calls, 1U);
	KUNIT_EXPECT_EQ(test, mock_init_closid, 3U);
	KUNIT_EXPECT_FALSE(test, mock_init_private);

	policy_test_lock();
	ret = resctrl_policy_retire_group(&fx->group[0]);
	policy_test_unlock();
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_NULL(test, fx->group[0].policy);
	KUNIT_EXPECT_EQ(test, mock_retire_calls, 1U);
	KUNIT_EXPECT_EQ(test, mock_retire_closid, 3U);
	KUNIT_EXPECT_FALSE(test, mock_retire_private);

	policy_test_lock();
	ret = resctrl_policy_init_group(&fx->group[1], false);
	policy_test_unlock();
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_ASSERT_NOT_NULL(test, fx->group[1].policy);
	KUNIT_EXPECT_FALSE(test, fx->group[1].policy->managed);
	KUNIT_EXPECT_EQ(test, mock_init_closid, 4U);
	KUNIT_EXPECT_TRUE(test, mock_init_private);

	policy_test_lock();
	ret = resctrl_policy_retire_group(&fx->group[1]);
	policy_test_unlock();
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_NULL(test, fx->group[1].policy);
	KUNIT_EXPECT_EQ(test, mock_retire_closid, 4U);
	KUNIT_EXPECT_TRUE(test, mock_retire_private);
}

static void test_init_group_without_policy_ops(struct kunit *test)
{
	struct policy_test_fixture *fx = policy_fixture_init(test);
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, fx);
	policy_test_lock();
	policy_ops = NULL;
	ret = resctrl_policy_init_group(&fx->group[0], false);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_NULL(test, fx->group[0].policy);
	ret = resctrl_policy_init_group(&fx->group[0], true);
	KUNIT_EXPECT_EQ(test, ret, -EOPNOTSUPP);
	policy_test_unlock();
}

static void test_retire_failure_quarantines(struct kunit *test)
{
	struct policy_test_fixture *fx = policy_fixture_init(test);
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, fx);
	policy_test_lock();
	ret = resctrl_policy_init_group(&fx->group[0], true);
	KUNIT_EXPECT_EQ(test, ret, 0);
	mock_retire_ret = -EIO;
	ret = resctrl_policy_retire_group(&fx->group[0]);
	policy_test_unlock();

	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_NULL(test, fx->group[0].policy);
	policy_test_lock();
	KUNIT_EXPECT_TRUE(test, resctrl_policy_broken());
	policy_test_unlock();
}

static void test_get_config(struct kunit *test)
{
	struct policy_test_fixture *fx = policy_fixture_init(test);
	u32 value = 0;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, fx);
	mock_get_ret = -EIO;
	policy_test_lock();
	ret = resctrl_policy_get_config(&fx->schema, &fx->dom[0], 3, &value);
	policy_test_unlock();
	KUNIT_EXPECT_EQ(test, ret, -EIO);

	mock_get_ret = 0;
	mock_get_value = 0x5a;
	policy_test_lock();
	ret = resctrl_policy_get_config(&fx->schema, &fx->dom[0], 3, &value);
	policy_test_unlock();
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, value, 0x5aU);
}

static void test_request_count_and_supports_domain(struct kunit *test)
{
	struct policy_test_fixture *fx = policy_fixture_init(test);
	u32 count;

	KUNIT_ASSERT_NOT_NULL(test, fx);
	policy_test_lock();
	mock_num_closid = 12;
	count = resctrl_policy_request_count();
	KUNIT_EXPECT_EQ(test, count, 12U);

	policy_ops = NULL;
	count = resctrl_policy_request_count();
	KUNIT_EXPECT_EQ(test, count, 0U);

	policy_ops = &mock_ops;
	fx->res.policy_ops = &mock_ops;
	mock_supports = true;
	KUNIT_EXPECT_TRUE(test, resctrl_policy_supports_domain(&fx->res, &fx->dom[0]));
	mock_supports = false;
	KUNIT_EXPECT_FALSE(test, resctrl_policy_supports_domain(&fx->res, &fx->dom[0]));
	policy_ops = NULL;
	KUNIT_EXPECT_FALSE(test, resctrl_policy_supports_domain(&fx->res, &fx->dom[0]));
	policy_test_unlock();
}

static void test_managed_and_broken(struct kunit *test)
{
	struct resctrl_group_policy state = { 0 };
	struct rdtgroup group = { 0 };

	state.managed = true;
	group.policy = &state;
	KUNIT_EXPECT_TRUE(test, resctrl_policy_managed(&group));
	state.managed = false;
	KUNIT_EXPECT_FALSE(test, resctrl_policy_managed(&group));
	group.policy = NULL;
	KUNIT_EXPECT_FALSE(test, resctrl_policy_managed(&group));

	policy_test_lock();
	if (policy_cleanup_failed) {
		policy_test_unlock();
		kunit_skip(test, "resctrl has quarantined request IDs");
	}
	policy_cleanup_failed = true;
	KUNIT_EXPECT_TRUE(test, resctrl_policy_broken());
	policy_cleanup_failed = false;
	KUNIT_EXPECT_FALSE(test, resctrl_policy_broken());
	policy_test_unlock();
}

static struct kunit_case resctrl_policy_test_cases[] = {
	KUNIT_CASE(test_parse_line_valid),
	KUNIT_CASE(test_parse_line_multiple_domains),
	KUNIT_CASE(test_parse_line_bandwidth),
	KUNIT_CASE(test_parse_line_invalid_resource),
	KUNIT_CASE(test_parse_line_invalid_domain),
	KUNIT_CASE(test_parse_line_duplicate_domain),
	KUNIT_CASE(test_merge_controls),
	KUNIT_CASE(test_compose_disjoint),
	KUNIT_CASE(test_compose_overlap),
	KUNIT_CASE(test_compose_edited_pending),
	KUNIT_CASE(test_edit_propagates_to_groups),
	KUNIT_CASE(test_edit_without_groups),
	KUNIT_CASE(test_edit_apply_failure),
	KUNIT_CASE(test_init_retire_group),
	KUNIT_CASE(test_init_group_without_policy_ops),
	KUNIT_CASE(test_retire_failure_quarantines),
	KUNIT_CASE(test_get_config),
	KUNIT_CASE(test_request_count_and_supports_domain),
	KUNIT_CASE(test_managed_and_broken),
	{}
};

static struct kunit_suite resctrl_policy_test_suite = {
	.name = "resctrl_policy_test_suite",
	.test_cases = resctrl_policy_test_cases,
};

/* The fixture installs global policy state. Do not let it race with mounts. */
kunit_test_init_section_suite(resctrl_policy_test_suite);
