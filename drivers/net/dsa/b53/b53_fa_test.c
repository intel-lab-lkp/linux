// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>

static int b53_fa_test_write16(struct b53_device *dev, u8 page, u8 reg, u16 value)
{
	u16 *control = dev->priv;

	if (page != B53_CFP_PAGE || reg != B53_CFP_CTRL)
		return -EINVAL;
	*control = value;
	return 0;
}

static void b53_fa_test_port_guards(struct kunit *test)
{
	static const struct b53_io_ops ops = { .write16 = b53_fa_test_write16 };
	struct b53_device *dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	struct dsa_switch_tree tree = {};
	struct dsa_switch ds = { .dst = &tree };
	struct dsa_port control = {
		.ds = &ds, .index = 5, .type = DSA_PORT_TYPE_CPU,
		.conduit_admin_up = true, .conduit_oper_up = true,
	};
	u16 map = 0;

	KUNIT_ASSERT_NOT_NULL(test, dev);
	INIT_LIST_HEAD(&tree.ports);
	list_add(&control.list, &tree.ports);
	dev->ds = &ds;
	dev->ops = &ops;
	dev->priv = &map;
	dev->fa_cfp_enabled = true;
	dev->fa_cfp_ports = BIT(0) | BIT(1);
	mutex_init(&dev->reg_mutex);

	/* Bridge changes must not resurrect incomplete or failed guards. */
	KUNIT_ASSERT_EQ(test, b53_fa_port(dev, 0, false), 0);
	KUNIT_EXPECT_EQ(test, map, (u16)0);
	dev->fa_guards_ready = true;
	KUNIT_ASSERT_EQ(test, b53_fa_port(dev, 0, true), 0);
	KUNIT_EXPECT_EQ(test, map, (u16)(BIT(0) | BIT(1)));
	dev->fa_guards_failed = true;
	KUNIT_ASSERT_EQ(test, b53_fa_port(dev, 0, false), 0);
	KUNIT_EXPECT_EQ(test, map, (u16)0);
	KUNIT_ASSERT_EQ(test, b53_fa_port(dev, 0, true), 0);
	KUNIT_EXPECT_EQ(test, map, (u16)0);
	KUNIT_EXPECT_EQ(test, dev->fa_cfp_ports, (u16)(BIT(0) | BIT(1)));
	dev->fa_guards_failed = false;
	control.conduit_oper_up = false;
	KUNIT_ASSERT_EQ(test, b53_fa_port(dev, 0, false), 0);
	KUNIT_EXPECT_EQ(test, map, (u16)0);
}

static void b53_fa_test_length_range(struct kunit *test)
{
	unsigned int length, i;

	for (length = 0; length <= U16_MAX; length++) {
		bool trap = false;

		for (i = 0; i < ARRAY_SIZE(b53_fa_lengths); i++)
			if ((length & b53_fa_lengths[i][1]) == b53_fa_lengths[i][0])
				trap = true;
		KUNIT_ASSERT_EQ_MSG(test, trap, length > ETH_DATA_LEN, "length %u", length);
	}
}

static void b53_fa_test_udf_layout(struct kunit *test)
{
	u32 data[8] = {}, mask[8] = {};

	b53_fa_udf(data, mask, 2, 1501, 0xffff);
	KUNIT_EXPECT_EQ(test, data[1], 0x0005dd00U);
	KUNIT_EXPECT_EQ(test, mask[1], 0x00ffff00U);
	KUNIT_EXPECT_EQ(test, mask[5], (u32)BIT(26));
	memset(data, 0, sizeof(data));
	memset(mask, 0, sizeof(mask));
	b53_fa_udf(data, mask, 3, 0x0200, 0xffff);
	b53_fa_udf(data, mask, 4, 0x0000, 0xffff);
	b53_fa_udf(data, mask, 5, 0x0101, 0xffff);
	KUNIT_EXPECT_EQ(test, data[1], 0U);
	KUNIT_EXPECT_EQ(test, data[2], 0x01000002U);
	KUNIT_EXPECT_EQ(test, data[3], 1U);
	KUNIT_EXPECT_EQ(test, mask[1], 0xff000000U);
	KUNIT_EXPECT_EQ(test, mask[2], 0xffffffffU);
	KUNIT_EXPECT_EQ(test, mask[3], 0x000000ffU);
	KUNIT_EXPECT_EQ(test, mask[5], (u32)(BIT(27) | BIT(28) | BIT(29)));
}

static struct kunit_case b53_fa_cases[] = {
	KUNIT_CASE(b53_fa_test_port_guards),
	KUNIT_CASE(b53_fa_test_length_range),
	KUNIT_CASE(b53_fa_test_udf_layout),
	{}
};

static struct kunit_suite b53_fa_suite = {
	.name = "b53-fa-guards",
	.test_cases = b53_fa_cases,
};

kunit_test_suite(b53_fa_suite);
