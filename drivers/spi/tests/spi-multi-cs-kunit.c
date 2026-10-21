// SPDX-License-Identifier: GPL-2.0
// KUnit tests for the SPI multi-CS framework covering CS suffix formatting in
// device names, last-asserted CS tracking, and CS array configuration
// validation.

#include <kunit/test.h>
#include <kunit/device.h>
#include <linux/spi/spi.h>

#include "../internals.h"

MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
KUNIT_DEFINE_ACTION_WRAPPER(spi_dev_put_wrapper, spi_dev_put,
			    struct spi_device *);

/*
 * Allocate an SPI device on a controller with @ctlr_num_cs chip selects,
 * using the core allocators so both are real, refcounted devices. The
 * controller is parented to a KUnit device and released through devres
 * when that device is unregistered at the end of the test. the SPI device
 * reference is dropped by a deferred action registered after it.
 */
static struct spi_device *alloc_spi(struct kunit *test, const u8 *cs,
				    u8 num_cs, u16 ctlr_num_cs)
{
	struct spi_controller *ctlr;
	struct spi_device *spi;
	struct device *dev;
	u8 i;

	dev = kunit_device_register(test, "spi-multi-cs-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	ctlr = devm_spi_alloc_host(dev, 0);
	KUNIT_ASSERT_NOT_NULL(test, ctlr);
	ctlr->num_chipselect = ctlr_num_cs;

	spi = spi_alloc_device(ctlr);
	KUNIT_ASSERT_NOT_NULL(test, spi);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, spi_dev_put_wrapper, spi),
			0);

	spi->num_chipselect = num_cs;
	for (i = 0; i < num_cs; i++) {
		spi_set_chipselect(spi, i, cs[i]);
		spi->cs_index_mask |= BIT(i);
	}

	return spi;
}

/*
 * Name @spi through spi_dev_set_name() under a controller named "spi0". Both
 * names are freed by the kobject release when the devices are put.
 */
static const char *spi_name(struct kunit *test, struct spi_device *spi)
{
	KUNIT_ASSERT_EQ(test, dev_set_name(&spi->controller->dev, "spi0"), 0);

	spi_dev_set_name(spi);
	KUNIT_ASSERT_NOT_NULL(test, dev_name(&spi->dev));

	return dev_name(&spi->dev);
}

/* single CS 0 -> "spi0.0". */
static void dev_name_single_zero(struct kunit *test)
{
	const u8 cs[] = { 0 };
	struct spi_device *spi = alloc_spi(test, cs, ARRAY_SIZE(cs), 8);

	KUNIT_EXPECT_STREQ(test, spi_name(test, spi), "spi0.0");
}

/* single CS 7 -> "spi0.7". */
static void dev_name_single_nonzero(struct kunit *test)
{
	const u8 cs[] = { 7 };
	struct spi_device *spi = alloc_spi(test, cs, ARRAY_SIZE(cs), 8);

	KUNIT_EXPECT_STREQ(test, spi_name(test, spi), "spi0.7");
}

/* two CS 0,1 -> "spi0.0-1". */
static void dev_name_two_cs(struct kunit *test)
{
	const u8 cs[] = { 0, 1 };
	struct spi_device *spi = alloc_spi(test, cs, ARRAY_SIZE(cs), 8);

	KUNIT_EXPECT_STREQ(test, spi_name(test, spi), "spi0.0-1");
}

/* four CS 1,2,3,4 -> "spi0.1-4". */
static void dev_name_four_cs(struct kunit *test)
{
	const u8 cs[] = { 1, 2, 3, 4 };
	struct spi_device *spi = alloc_spi(test, cs, ARRAY_SIZE(cs), 8);

	KUNIT_EXPECT_STREQ(test, spi_name(test, spi), "spi0.1-4");
}

/*
 * cs_index_mask only has bit 0 set even though num_chipselect=2:
 * only the enabled CS is reflected in the name -> "spi0.0".
 */
static void dev_name_index_mask_single(struct kunit *test)
{
	const u8 cs[] = { 0, 1 };
	struct spi_device *spi = alloc_spi(test, cs, ARRAY_SIZE(cs), 8);

	spi->cs_index_mask = BIT(0);

	KUNIT_EXPECT_STREQ(test, spi_name(test, spi), "spi0.0");
}

static struct kunit_case spi_dev_name_cases[] = {
	KUNIT_CASE(dev_name_single_zero),
	KUNIT_CASE(dev_name_single_nonzero),
	KUNIT_CASE(dev_name_two_cs),
	KUNIT_CASE(dev_name_four_cs),
	KUNIT_CASE(dev_name_index_mask_single),
	{}
};

static struct kunit_suite spi_dev_name_suite = {
	.name = "spi_dev_name",
	.test_cases = spi_dev_name_cases,
};

/* single CS: last_cs[0] matches. */
static void last_cs_single_match(struct kunit *test)
{
	const u8 cs[] = { 3 };
	struct spi_device *spi = alloc_spi(test, cs, ARRAY_SIZE(cs), 8);

	spi->controller->last_cs[0] = 3;

	KUNIT_EXPECT_TRUE(test, spi_is_last_cs(spi));
}

