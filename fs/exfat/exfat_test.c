// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * KUnit tests for exFAT helper functions
 *
 * The expected values were computed with a separate implementation of the
 * same algorithms, not by running the code under test.
 */

#include <kunit/test.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "exfat_raw.h"
#include "exfat_fs.h"

struct exfat_test_ctx {
	struct super_block *sb;
	struct exfat_sb_info *sbi;
};

static int exfat_test_init(struct kunit *test)
{
	struct exfat_test_ctx *ctx;
	unsigned short *utbl;
	int c;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->sb = kunit_kzalloc(test, sizeof(*ctx->sb), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->sb);
	ctx->sbi = kunit_kzalloc(test, sizeof(*ctx->sbi), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->sbi);
	/* The upcase table is indexed by a 16-bit code unit. */
	utbl = kunit_kcalloc(test, 0x10000, sizeof(*utbl), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, utbl);

	/* Just enough of an upcase table for the names used below. */
	for (c = 'a'; c <= 'z'; c++)
		utbl[c] = c - 'a' + 'A';
	utbl[0xe9] = 0xc9;	/* e with acute -> E with acute */

	ctx->sbi->vol_utbl = utbl;
	ctx->sbi->options.utf8 = 1;
	ctx->sb->s_fs_info = ctx->sbi;
	test->priv = ctx;
	return 0;
}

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

struct exfat_time_case {
	const char *name;
	u16 date;
	u16 time;
	u8 time_cs;
	time64_t sec;
	long nsec;
};

static const struct exfat_time_case exfat_time_cases[] = {
	{ "1980-01-01 00:00:00", 0x0021, 0x0000, 0, 315532800LL, 0 },
	{ "2000-01-01 00:00:00", 0x2821, 0x0000, 0, 946684800LL, 0 },
	{ "2026-12-21 12:34:57.23", 0x5d95, 0x645c, 123, 1797856497LL, 230000000 },
	{ "2107-12-31 23:59:58", 0xff9f, 0xbf7d, 0, 4354819198LL, 0 },
};

/* A zero UTC offset with the valid flag set: the fields hold UTC. */
static void exfat_get_entry_time_test(struct kunit *test)
{
	struct exfat_test_ctx *ctx = test->priv;
	struct timespec64 ts;
	int i;

	for (i = 0; i < ARRAY_SIZE(exfat_time_cases); i++) {
		const struct exfat_time_case *c = &exfat_time_cases[i];

		exfat_get_entry_time(ctx->sbi, &ts, EXFAT_TZ_VALID,
				     cpu_to_le16(c->time), cpu_to_le16(c->date),
				     c->time_cs);
		KUNIT_EXPECT_EQ_MSG(test, ts.tv_sec, c->sec, "case %s", c->name);
		KUNIT_EXPECT_EQ_MSG(test, ts.tv_nsec, c->nsec, "case %s", c->name);
	}
}

/*
 * The offset from UTC is a 7-bit two's complement count of 15 minute units.
 * Without the valid flag the mount's time_offset (in minutes) is used.
 */
static void exfat_get_entry_time_tz_test(struct kunit *test)
{
	struct exfat_test_ctx *ctx = test->priv;
	/* Local time 2000-01-01 12:00:00 */
	static const struct {
		u8 tz;
		int time_offset;
		time64_t sec;
	} c[] = {
		{ EXFAT_TZ_VALID,        0,    946728000LL },	/* UTC+0 */
		{ EXFAT_TZ_VALID | 0x04, 0,    946724400LL },	/* UTC+1 */
		{ EXFAT_TZ_VALID | 0x50, 0,    946771200LL },	/* UTC-12 */
		{ EXFAT_TZ_VALID | 0x38, 0,    946677600LL },	/* UTC+14 */
		{ EXFAT_TZ_VALID | 0x7f, 0,    946728900LL },	/* UTC-15 min */
		{ 0,                     60,   946724400LL },
		{ 0,                     -120, 946735200LL },
	};
	struct timespec64 ts;
	int i;

	for (i = 0; i < ARRAY_SIZE(c); i++) {
		ctx->sbi->options.time_offset = c[i].time_offset;
		exfat_get_entry_time(ctx->sbi, &ts, c[i].tz,
				     cpu_to_le16(0x6000), cpu_to_le16(0x2821), 0);
		KUNIT_EXPECT_EQ_MSG(test, ts.tv_sec, c[i].sec, "case %d", i);
		KUNIT_EXPECT_EQ_MSG(test, ts.tv_nsec, 0L, "case %d", i);
	}
}

