// SPDX-License-Identifier: GPL-2.0-only

#include <kunit/test.h>
#include <linux/mm.h>
#include <linux/sunrpc/gss_krb5.h>
#include <linux/sunrpc/xdr.h>

#include "../auth_gss/gss_krb5_internal.h"

MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");

#define TEST_HEAD_LEN 31
#define TEST_PAGE_LEN 128
#define TEST_TAIL_LEN 37
#define TEST_BASE 7

static void gss_krb5_free_page(void *data)
{
	__free_page(data);
}

static void gss_krb5_rrc_rotation_test(struct kunit *test)
{
	struct page *pages[2];
	struct xdr_buf buf = {};
	u8 *head, *tail, *initial, *actual, *expected;
	unsigned int len, body_len, rrc, i;
	int err;

	head = kunit_kmalloc(test, TEST_HEAD_LEN, GFP_KERNEL);
	tail = kunit_kmalloc(test, TEST_TAIL_LEN, GFP_KERNEL);
	len = TEST_HEAD_LEN + TEST_PAGE_LEN + TEST_TAIL_LEN;
	initial = kunit_kmalloc(test, len, GFP_KERNEL);
	actual = kunit_kmalloc(test, len, GFP_KERNEL);
	expected = kunit_kmalloc(test, len, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, head);
	KUNIT_ASSERT_NOT_NULL(test, tail);
	KUNIT_ASSERT_NOT_NULL(test, initial);
	KUNIT_ASSERT_NOT_NULL(test, actual);
	KUNIT_ASSERT_NOT_NULL(test, expected);

	for (i = 0; i < ARRAY_SIZE(pages); i++) {
		pages[i] = alloc_page(GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, pages[i]);
		err = kunit_add_action_or_reset(test, gss_krb5_free_page,
						pages[i]);
		KUNIT_ASSERT_EQ(test, err, 0);
	}

	for (i = 0; i < len; i++)
		initial[i] = i;
	buf.head[0].iov_base = head;
	buf.head[0].iov_len = TEST_HEAD_LEN;
	buf.pages = pages;
	buf.page_base = PAGE_SIZE - 64;
	buf.page_len = TEST_PAGE_LEN;
	buf.tail[0].iov_base = tail;
	buf.tail[0].iov_len = TEST_TAIL_LEN;
	buf.len = len;
	buf.buflen = len;
	body_len = len - TEST_BASE;

	for (rrc = 0; rrc <= U16_MAX; rrc++) {
		unsigned int shift = rrc % body_len;

		memcpy(expected, initial, TEST_BASE);
		for (i = 0; i < body_len; i++)
			expected[TEST_BASE + i] =
				initial[TEST_BASE + (i + shift) % body_len];

		err = write_bytes_to_xdr_buf(&buf, 0, initial, len);
		KUNIT_ASSERT_EQ(test, err, 0);
		err = gss_krb5_rotate_left(TEST_BASE, &buf, rrc);
		KUNIT_ASSERT_EQ(test, err, 0);
		err = read_bytes_from_xdr_buf(&buf, 0, actual, len);
		KUNIT_ASSERT_EQ(test, err, 0);
		KUNIT_EXPECT_MEMEQ(test, actual, expected, len);
	}
}

static struct kunit_case gss_krb5_test_cases[] = {
	KUNIT_CASE(gss_krb5_rrc_rotation_test),
	{}
};

static struct kunit_suite gss_krb5_test_suite = {
	.name = "gss_krb5",
	.test_cases = gss_krb5_test_cases,
};

kunit_test_suite(gss_krb5_test_suite);

MODULE_DESCRIPTION("KUnit tests for RPCSEC_GSS Kerberos RRC rotation");
MODULE_LICENSE("GPL");
