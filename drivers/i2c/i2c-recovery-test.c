// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/container_of.h>
#include <linux/errno.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/string.h>

struct recovery_case {
	const char *name;
	unsigned int override_read;	/* One-based SCL read, zero for none */
	int scl_result;			/* Value returned on that read */
	unsigned int release_after;	/* Pulses until SDA goes high, zero if unreadable */
	int expected_ret;
	unsigned int expected_pulses;
	bool use_bus_free;
	bool retry;
};

static const struct recovery_case recovery_cases[] = {
	{ "bus_free",		1, 0x100,	1,  0,			1 },
	{ "delayed_release",	0, 0,		4,  0,			4 },
	{ "scl_stuck_low",	1, 0,		1,  -EBUSY,		0 },
	{ "sda_stuck_low",	0, 0,		10, -EBUSY,		9 },
	{ "no_sda_readback",	0, 0,		0,  0,			9 },
	{ "scl_io_error",	1, -EIO,	1,  -EIO,		0 },
	{ "scl_timeout",	3, -ETIMEDOUT,	4,  -ETIMEDOUT,		2 },
	{ "scl_unsupported",	1, -EOPNOTSUPP,	1,  -EOPNOTSUPP,	0 },
	{ "scl_error_ninth",	9, -EIO,	9,  -EIO,		8 },
	{ "scl_error_no_sda",	1, -EOPNOTSUPP,	0,  -EOPNOTSUPP,	0 },
	{ "scl_error_bus_free",	2, -EIO,	2,  -EIO,		1, .use_bus_free = true },
	{ "scl_low_midway",	5, 0,		9,  -EBUSY,		4 },
	{ "release_ninth",	0, 0,		9,  0,			9 },
	{ "retry_after_error",	1, -EIO,	1,  -EIO,		0, .retry = true },
};

struct recovery_bus {
	struct i2c_adapter adap;
	const struct recovery_case *scenario;
	unsigned int reads;
	unsigned int pulses;
	unsigned int bus_free_calls;
	unsigned int prepares;
	unsigned int unprepares;
	int scl;
};

static struct recovery_bus *to_recovery_bus(struct i2c_adapter *adap)
{
	return container_of(adap, struct recovery_bus, adap);
}

static int recovery_get_scl(struct i2c_adapter *adap)
{
	struct recovery_bus *bus = to_recovery_bus(adap);

	if (++bus->reads == bus->scenario->override_read)
		return bus->scenario->scl_result;
	return bus->scl;
}

static void recovery_set_scl(struct i2c_adapter *adap, int val)
{
	struct recovery_bus *bus = to_recovery_bus(adap);

	if (!bus->scl && val)
		bus->pulses++;
	bus->scl = val;
}

static int recovery_get_sda(struct i2c_adapter *adap)
{
	struct recovery_bus *bus = to_recovery_bus(adap);

	return bus->pulses >= bus->scenario->release_after;
}

static int recovery_get_bus_free(struct i2c_adapter *adap)
{
	struct recovery_bus *bus = to_recovery_bus(adap);

	bus->bus_free_calls++;
	return bus->pulses >= bus->scenario->release_after;
}

static void recovery_set_sda(struct i2c_adapter *adap, int val)
{
	/* The target releases SDA according to the observed clock pulses. */
}

static void recovery_prepare(struct i2c_adapter *adap)
{
	to_recovery_bus(adap)->prepares++;
}

static void recovery_unprepare(struct i2c_adapter *adap)
{
	to_recovery_bus(adap)->unprepares++;
}

static void recovery_case_desc(const struct recovery_case *scenario, char *desc)
{
	strscpy(desc, scenario->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(recovery, recovery_cases, recovery_case_desc);

static void i2c_recovery_test(struct kunit *test)
{
	const struct recovery_case *scenario = test->param_value;
	struct i2c_bus_recovery_info bri = {
		.recover_bus = i2c_generic_scl_recovery,
		.get_scl = recovery_get_scl,
		.set_scl = recovery_set_scl,
		.set_sda = recovery_set_sda,
		.prepare_recovery = recovery_prepare,
		.unprepare_recovery = recovery_unprepare,
	};
	struct recovery_bus *bus;
	int ret;

	if (scenario->use_bus_free)
		bri.get_bus_free = recovery_get_bus_free;
	else if (scenario->release_after)
		bri.get_sda = recovery_get_sda;

	bus = kunit_kzalloc(test, sizeof(*bus), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bus);
	bus->adap.dev.init_name = "i2c-recovery-test";
	bus->adap.bus_recovery_info = &bri;
	bus->scenario = scenario;
	bus->scl = 1;

	ret = i2c_recover_bus(&bus->adap);

	KUNIT_EXPECT_EQ(test, ret, scenario->expected_ret);
	KUNIT_EXPECT_EQ(test, bus->pulses, scenario->expected_pulses);
	KUNIT_EXPECT_EQ(test, bus->prepares, 1U);
	KUNIT_EXPECT_EQ(test, bus->unprepares, 1U);

	if (scenario->use_bus_free)
		KUNIT_EXPECT_EQ(test, bus->bus_free_calls, scenario->expected_pulses);

	if (scenario->retry) {
		unsigned int pulses = bus->pulses;

		/* The one-shot read error has cleared. Reuse the same adapter. */
		ret = i2c_recover_bus(&bus->adap);
		KUNIT_EXPECT_EQ(test, ret, 0);
		KUNIT_EXPECT_EQ(test, bus->pulses - pulses, 1U);
		KUNIT_EXPECT_EQ(test, bus->prepares, 2U);
		KUNIT_EXPECT_EQ(test, bus->unprepares, 2U);
	}
}

static struct kunit_case i2c_recovery_test_cases[] = {
	KUNIT_CASE_PARAM(i2c_recovery_test, recovery_gen_params),
	{}
};

static struct kunit_suite i2c_recovery_suite = {
	.name = "i2c-recovery",
	.test_cases = i2c_recovery_test_cases,
};

kunit_test_suite(i2c_recovery_suite);

MODULE_DESCRIPTION("KUnit tests for generic I2C bus recovery");
MODULE_LICENSE("GPL");