static void exfat_set_entry_time_test(struct kunit *test)
{
	struct exfat_test_ctx *ctx = test->priv;
	struct timespec64 ts, back;
	__le16 t, d;
	u8 tz, cs;
	int i;

	for (i = 0; i < ARRAY_SIZE(exfat_time_cases); i++) {
		const struct exfat_time_case *c = &exfat_time_cases[i];

		ts.tv_sec = c->sec;
		ts.tv_nsec = c->nsec;
		exfat_set_entry_time(ctx->sbi, &ts, &tz, &t, &d, &cs);
		KUNIT_EXPECT_EQ_MSG(test, tz, (u8)EXFAT_TZ_VALID, "case %s", c->name);
		KUNIT_EXPECT_EQ_MSG(test, le16_to_cpu(t), c->time, "case %s", c->name);
		KUNIT_EXPECT_EQ_MSG(test, le16_to_cpu(d), c->date, "case %s", c->name);
		KUNIT_EXPECT_EQ_MSG(test, cs, c->time_cs, "case %s", c->name);

		/* Converting back gives the original time. */
		exfat_get_entry_time(ctx->sbi, &back, tz, t, d, cs);
		KUNIT_EXPECT_EQ_MSG(test, back.tv_sec, c->sec, "case %s", c->name);
		KUNIT_EXPECT_EQ_MSG(test, back.tv_nsec, c->nsec, "case %s", c->name);
	}
}

static int exfat_test_to_utf16(struct exfat_test_ctx *ctx, const char *s, int len,
			       struct exfat_uni_name *uni, int *lossy)
{
	return exfat_nls_to_utf16(ctx->sb, (const unsigned char *)s, len, uni, lossy);
}

/* The name hash is stored on disk and is computed over the upcased name. */
static void exfat_nls_name_hash_test(struct kunit *test)
{
	struct exfat_test_ctx *ctx = test->priv;
	static const struct {
		const char *name;
		u16 hash;
		unsigned char len;
	} c[] = {
		{ "a",                  0x8020, 1 },
		{ "abc",                0xc82b, 3 },
		{ "ABC",                0xc82b, 3 },
		{ "Test",               0x3037, 4 },
		{ "\xc3\xa9",           0x8064, 1 },
		{ "\xc3\x89",           0x8064, 1 },
		{ "\xf0\x9f\x98\x80",   0xa11b, 2 },
	};
	struct exfat_uni_name uni;
	char buf[255];
	int i, lossy, ret;

	for (i = 0; i < ARRAY_SIZE(c); i++) {
		ret = exfat_test_to_utf16(ctx, c[i].name, strlen(c[i].name), &uni, &lossy);
		KUNIT_EXPECT_EQ_MSG(test, ret, (int)c[i].len, "name %s", c[i].name);
		KUNIT_EXPECT_EQ_MSG(test, uni.name_len, c[i].len, "name %s", c[i].name);
		KUNIT_EXPECT_EQ_MSG(test, uni.name_hash, c[i].hash, "name %s", c[i].name);
	}

	memset(buf, 'x', sizeof(buf));
	ret = exfat_test_to_utf16(ctx, buf, sizeof(buf), &uni, &lossy);
	KUNIT_EXPECT_EQ(test, ret, 255);
	KUNIT_EXPECT_EQ(test, uni.name_hash, (u16)0x5455);
}

