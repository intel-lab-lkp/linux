// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit test for the input core.
 *
 * Copyright (c) 2023 Red Hat Inc
 */

#include <linux/delay.h>
#include <linux/input.h>
#include <linux/input/mt.h>

#include <kunit/device.h>
#include <kunit/test.h>

#define POLL_INTERVAL 100

static int input_test_init(struct kunit *test)
{
	struct input_dev *input_dev;
	int ret;

	input_dev = input_allocate_device();
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, input_dev);

	input_dev->name = "Test input device";
	input_dev->id.bustype = BUS_VIRTUAL;
	input_dev->id.vendor = 1;
	input_dev->id.product = 1;
	input_dev->id.version = 1;
	input_set_capability(input_dev, EV_KEY, BTN_LEFT);
	input_set_capability(input_dev, EV_KEY, BTN_RIGHT);

	ret = input_register_device(input_dev);
	if (ret) {
		input_free_device(input_dev);
		KUNIT_FAIL_AND_ABORT(test, "Register device failed: %d", ret);
	}

	test->priv = input_dev;

	return 0;
}

static void input_test_exit(struct kunit *test)
{
	struct input_dev *input_dev = test->priv;

	if (input_dev)
		input_unregister_device(input_dev);
}

static void input_test_poll(struct input_dev *input) { }

static void input_test_polling(struct kunit *test)
{
	struct input_dev *input_dev = test->priv;

	/* Must fail because a poll handler has not been set-up yet */
	KUNIT_ASSERT_EQ(test, input_get_poll_interval(input_dev), -EINVAL);

	KUNIT_ASSERT_EQ(test, input_setup_polling(input_dev, input_test_poll), 0);

	input_set_poll_interval(input_dev, POLL_INTERVAL);

	/* Must succeed because poll handler was set-up and poll interval set */
	KUNIT_ASSERT_EQ(test, input_get_poll_interval(input_dev), POLL_INTERVAL);
}

static void input_test_timestamp(struct kunit *test)
{
	const ktime_t invalid_timestamp = ktime_set(0, 0);
	struct input_dev *input_dev = test->priv;
	ktime_t *timestamp, time;

	timestamp = input_get_timestamp(input_dev);
	time = timestamp[INPUT_CLK_MONO];

	/* The returned timestamp must always be valid */
	KUNIT_ASSERT_EQ(test, ktime_compare(time, invalid_timestamp), 1);

	time = ktime_get();
	input_set_timestamp(input_dev, time);

	timestamp = input_get_timestamp(input_dev);
	/* The timestamp must be the same than set before */
	KUNIT_ASSERT_EQ(test, ktime_compare(timestamp[INPUT_CLK_MONO], time), 0);
}

static void input_test_match_device_id(struct kunit *test)
{
	struct input_dev *input_dev = test->priv;
	struct input_device_id id = { 0 };

	/*
	 * Must match when the input device bus, vendor, product, version
	 * and events capable of handling are the same and fail to match
	 * otherwise.
	 */
	id.flags = INPUT_DEVICE_ID_MATCH_BUS;
	id.bustype = BUS_VIRTUAL;
	KUNIT_ASSERT_TRUE(test, input_match_device_id(input_dev, &id));

	id.bustype = BUS_I2C;
	KUNIT_ASSERT_FALSE(test, input_match_device_id(input_dev, &id));

	id.flags = INPUT_DEVICE_ID_MATCH_VENDOR;
	id.vendor = 1;
	KUNIT_ASSERT_TRUE(test, input_match_device_id(input_dev, &id));

	id.vendor = 2;
	KUNIT_ASSERT_FALSE(test, input_match_device_id(input_dev, &id));

	id.flags = INPUT_DEVICE_ID_MATCH_PRODUCT;
	id.product = 1;
	KUNIT_ASSERT_TRUE(test, input_match_device_id(input_dev, &id));

	id.product = 2;
	KUNIT_ASSERT_FALSE(test, input_match_device_id(input_dev, &id));

	id.flags = INPUT_DEVICE_ID_MATCH_VERSION;
	id.version = 1;
	KUNIT_ASSERT_TRUE(test, input_match_device_id(input_dev, &id));

	id.version = 2;
	KUNIT_ASSERT_FALSE(test, input_match_device_id(input_dev, &id));

	id.flags = INPUT_DEVICE_ID_MATCH_EVBIT;
	__set_bit(EV_KEY, id.evbit);
	KUNIT_ASSERT_TRUE(test, input_match_device_id(input_dev, &id));

	__set_bit(EV_ABS, id.evbit);
	KUNIT_ASSERT_FALSE(test, input_match_device_id(input_dev, &id));
}

static void input_test_grab(struct kunit *test)
{
	struct input_dev *input_dev = test->priv;
	struct input_handle test_handle;
	struct input_handler handler;
	struct input_handle handle;
	struct input_device_id id;
	int res;

	handler.name = "handler";
	handler.id_table = &id;

	handle.dev = input_get_device(input_dev);
	handle.name = dev_name(&input_dev->dev);
	handle.handler = &handler;
	res = input_grab_device(&handle);
	KUNIT_ASSERT_TRUE(test, res == 0);

	test_handle.dev = input_get_device(input_dev);
	test_handle.name = dev_name(&input_dev->dev);
	test_handle.handler = &handler;
	res = input_grab_device(&test_handle);
	KUNIT_ASSERT_EQ(test, res, -EBUSY);

	input_release_device(&handle);
	input_put_device(input_dev);
	res = input_grab_device(&test_handle);
	KUNIT_ASSERT_TRUE(test, res == 0);
	input_put_device(input_dev);
}