/* single CS: last_cs[0] is SPI_INVALID_CS. */
static void last_cs_single_invalid(struct kunit *test)
{
	const u8 cs[] = { 3 };
	struct spi_device *spi = alloc_spi(test, cs, ARRAY_SIZE(cs), 8);

	spi->controller->last_cs[0] = SPI_INVALID_CS;

	KUNIT_EXPECT_FALSE(test, spi_is_last_cs(spi));
}

/* single CS: last_cs[0] holds a different physical CS. */
static void last_cs_single_mismatch(struct kunit *test)
{
	const u8 cs[] = { 3 };
	struct spi_device *spi = alloc_spi(test, cs, ARRAY_SIZE(cs), 8);

	spi->controller->last_cs[0] = 4;

	KUNIT_EXPECT_FALSE(test, spi_is_last_cs(spi));
}

/* multi-CS: both slots match. */
static void last_cs_multi_both_match(struct kunit *test)
{
	const u8 cs[] = { 0, 1 };
	struct spi_device *spi = alloc_spi(test, cs, ARRAY_SIZE(cs), 8);

	spi->controller->last_cs[0] = 0;
	spi->controller->last_cs[1] = 1;

	KUNIT_EXPECT_TRUE(test, spi_is_last_cs(spi));
}

/* multi-CS: only second slot matches. */
static void last_cs_multi_partial_match(struct kunit *test)
{
	const u8 cs[] = { 0, 1 };
	struct spi_device *spi = alloc_spi(test, cs, ARRAY_SIZE(cs), 8);

	spi->controller->last_cs[0] = SPI_INVALID_CS;
	spi->controller->last_cs[1] = 1;

	KUNIT_EXPECT_TRUE(test, spi_is_last_cs(spi));
}

/* multi-CS: all slots invalid. */
static void last_cs_multi_all_invalid(struct kunit *test)
{
	const u8 cs[] = { 0, 1 };
	struct spi_device *spi = alloc_spi(test, cs, ARRAY_SIZE(cs), 8);

	spi->controller->last_cs[0] = SPI_INVALID_CS;
	spi->controller->last_cs[1] = SPI_INVALID_CS;

	KUNIT_EXPECT_FALSE(test, spi_is_last_cs(spi));
}

/*
 * cs_index_mask only has bit 0 set even though num_chipselect=2:
 * slot 1 is skipped by spi_for_each_valid_cs, only slot 0 is checked.
 * last_cs[0] matches.
 */
static void last_cs_index_mask_filters_slots(struct kunit *test)
{
	const u8 cs[] = { 0, 1 };
	struct spi_device *spi = alloc_spi(test, cs, ARRAY_SIZE(cs), 8);

	/* override mask: only slot 0 active. */
	spi->cs_index_mask = BIT(0);
	spi->controller->last_cs[0] = 0;
	spi->controller->last_cs[1] = SPI_INVALID_CS;

	KUNIT_EXPECT_TRUE(test, spi_is_last_cs(spi));
}

static struct kunit_case spi_is_last_cases[] = {
	KUNIT_CASE(last_cs_single_match),
	KUNIT_CASE(last_cs_single_invalid),
	KUNIT_CASE(last_cs_single_mismatch),
	KUNIT_CASE(last_cs_multi_both_match),
	KUNIT_CASE(last_cs_multi_partial_match),
	KUNIT_CASE(last_cs_multi_all_invalid),
	KUNIT_CASE(last_cs_index_mask_filters_slots),
	{}
};

static struct kunit_suite spi_is_last_suite = {
	.name = "spi_is_last_cs",
	.test_cases = spi_is_last_cases,
};

/*
 * Validate and normalise the CS configuration of @spi against the controller's
 * @num_chipselect limit. Arithmetic Analysis only, no device-model calls or bus
 * scan.
 *
 * On success the unused chip_select[] slots are filled with SPI_INVALID_CS.
 */
static int spi_validate_cs_config(struct spi_device *spi,
				  u16 ctlr_num_chipselect)
{
	int idx;

	if (spi->num_chipselect > SPI_DEVICE_CS_CNT_MAX)
		return -EOVERFLOW;

	for (idx = 0; idx < spi->num_chipselect; idx++) {
		if (spi_get_chipselect(spi, idx) >= ctlr_num_chipselect)
			return -EINVAL;
	}

	/* No duplicate physical CS values within the same device. */
	for (idx = 0; idx < spi->num_chipselect; idx++) {
		for (int j = idx + 1; j < spi->num_chipselect; j++) {
			if (spi_get_chipselect(spi, idx) == spi_get_chipselect(spi, j))
				return -EBUSY;
		}
	}

	/* Fill unused slots before the contiguity check modifies chip_select[]. */
	for (idx = spi->num_chipselect; idx < SPI_DEVICE_CS_CNT_MAX; idx++)
		spi_set_chipselect(spi, idx, SPI_INVALID_CS);

	/* CS values must form a ascending contiguous sequence. */
	for (idx = 1; idx < spi->num_chipselect; idx++) {
		if (spi_get_chipselect(spi, idx) != spi_get_chipselect(spi, idx - 1) + 1)
			return -EINVAL;
	}

	return 0;
}