/* The limit is 255 UTF-16 code units, not characters or bytes. */
static void exfat_nls_name_limit_test(struct kunit *test)
{
	struct exfat_test_ctx *ctx = test->priv;
	struct exfat_uni_name uni;
	char buf[4 * 128 + 2];
	int i, lossy;

	memset(buf, 'x', 256);
	KUNIT_EXPECT_EQ(test, exfat_test_to_utf16(ctx, buf, 255, &uni, &lossy), 255);
	KUNIT_EXPECT_EQ(test, exfat_test_to_utf16(ctx, buf, 256, &uni, &lossy), -ENAMETOOLONG);

	/* A character outside the BMP takes two code units. */
	for (i = 0; i < 127; i++)
		memcpy(buf + 4 * i, "\xf0\x9f\x98\x80", 4);
	buf[4 * 127] = 'a';
	KUNIT_EXPECT_EQ(test, exfat_test_to_utf16(ctx, buf, 4 * 127 + 1, &uni, &lossy), 255);

	memcpy(buf + 4 * 127, "\xf0\x9f\x98\x80", 4);
	KUNIT_EXPECT_EQ(test, exfat_test_to_utf16(ctx, buf, 4 * 128, &uni, &lossy), -ENAMETOOLONG);

	/* Malformed UTF-8 is rejected. */
	KUNIT_EXPECT_LT(test, exfat_test_to_utf16(ctx, "\xff", 1, &uni, &lossy), 0);
}

/* Control characters and the characters that exFAT forbids set the lossy flag. */
static void exfat_nls_lossy_test(struct kunit *test)
{
	struct exfat_test_ctx *ctx = test->priv;
	static const char bad[] = "\"*/:<>?\\|\x01";
	struct exfat_uni_name uni;
	char name[3] = { 'a', 0, 'b' };
	int i, lossy;

	KUNIT_EXPECT_EQ(test, exfat_test_to_utf16(ctx, "ab", 2, &uni, &lossy), 2);
	KUNIT_EXPECT_EQ(test, lossy, 0);

	for (i = 0; bad[i]; i++) {
		name[1] = bad[i];
		KUNIT_EXPECT_EQ(test, exfat_test_to_utf16(ctx, name, 3, &uni, &lossy), 3);
		KUNIT_EXPECT_NE_MSG(test, lossy, 0, "char %#x", bad[i]);
	}
}

static void exfat_nls_roundtrip_test(struct kunit *test)
{
	struct exfat_test_ctx *ctx = test->priv;
	static const char * const names[] = {
		"plain.txt", "Mixed Case",
		"\xc3\xa9t\xc3\xa9", "\xf0\x9f\x98\x80 smile",
		"\xe4\xb8\xad\xe6\x96\x87",
	};
	struct exfat_uni_name uni;
	unsigned char out[4 * MAX_NAME_LENGTH + 4];
	int i, lossy, ret;

	for (i = 0; i < ARRAY_SIZE(names); i++) {
		ret = exfat_test_to_utf16(ctx, names[i], strlen(names[i]), &uni, &lossy);
		KUNIT_ASSERT_GT(test, ret, 0);
		KUNIT_EXPECT_EQ_MSG(test, exfat_utf16_to_nls(ctx->sb, &uni, out, sizeof(out)),
				    (int)strlen(names[i]), "name %s", names[i]);
		KUNIT_EXPECT_STREQ(test, (char *)out, names[i]);
	}
}

static struct kunit_case exfat_test_cases[] = {
	KUNIT_CASE(exfat_chksum16_test),
	KUNIT_CASE(exfat_chksum32_test),
	KUNIT_CASE(exfat_calc_num_entries_test),
	KUNIT_CASE(exfat_get_entry_time_test),
	KUNIT_CASE(exfat_get_entry_time_tz_test),
	KUNIT_CASE(exfat_set_entry_time_test),
	KUNIT_CASE(exfat_nls_name_hash_test),
	KUNIT_CASE(exfat_nls_name_limit_test),
	KUNIT_CASE(exfat_nls_lossy_test),
	KUNIT_CASE(exfat_nls_roundtrip_test),
	{}
};

static struct kunit_suite exfat_test_suite = {
	.name = "exfat",
	.init = exfat_test_init,
	.test_cases = exfat_test_cases,
};

kunit_test_suite(exfat_test_suite);

MODULE_DESCRIPTION("KUnit tests for exFAT helper functions");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
