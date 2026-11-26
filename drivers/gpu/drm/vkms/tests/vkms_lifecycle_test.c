// SPDX-License-Identifier: GPL-2.0+

#include <kunit/test.h>
#include <linux/string.h>

#include "../vkms_config.h"
#include "../vkms_drv.h"

MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");

#define LIFECYCLE_ITERATIONS 50
#define STRESS_ITERATIONS    500

/*
 * vkms_init() may already have registered a device named DEFAULT_DEVICE_NAME,
 * so give each test configuration its own name: vkms_create() fails with
 * -EEXIST otherwise.
 */
static void vkms_lifecycle_test_set_unique_name(struct kunit *test,
						struct vkms_config *config,
						const char *name)
{
	const char *new_name = kstrdup_const(name, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, new_name);
	kfree_const(config->dev_name);
	config->dev_name = new_name;
}

static void vkms_lifecycle_test_create_destroy_default(struct kunit *test)
{
	struct vkms_config *config;
	int ret, i;

	for (i = 0; i < LIFECYCLE_ITERATIONS; i++) {
		config = vkms_config_default_create(true, true, false, false);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, config);
		vkms_lifecycle_test_set_unique_name(test, config, test->name);

		ret = vkms_create(config);
		KUNIT_ASSERT_EQ(test, ret, 0);

		vkms_destroy(config);
		vkms_config_destroy(config);
	}
}

static void vkms_lifecycle_test_create_destroy_with_overlay(struct kunit *test)
{
	struct vkms_config *config;
	int ret, i;

	for (i = 0; i < LIFECYCLE_ITERATIONS; i++) {
		config = vkms_config_default_create(true, true, true, false);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, config);
		vkms_lifecycle_test_set_unique_name(test, config, test->name);

		ret = vkms_create(config);
		KUNIT_ASSERT_EQ(test, ret, 0);

		vkms_destroy(config);
		vkms_config_destroy(config);
	}
}

static void vkms_lifecycle_test_create_destroy_with_pipeline(struct kunit *test)
{
	struct vkms_config *config;
	int ret, i;

	for (i = 0; i < LIFECYCLE_ITERATIONS; i++) {
		config = vkms_config_default_create(true, true, true, true);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, config);
		vkms_lifecycle_test_set_unique_name(test, config, test->name);

		ret = vkms_create(config);
		KUNIT_ASSERT_EQ(test, ret, 0);

		vkms_destroy(config);
		vkms_config_destroy(config);
	}
}

static void vkms_lifecycle_test_create_destroy_minimal(struct kunit *test)
{
	struct vkms_config *config;
	int ret, i;

	for (i = 0; i < LIFECYCLE_ITERATIONS; i++) {
		config = vkms_config_default_create(false, false, false, false);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, config);
		vkms_lifecycle_test_set_unique_name(test, config, test->name);

		ret = vkms_create(config);
		KUNIT_ASSERT_EQ(test, ret, 0);

		vkms_destroy(config);
		vkms_config_destroy(config);
	}
}

static void vkms_lifecycle_test_create_destroy_writeback(struct kunit *test)
{
	struct vkms_config *config;
	int ret, i;

	for (i = 0; i < LIFECYCLE_ITERATIONS; i++) {
		config = vkms_config_default_create(false, true, false, false);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, config);
		vkms_lifecycle_test_set_unique_name(test, config, test->name);

		ret = vkms_create(config);
		KUNIT_ASSERT_EQ(test, ret, 0);

		vkms_destroy(config);
		vkms_config_destroy(config);
	}
}

static void vkms_lifecycle_test_stress_many_cycles(struct kunit *test)
{
	struct vkms_config *config;
	int ret, i;

	for (i = 0; i < STRESS_ITERATIONS; i++) {
		config = vkms_config_default_create(true, true, true, false);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, config);
		vkms_lifecycle_test_set_unique_name(test, config, test->name);

		ret = vkms_create(config);
		KUNIT_ASSERT_EQ(test, ret, 0);

		vkms_destroy(config);
		vkms_config_destroy(config);
	}
}

static void vkms_lifecycle_test_interleaved_create_destroy(struct kunit *test)
{
	struct vkms_config *configs[5];
	char name[64];
	int ret, i, j;

	for (j = 0; j < 20; j++) {
		for (i = 0; i < 5; i++) {
			configs[i] = vkms_config_default_create(i & 1, i & 2, i & 4, false);
			KUNIT_ASSERT_NOT_ERR_OR_NULL(test, configs[i]);

			snprintf(name, sizeof(name), "%s-%d", test->name, i);
			vkms_lifecycle_test_set_unique_name(test, configs[i], name);

			ret = vkms_create(configs[i]);
			KUNIT_ASSERT_EQ(test, ret, 0);
		}

		for (i = 4; i >= 0; i--) {
			vkms_destroy(configs[i]);
			vkms_config_destroy(configs[i]);
		}
	}
}

