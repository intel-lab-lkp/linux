// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for masked conntrack tuple matching. */

#include <kunit/test.h>
#include <net/netfilter/nf_conntrack_tuple.h>

static const struct nf_conntrack_tuple tuple = {
	.src.l3num = NFPROTO_IPV4,
	.src.u3.ip = cpu_to_be32(0xc0000201),
	.src.u.tcp.port = cpu_to_be16(12345),
	.dst.u3.ip = cpu_to_be32(0xc0000202),
	.dst.u.tcp.port = cpu_to_be16(80),
	.dst.protonum = IPPROTO_TCP,
};

static const struct nf_conntrack_tuple_mask exact = {
	.src.u3.ip = cpu_to_be32(U32_MAX),
	.src.u.all = cpu_to_be16(U16_MAX),
};

/* FTP and TFTP expectations leave the source port unspecified. */
static const struct nf_conntrack_tuple_mask addr_only = {
	.src.u3.ip = cpu_to_be32(U32_MAX),
};

static const struct nf_conntrack_tuple_mask wildcard;

static const struct nf_conntrack_tuple_mask prefix24 = {
	.src.u3.ip = cpu_to_be32(0xffffff00),
	.src.u.all = cpu_to_be16(U16_MAX),
};

static void tuple_exact_match(struct kunit *test)
{
	struct nf_conntrack_tuple t = tuple;

	KUNIT_EXPECT_TRUE(test, nf_ct_tuple_mask_cmp(&t, &tuple, &exact));
}

static void tuple_src_port_mismatch(struct kunit *test)
{
	struct nf_conntrack_tuple t = tuple;

	t.src.u.tcp.port = htons(12346);
	KUNIT_EXPECT_FALSE(test, nf_ct_tuple_mask_cmp(&t, &tuple, &exact));
}

static void tuple_src_port_wildcard(struct kunit *test)
{
	struct nf_conntrack_tuple t = tuple;

	t.src.u.tcp.port = htons(12346);
	KUNIT_EXPECT_TRUE(test, nf_ct_tuple_mask_cmp(&t, &tuple, &addr_only));
}

static void tuple_src_addr_mismatch(struct kunit *test)
{
	struct nf_conntrack_tuple t = tuple;

	t.src.u3.ip = htonl(0xc0000203);
	KUNIT_EXPECT_FALSE(test, nf_ct_tuple_mask_cmp(&t, &tuple, &addr_only));
}

static void tuple_dst_addr_mismatch(struct kunit *test)
{
	struct nf_conntrack_tuple t = tuple;

	t.dst.u3.ip = htonl(0xc0000203);
	KUNIT_EXPECT_FALSE(test, nf_ct_tuple_mask_cmp(&t, &tuple, &wildcard));
}

static void tuple_dst_port_mismatch(struct kunit *test)
{
	struct nf_conntrack_tuple t = tuple;

	t.dst.u.tcp.port = htons(81);
	KUNIT_EXPECT_FALSE(test, nf_ct_tuple_mask_cmp(&t, &tuple, &wildcard));
}

static void tuple_protocol_mismatch(struct kunit *test)
{
	struct nf_conntrack_tuple t = tuple;

	t.dst.protonum = IPPROTO_UDP;
	KUNIT_EXPECT_FALSE(test, nf_ct_tuple_mask_cmp(&t, &tuple, &wildcard));
}

static void tuple_family_mismatch(struct kunit *test)
{
	struct nf_conntrack_tuple t = tuple;

	/* Keep the address bits identical to isolate the family check. */
	t.src.l3num = NFPROTO_IPV6;
	KUNIT_EXPECT_FALSE(test, nf_ct_tuple_mask_cmp(&t, &tuple, &wildcard));
}

static void tuple_ipv6_src_mismatch(struct kunit *test)
{
	struct nf_conntrack_tuple_mask mask = exact;
	struct nf_conntrack_tuple v6 = tuple;
	struct nf_conntrack_tuple t;

	v6.src.l3num = NFPROTO_IPV6;
	memset(&mask.src.u3, 0xff, sizeof(mask.src.u3));
	t = v6;
	t.src.u3.ip6[3] = htonl(1);
	KUNIT_EXPECT_FALSE(test, nf_ct_tuple_mask_cmp(&t, &v6, &mask));
}

static void tuple_src_addr_wildcard(struct kunit *test)
{
	struct nf_conntrack_tuple t = tuple;

	t.src.u3.ip = htonl(0xc0000301);
	KUNIT_EXPECT_TRUE(test, nf_ct_tuple_mask_cmp(&t, &tuple, &wildcard));
}

static void tuple_src_prefix_match(struct kunit *test)
{
	struct nf_conntrack_tuple t = tuple;

	t.src.u3.ip = htonl(0xc00002fe);
	KUNIT_EXPECT_TRUE(test, nf_ct_tuple_mask_cmp(&t, &tuple, &prefix24));
}

static void tuple_src_prefix_mismatch(struct kunit *test)
{
	struct nf_conntrack_tuple t = tuple;

	t.src.u3.ip = htonl(0xc0000301);
	KUNIT_EXPECT_FALSE(test, nf_ct_tuple_mask_cmp(&t, &tuple, &prefix24));
}

static struct kunit_case nf_conntrack_tuple_cases[] = {
	KUNIT_CASE(tuple_exact_match),
	KUNIT_CASE(tuple_src_port_mismatch),
	KUNIT_CASE(tuple_src_port_wildcard),
	KUNIT_CASE(tuple_src_addr_mismatch),
	KUNIT_CASE(tuple_dst_addr_mismatch),
	KUNIT_CASE(tuple_dst_port_mismatch),
	KUNIT_CASE(tuple_protocol_mismatch),
	KUNIT_CASE(tuple_family_mismatch),
	KUNIT_CASE(tuple_ipv6_src_mismatch),
	KUNIT_CASE(tuple_src_addr_wildcard),
	KUNIT_CASE(tuple_src_prefix_match),
	KUNIT_CASE(tuple_src_prefix_mismatch),
	{}
};

static struct kunit_suite nf_conntrack_tuple_suite = {
	.name = "nf_conntrack_tuple",
	.test_cases = nf_conntrack_tuple_cases,
};

kunit_test_suite(nf_conntrack_tuple_suite);

MODULE_DESCRIPTION("KUnit tests for conntrack tuple matching");
MODULE_LICENSE("GPL");
