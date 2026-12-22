// SPDX-License-Identifier: GPL-2.0-only
/*
 * Test cases for the I2C-over-AUX bus of the DRM DP helpers
 */

#include <kunit/test.h>

#include <linux/i2c.h>

#include <drm/display/drm_dp_helper.h>

struct drm_dp_i2c_test_aux {
	struct drm_dp_aux aux;
	unsigned int transfers;
	unsigned int address;
};

static ssize_t drm_dp_i2c_test_transfer(struct drm_dp_aux *aux,
					struct drm_dp_aux_msg *msg)
{
	struct drm_dp_i2c_test_aux *test_aux =
		container_of(aux, struct drm_dp_i2c_test_aux, aux);

	test_aux->transfers++;
	test_aux->address = msg->address;
	msg->reply = DP_AUX_NATIVE_REPLY_ACK | DP_AUX_I2C_REPLY_ACK;

	return msg->size;
}

static struct drm_dp_i2c_test_aux *drm_dp_i2c_test_init(struct kunit *test)
{
	struct drm_dp_i2c_test_aux *test_aux;

	test_aux = kunit_kzalloc(test, sizeof(*test_aux), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, test_aux);

	test_aux->aux.name = "drm_dp_i2c_test";
	test_aux->aux.transfer = drm_dp_i2c_test_transfer;
	drm_dp_aux_init(&test_aux->aux);

	return test_aux;
}

static void drm_test_dp_i2c_7bit_address(struct kunit *test)
{
	struct drm_dp_i2c_test_aux *test_aux = drm_dp_i2c_test_init(test);
	u8 buf = 0;
	struct i2c_msg msg = {
		.addr = 0x50, .flags = I2C_M_RD, .len = 1, .buf = &buf,
	};

	KUNIT_EXPECT_EQ(test, i2c_transfer(&test_aux->aux.ddc, &msg, 1), 1);
	KUNIT_EXPECT_EQ(test, test_aux->address, 0x50);
}

static void drm_test_dp_i2c_10bit_rejected(struct kunit *test)
{
	struct drm_dp_i2c_test_aux *test_aux = drm_dp_i2c_test_init(test);
	u8 buf = 0;
	struct i2c_msg msg = {
		.addr = 0x50, .flags = I2C_M_TEN | I2C_M_RD, .len = 1, .buf = &buf,
	};

	KUNIT_EXPECT_EQ(test, i2c_transfer(&test_aux->aux.ddc, &msg, 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, test_aux->transfers, 0);
}

static void drm_test_dp_i2c_address_above_7bit_rejected(struct kunit *test)
{
	struct drm_dp_i2c_test_aux *test_aux = drm_dp_i2c_test_init(test);
	u8 buf[2] = {};
	struct i2c_msg msgs[] = {
		{ .addr = 0x50, .len = 1, .buf = &buf[0] },
		{ .addr = 0x150, .flags = I2C_M_RD, .len = 1, .buf = &buf[1] },
	};

	KUNIT_EXPECT_EQ(test, i2c_transfer(&test_aux->aux.ddc, msgs, 2), -EINVAL);
	KUNIT_EXPECT_EQ(test, test_aux->transfers, 0);
}

static void drm_test_dp_i2c_block_read_rejected(struct kunit *test)
{
	struct drm_dp_i2c_test_aux *test_aux = drm_dp_i2c_test_init(test);
	union i2c_smbus_data data = {};

	KUNIT_EXPECT_EQ(test, i2c_smbus_xfer(&test_aux->aux.ddc, 0x50, 0, I2C_SMBUS_READ,
					     0, I2C_SMBUS_BLOCK_DATA, &data), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, test_aux->transfers, 0);
}

static void drm_test_dp_i2c_functionality(struct kunit *test)
{
	struct drm_dp_i2c_test_aux *test_aux = drm_dp_i2c_test_init(test);
	struct i2c_adapter *ddc = &test_aux->aux.ddc;

	KUNIT_EXPECT_TRUE(test, i2c_check_functionality(ddc, I2C_FUNC_I2C));
	KUNIT_EXPECT_FALSE(test, i2c_check_functionality(ddc, I2C_FUNC_10BIT_ADDR));
	KUNIT_EXPECT_FALSE(test, i2c_check_functionality(ddc, I2C_FUNC_SMBUS_READ_BLOCK_DATA));
	KUNIT_EXPECT_FALSE(test, i2c_check_functionality(ddc, I2C_FUNC_SMBUS_BLOCK_PROC_CALL));
}

static struct kunit_case drm_dp_i2c_tests[] = {
	KUNIT_CASE(drm_test_dp_i2c_7bit_address),
	KUNIT_CASE(drm_test_dp_i2c_10bit_rejected),
	KUNIT_CASE(drm_test_dp_i2c_address_above_7bit_rejected),
	KUNIT_CASE(drm_test_dp_i2c_block_read_rejected),
	KUNIT_CASE(drm_test_dp_i2c_functionality),
	{ }
};

static struct kunit_suite drm_dp_i2c_test_suite = {
	.name = "drm_dp_i2c",
	.test_cases = drm_dp_i2c_tests,
};

kunit_test_suite(drm_dp_i2c_test_suite);

MODULE_DESCRIPTION("Test cases for the DRM DP I2C-over-AUX bus");
MODULE_LICENSE("GPL");