static void vkms_lifecycle_test_destroy_uncreated_device(struct kunit *test)
{
	struct vkms_config *config;

	config = vkms_config_default_create(true, true, false, false);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, config);

	KUNIT_ASSERT_NULL(test, config->dev);

	vkms_config_destroy(config);
}

static void vkms_lifecycle_test_double_destroy(struct kunit *test)
{
	struct vkms_config *config;
	int ret;

	config = vkms_config_default_create(true, true, false, false);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, config);
	vkms_lifecycle_test_set_unique_name(test, config, test->name);

	ret = vkms_create(config);
	KUNIT_ASSERT_EQ(test, ret, 0);

	vkms_destroy(config);
	KUNIT_ASSERT_NULL(test, config->dev);

	vkms_config_destroy(config);
}

static void vkms_lifecycle_test_create_after_destroy(struct kunit *test)
{
	struct vkms_config *config;
	int ret, i;

	for (i = 0; i < 20; i++) {
		config = vkms_config_default_create(true, true, false, false);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, config);
		vkms_lifecycle_test_set_unique_name(test, config, test->name);

		ret = vkms_create(config);
		KUNIT_ASSERT_EQ(test, ret, 0);

		vkms_destroy(config);

		ret = vkms_create(config);
		KUNIT_ASSERT_EQ(test, ret, 0);

		vkms_destroy(config);
		vkms_config_destroy(config);
	}
}

static void vkms_lifecycle_test_connector_ref_outlives_config(struct kunit *test)
{
	struct vkms_config_connector *connector_cfg;
	struct vkms_config *config;

	config = vkms_config_default_create(false, false, false, false);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, config);
	KUNIT_ASSERT_FALSE(test, list_empty(&config->connectors));

	connector_cfg = list_first_entry(&config->connectors,
					 struct vkms_config_connector, link);

	/* Simulate the rmdir while DRM hold the device */
	vkms_config_connector_get(connector_cfg);
	vkms_config_destroy_connector(config, connector_cfg);
	vkms_config_destroy(config);

	/* The connector must survive, detached from the configuration. */
	KUNIT_EXPECT_EQ(test, kref_read(&connector_cfg->refcnt), 1);
	KUNIT_EXPECT_TRUE(test, connector_cfg->unlinked);

	/* Last reference: connector and configuration are freed here. */
	vkms_config_connector_put(connector_cfg);
}

static void vkms_lifecycle_test_connector_static_drmm_release(struct kunit *test)
{
	struct vkms_config *config;

	config = vkms_config_default_create(true, true, false, false);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, config);
	vkms_lifecycle_test_set_unique_name(test, config, test->name);

	KUNIT_ASSERT_EQ(test, vkms_create(config), 0);

	/* vkms_destroy() runs the drmm action, which frees and detaches the connector. */
	vkms_destroy(config);
	vkms_config_destroy(config);
}

static struct kunit_case vkms_lifecycle_test_cases[] = {
	KUNIT_CASE(vkms_lifecycle_test_create_destroy_default),
	KUNIT_CASE(vkms_lifecycle_test_create_destroy_with_overlay),
	KUNIT_CASE(vkms_lifecycle_test_create_destroy_with_pipeline),
	KUNIT_CASE(vkms_lifecycle_test_create_destroy_minimal),
	KUNIT_CASE(vkms_lifecycle_test_create_destroy_writeback),
	KUNIT_CASE(vkms_lifecycle_test_stress_many_cycles),
	KUNIT_CASE(vkms_lifecycle_test_interleaved_create_destroy),
	KUNIT_CASE(vkms_lifecycle_test_destroy_uncreated_device),
	KUNIT_CASE(vkms_lifecycle_test_double_destroy),
	KUNIT_CASE(vkms_lifecycle_test_create_after_destroy),
	KUNIT_CASE(vkms_lifecycle_test_connector_ref_outlives_config),
	KUNIT_CASE(vkms_lifecycle_test_connector_static_drmm_release),
	{}
};

static struct kunit_suite vkms_lifecycle_test_suite = {
	.name = "vkms-lifecycle",
	.test_cases = vkms_lifecycle_test_cases,
};

kunit_test_suite(vkms_lifecycle_test_suite);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("KUnit test for VKMS device lifecycle, aiming to catch UAF and memory issues");
