// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * KUnit tests for exFAT helper functions
 */

#include <kunit/test.h>
#include <linux/string.h>

#include "exfat_raw.h"
#include "exfat_fs.h"

static void exfat_chksum16_test(struct kunit *test)
{
	u8 a[32], b[32];
	int i;

	for (i = 0; i < 32; i++)
		a[i] = i;
	memcpy(b, a, sizeof(a));
	b[2] ^= 0xff;
	b[3] ^= 0x55;

	/* Bytes 2 and 3 are skipped for directory entries only. */
	KUNIT_EXPECT_EQ(test, exfat_calc_chksum16(a, 32, 0, CS_DIR_ENTRY), (u16)0x9);
	KUNIT_EXPECT_EQ(test, exfat_calc_chksum16(b, 32, 0, CS_DIR_ENTRY), (u16)0x9);
	KUNIT_EXPECT_EQ(test, exfat_calc_chksum16(a, 32, 0, CS_DEFAULT), (u16)0x40);
	KUNIT_EXPECT_EQ(test, exfat_calc_chksum16(b, 32, 0, CS_DEFAULT), (u16)0xd48);

	/* Splitting a buffer must give the same result. */
	KUNIT_EXPECT_EQ(test,
			exfat_calc_chksum16(a + 16, 16,
					    exfat_calc_chksum16(a, 16, 0, CS_DEFAULT),
					    CS_DEFAULT),
			(u16)0x40);
}

static void exfat_chksum32_test(struct kunit *test)
{
	u8 x[128], y[128];
	int i;

	for (i = 0; i < 128; i++)
		x[i] = i;
	memcpy(y, x, sizeof(x));
	y[106] ^= 0xff;
	y[107] ^= 0xff;
	y[112] ^= 0xff;

	/* Bytes 106, 107 and 112 are skipped for the boot sector only. */
	KUNIT_EXPECT_EQ(test, exfat_calc_chksum32(x, 128, 0, CS_BOOT_SECTOR), 0xfffb811bU);
	KUNIT_EXPECT_EQ(test, exfat_calc_chksum32(y, 128, 0, CS_BOOT_SECTOR), 0xfffb811bU);
	KUNIT_EXPECT_EQ(test, exfat_calc_chksum32(x, 128, 0, CS_DEFAULT), 0x100U);
	KUNIT_EXPECT_EQ(test, exfat_calc_chksum32(y, 128, 0, CS_DEFAULT), 0x41e900U);
	KUNIT_EXPECT_EQ(test, exfat_calc_chksum32(x, 0, 0x1234, CS_DEFAULT), 0x1234U);
}

static void exfat_calc_num_entries_test(struct kunit *test)
{
	struct exfat_uni_name name = {};

	name.name_len = 0;
	KUNIT_EXPECT_EQ(test, exfat_calc_num_entries(&name), -EINVAL);
	name.name_len = 1;
	KUNIT_EXPECT_EQ(test, exfat_calc_num_entries(&name), 3);
	name.name_len = 15;
	KUNIT_EXPECT_EQ(test, exfat_calc_num_entries(&name), 3);
	name.name_len = 16;
	KUNIT_EXPECT_EQ(test, exfat_calc_num_entries(&name), 4);
	name.name_len = MAX_NAME_LENGTH;
	KUNIT_EXPECT_EQ(test, exfat_calc_num_entries(&name), 19);
}

static struct kunit_case exfat_test_cases[] = {
	KUNIT_CASE(exfat_chksum16_test),
	KUNIT_CASE(exfat_chksum32_test),
	KUNIT_CASE(exfat_calc_num_entries_test),
	{}
};

static struct kunit_suite exfat_test_suite = {
	.name = "exfat",
	.test_cases = exfat_test_cases,
};

kunit_test_suite(exfat_test_suite);

MODULE_DESCRIPTION("KUnit tests for exFAT helper functions");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
