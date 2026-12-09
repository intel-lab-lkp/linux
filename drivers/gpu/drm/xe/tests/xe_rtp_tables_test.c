// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright © 2026 Intel Corporation
 */

#include <kunit/test.h>

#include "xe_reg_whitelist.h"
#include "xe_rtp_types.h"
#include "xe_tuning.h"
#include "xe_wa.h"

#define RTP_TABLE_PARAM(table)									\
	static const void *table##_gen_params(struct kunit *test,				\
					     const void *prev, char *desc)			\
	{											\
		typeof((table.entries)[0]) *__next = prev ?					\
			((typeof(__next))prev) + 1 : (table.entries);				\
		if (__next - table.entries < table.n_entries) {					\
			scnprintf(desc, KUNIT_PARAM_DESC_SIZE, #table "/%s", __next->name);	\
			return __next;								\
		}										\
		return NULL;									\
	}

static void xe_rtp_table_gt_test(struct kunit *test)
{
	const struct xe_rtp_entry_sr *entry = test->param_value;

	for (int i = 0; i < entry->n_rules; i++) {
		KUNIT_EXPECT_TRUE(test,
				  entry->rules[i].match_type != XE_RTP_MATCH_ENGINE_CLASS ||
				  entry->flags & XE_RTP_ENTRY_FLAG_FOREACH_ENGINE);
		KUNIT_EXPECT_TRUE(test,
				  entry->rules[i].match_type != XE_RTP_MATCH_NOT_ENGINE_CLASS ||
				  entry->flags & XE_RTP_ENTRY_FLAG_FOREACH_ENGINE);
	}
}

RTP_TABLE_PARAM(gt_was);
RTP_TABLE_PARAM(gt_tunings);

static void xe_rtp_table_oob_test(struct kunit *test)
{
	const struct xe_rtp_entry *entry = test->param_value;

	for (int i = 0; i < entry->n_rules; i++) {
		u8 match_type = entry->rules[i].match_type;

		KUNIT_EXPECT_NE(test, match_type, XE_RTP_MATCH_ENGINE_CLASS);
		KUNIT_EXPECT_NE(test, match_type, XE_RTP_MATCH_NOT_ENGINE_CLASS);
	}
}

RTP_TABLE_PARAM(oob_was);

static void xe_rtp_table_dev_oob_test(struct kunit *test)
{
	const struct xe_rtp_entry *entry = test->param_value;

	for (int i = 0; i < entry->n_rules; i++) {
		u8 match_type = entry->rules[i].match_type;

		KUNIT_EXPECT_NE(test, match_type, XE_RTP_MATCH_ENGINE_CLASS);
		KUNIT_EXPECT_NE(test, match_type, XE_RTP_MATCH_NOT_ENGINE_CLASS);
		KUNIT_EXPECT_NE(test, match_type, XE_RTP_MATCH_GRAPHICS_VERSION);
		KUNIT_EXPECT_NE(test, match_type, XE_RTP_MATCH_GRAPHICS_VERSION_RANGE);
		KUNIT_EXPECT_NE(test, match_type, XE_RTP_MATCH_GRAPHICS_VERSION_ANY_GT);
		KUNIT_EXPECT_NE(test, match_type, XE_RTP_MATCH_GRAPHICS_STEP);
		KUNIT_EXPECT_NE(test, match_type, XE_RTP_MATCH_MEDIA_VERSION);
		KUNIT_EXPECT_NE(test, match_type, XE_RTP_MATCH_MEDIA_VERSION_RANGE);
		KUNIT_EXPECT_NE(test, match_type, XE_RTP_MATCH_MEDIA_VERSION_ANY_GT);
		KUNIT_EXPECT_NE(test, match_type, XE_RTP_MATCH_MEDIA_STEP);
	}
}

RTP_TABLE_PARAM(device_oob_was);

static void xe_rtp_table_missing_upper_bound_test(struct kunit *test)
{
	const struct xe_rtp_entry_sr *entry = test->param_value;

	for (int i = 0; i < entry->n_rules; i++) {
		u8 match_type = entry->rules[i].match_type;

		KUNIT_EXPECT_FALSE(test,
				   match_type == XE_RTP_MATCH_GRAPHICS_VERSION_RANGE &&
				   entry->rules[i].ver_end == XE_RTP_END_VERSION_UNDEFINED);
		KUNIT_EXPECT_FALSE(test,
				   match_type == XE_RTP_MATCH_MEDIA_VERSION_RANGE &&
				   entry->rules[i].ver_end == XE_RTP_END_VERSION_UNDEFINED);
	}
}

RTP_TABLE_PARAM(register_whitelist);

static const char * const names_without_id[] = {
	"FtrPerCtxtPreemptionGranularityControl",
	"WaDisableGPGPUMidThreadPreemption",
	"WaAllowPMDepthAndInvocationCountAccessFromUMD",
	"allow_read_ctx_timestamp",
	"allow_read_queue_timestamp",
	"15015404425_disable",
	"22019338487_display",
};

static void check_wa_name(struct kunit *test, const char *name)
{
	char *s, *tok;
	u64 id;

	if (!name)
		return;

	s = kunit_kstrdup(test, name, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);

	while ((tok = strsep(&s, ","))) {
		tok = strim(tok);
		KUNIT_EXPECT_TRUE_MSG(test, !kstrtou64(tok, 10, &id) ||
				      match_string(names_without_id,
						   ARRAY_SIZE(names_without_id), tok) >= 0,
				      "\"%s\" is not a workaround id", tok);
	}
}

static void xe_rtp_table_wa_name_test(struct kunit *test)
{
	const struct xe_rtp_entry_sr *entry = test->param_value;

	check_wa_name(test, entry->name);
}

static void xe_rtp_table_oob_wa_name_test(struct kunit *test)
{
	const struct xe_rtp_entry *entry = test->param_value;

	check_wa_name(test, entry->name);
}

RTP_TABLE_PARAM(engine_was);
RTP_TABLE_PARAM(lrc_was);

static struct kunit_case xe_rtp_table_tests[] = {
	KUNIT_CASE_PARAM(xe_rtp_table_gt_test, gt_was_gen_params),
	KUNIT_CASE_PARAM(xe_rtp_table_gt_test, gt_tunings_gen_params),
	KUNIT_CASE_PARAM(xe_rtp_table_oob_test, oob_was_gen_params),
	KUNIT_CASE_PARAM(xe_rtp_table_dev_oob_test, device_oob_was_gen_params),
	KUNIT_CASE_PARAM(xe_rtp_table_missing_upper_bound_test,
			 register_whitelist_gen_params),
	KUNIT_CASE_PARAM(xe_rtp_table_wa_name_test, gt_was_gen_params),
	KUNIT_CASE_PARAM(xe_rtp_table_wa_name_test, engine_was_gen_params),
	KUNIT_CASE_PARAM(xe_rtp_table_wa_name_test, lrc_was_gen_params),
	KUNIT_CASE_PARAM(xe_rtp_table_wa_name_test, register_whitelist_gen_params),
	KUNIT_CASE_PARAM(xe_rtp_table_oob_wa_name_test, oob_was_gen_params),
	KUNIT_CASE_PARAM(xe_rtp_table_oob_wa_name_test, device_oob_was_gen_params),
	{}
};

static struct kunit_suite xe_rtp_tables_test_suite = {
	.name = "xe_rtp_tables_test",
	.test_cases = xe_rtp_table_tests,
};

kunit_test_suite(xe_rtp_tables_test_suite);