static void input_test_managed_parent_override(struct kunit *test)
{
	struct device *owner, *other_dev;
	struct input_dev *input_dev;

	owner = kunit_device_register(test, "input-test-owner");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, owner);

	other_dev = kunit_device_register(test, "input-test-other");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, other_dev);

	/* Overriding dev.parent to another device must be rejected */
	input_dev = devm_input_allocate_device(owner);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, input_dev);
	input_dev->name = "Managed input device (reparented)";
	input_dev->dev.parent = other_dev;
	KUNIT_EXPECT_EQ(test, input_register_device(input_dev), -EINVAL);

	/* Clearing dev.parent to NULL must be rejected */
	input_dev = devm_input_allocate_device(owner);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, input_dev);
	input_dev->name = "Managed input device (null parent)";
	input_dev->dev.parent = NULL;
	KUNIT_EXPECT_EQ(test, input_register_device(input_dev), -EINVAL);

	/* Preserving original owner as dev.parent succeeds */
	input_dev = devm_input_allocate_device(owner);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, input_dev);
	input_dev->name = "Managed input device (valid parent)";
	KUNIT_EXPECT_EQ(test, input_register_device(input_dev), 0);
}

static struct kunit_case input_tests[] = {
	KUNIT_CASE(input_test_polling),
	KUNIT_CASE(input_test_timestamp),
	KUNIT_CASE(input_test_match_device_id),
	KUNIT_CASE(input_test_grab),
	KUNIT_CASE(input_test_managed_parent_override),
	{ /* sentinel */ }
};

static struct kunit_suite input_test_suite = {
	.name = "input_core",
	.init = input_test_init,
	.exit = input_test_exit,
	.test_cases = input_tests,
};

static void input_test_mt_release(void *input_dev)
{
	input_unregister_device(input_dev);
}

/* A registered device with two tracked slots on a 1024 x 1024 surface */
static struct input_dev *input_test_mt_device(struct kunit *test)
{
	struct input_dev *input_dev;
	int ret;

	input_dev = input_allocate_device();
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, input_dev);

	input_dev->name = "Test MT device";
	input_dev->id.bustype = BUS_VIRTUAL;
	input_set_abs_params(input_dev, ABS_MT_POSITION_X, 0, 1023, 0, 0);
	input_set_abs_params(input_dev, ABS_MT_POSITION_Y, 0, 1023, 0, 0);

	ret = input_mt_init_slots(input_dev, 2, INPUT_MT_DIRECT | INPUT_MT_TRACK);
	if (ret) {
		input_free_device(input_dev);
		KUNIT_FAIL_AND_ABORT(test, "MT init failed: %d", ret);
	}

	ret = input_register_device(input_dev);
	if (ret) {
		input_free_device(input_dev);
		KUNIT_FAIL_AND_ABORT(test, "Register device failed: %d", ret);
	}

	ret = kunit_add_action_or_reset(test, input_test_mt_release, input_dev);
	KUNIT_ASSERT_EQ(test, ret, 0);

	return input_dev;
}

static void input_test_mt_contact(struct input_dev *input_dev, int slot,
				  int x, int y)
{
	input_mt_slot(input_dev, slot);
	input_mt_report_slot_state(input_dev, MT_TOOL_FINGER, true);
	input_report_abs(input_dev, ABS_MT_POSITION_X, x);
	input_report_abs(input_dev, ABS_MT_POSITION_Y, y);
}

/*
 * One position, two active slots within dmax of it: the position goes to
 * the nearer slot, whichever comes first in the slot array.
 */
static void input_test_mt_assign_nearest(struct kunit *test)
{
	static const int near[] = { 0, 1 };
	struct input_mt_pos pos = { .x = 102, .y = 101 };

	for (int i = 0; i < ARRAY_SIZE(near); i++) {
		struct input_dev *input_dev = input_test_mt_device(test);
		int slot = -1;

		input_test_mt_contact(input_dev, near[i], 100, 100);
		input_test_mt_contact(input_dev, 1 - near[i], 180, 180);
		input_sync(input_dev);

		KUNIT_EXPECT_EQ(test, input_mt_assign_slots(input_dev, &slot,
							    &pos, 1, 160), 0);
		KUNIT_EXPECT_EQ_MSG(test, slot, near[i],
				    "nearer slot %d, assigned %d", near[i], slot);
	}
}

/* Two positions, each near one of two active slots: each keeps its slot */
static void input_test_mt_assign_pairs(struct kunit *test)
{
	struct input_dev *input_dev = input_test_mt_device(test);
	struct input_mt_pos pos[] = { { .x = 503, .y = 498 },
				      { .x = 102, .y = 101 } };
	int slots[2] = { -1, -1 };

	input_test_mt_contact(input_dev, 0, 100, 100);
	input_test_mt_contact(input_dev, 1, 500, 500);
	input_sync(input_dev);

	KUNIT_EXPECT_EQ(test, input_mt_assign_slots(input_dev, slots, pos,
						    ARRAY_SIZE(pos), 160), 0);
	KUNIT_EXPECT_EQ(test, slots[0], 1);
	KUNIT_EXPECT_EQ(test, slots[1], 0);
}

static struct kunit_case input_mt_tests[] = {
	KUNIT_CASE(input_test_mt_assign_nearest),
	KUNIT_CASE(input_test_mt_assign_pairs),
	{ /* sentinel */ }
};

static struct kunit_suite input_mt_test_suite = {
	.name = "input_mt",
	.test_cases = input_mt_tests,
};

kunit_test_suites(&input_test_suite, &input_mt_test_suite);

MODULE_AUTHOR("Javier Martinez Canillas <javierm@redhat.com>");
MODULE_DESCRIPTION("KUnit test for the input core");
MODULE_LICENSE("GPL");