/* valid single CS within controller range. */
static void cs_cfg_single_valid(struct kunit *test)
{
	const u8 cs[] = { 3 };
	struct spi_device *spi = alloc_spi(test, cs, ARRAY_SIZE(cs), 8);

	KUNIT_EXPECT_EQ(test, spi_validate_cs_config(spi, 8), 0);
	/* unused slots filled with SPI_INVALID_CS. */
	KUNIT_EXPECT_EQ(test, (s8)spi_get_chipselect(spi, 1), SPI_INVALID_CS);
	KUNIT_EXPECT_EQ(test, (s8)spi_get_chipselect(spi, 2), SPI_INVALID_CS);
	KUNIT_EXPECT_EQ(test, (s8)spi_get_chipselect(spi, 3), SPI_INVALID_CS);
}

/* valid multi-CS contiguous range. */
static void cs_cfg_multi_valid(struct kunit *test)
{
	const u8 cs[] = { 1, 2 };
	struct spi_device *spi = alloc_spi(test, cs, ARRAY_SIZE(cs), 8);

	KUNIT_EXPECT_EQ(test, spi_validate_cs_config(spi, 8), 0);
	KUNIT_EXPECT_EQ(test, (s8)spi_get_chipselect(spi, 2), SPI_INVALID_CS);
	KUNIT_EXPECT_EQ(test, (s8)spi_get_chipselect(spi, 3), SPI_INVALID_CS);
}

/* num_chipselect > SPI_DEVICE_CS_CNT_MAX. */
static void cs_cfg_overflow(struct kunit *test)
{
	struct spi_device *spi = alloc_spi(test, NULL, 0, 8);

	spi->num_chipselect = SPI_DEVICE_CS_CNT_MAX + 1;

	KUNIT_EXPECT_EQ(test, spi_validate_cs_config(spi, 8), -EOVERFLOW);
}

/* physical CS >= controller num_chipselect. */
static void cs_cfg_out_of_range(struct kunit *test)
{
	const u8 cs[] = { 8 };
	struct spi_device *spi = alloc_spi(test, cs, ARRAY_SIZE(cs), 8);

	KUNIT_EXPECT_EQ(test, spi_validate_cs_config(spi, 8), -EINVAL);
}

/* duplicate physical CS values. */
static void cs_cfg_duplicate(struct kunit *test)
{
	const u8 cs[] = { 2, 2 };
	struct spi_device *spi = alloc_spi(test, cs, ARRAY_SIZE(cs), 8);

	KUNIT_EXPECT_EQ(test, spi_validate_cs_config(spi, 8), -EBUSY);
}

/* non-contiguous CS (gap). */
static void cs_cfg_gap(struct kunit *test)
{
	const u8 cs[] = { 0, 2 };
	struct spi_device *spi = alloc_spi(test, cs, ARRAY_SIZE(cs), 8);

	KUNIT_EXPECT_EQ(test, spi_validate_cs_config(spi, 8), -EINVAL);
}

/* descending CS values. */
static void cs_cfg_descending(struct kunit *test)
{
	const u8 cs[] = { 3, 2 };
	struct spi_device *spi = alloc_spi(test, cs, ARRAY_SIZE(cs), 8);

	KUNIT_EXPECT_EQ(test, spi_validate_cs_config(spi, 8), -EINVAL);
}

/* max 4 CS, all valid and contiguous. */
static void cs_cfg_max_cs(struct kunit *test)
{
	const u8 cs[] = { 0, 1, 2, 3 };
	struct spi_device *spi = alloc_spi(test, cs, ARRAY_SIZE(cs), 8);

	KUNIT_EXPECT_EQ(test, spi_validate_cs_config(spi, 8), 0);
}

static struct kunit_case spi_cs_config_cases[] = {
	KUNIT_CASE(cs_cfg_single_valid),
	KUNIT_CASE(cs_cfg_multi_valid),
	KUNIT_CASE(cs_cfg_overflow),
	KUNIT_CASE(cs_cfg_out_of_range),
	KUNIT_CASE(cs_cfg_duplicate),
	KUNIT_CASE(cs_cfg_gap),
	KUNIT_CASE(cs_cfg_descending),
	KUNIT_CASE(cs_cfg_max_cs),
	{}
};

static struct kunit_suite spi_cs_config_suite = {
	.name = "spi_cs_config",
	.test_cases = spi_cs_config_cases,
};

kunit_test_suites(&spi_dev_name_suite, &spi_is_last_suite, &spi_cs_config_suite);

MODULE_DESCRIPTION("KUnit tests for SPI multi-CS framework");
MODULE_LICENSE("GPL");
