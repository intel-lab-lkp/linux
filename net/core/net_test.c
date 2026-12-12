// SPDX-License-Identifier: GPL-2.0-or-later

#include <kunit/test.h>

/* GSO */

#include <linux/skbuff.h>
#include <net/gso.h>

static const char hdr[] = "abcdefgh";
#define GSO_TEST_SIZE 1000

static void __init_skb(struct sk_buff *skb)
{
	skb_reset_mac_header(skb);
	memcpy(skb_mac_header(skb), hdr, sizeof(hdr));

	/* skb_segment expects skb->data at start of payload */
	skb_pull(skb, sizeof(hdr));
	skb_reset_network_header(skb);
	skb_reset_transport_header(skb);

	/* proto is arbitrary, as long as not ETH_P_TEB or vlan */
	skb->protocol = htons(ETH_P_ATALK);
	skb_shinfo(skb)->gso_size = GSO_TEST_SIZE;
}

enum gso_test_nr {
	GSO_TEST_LINEAR,
	GSO_TEST_NO_GSO,
	GSO_TEST_FRAGS,
	GSO_TEST_FRAGS_PURE,
	GSO_TEST_GSO_PARTIAL,
	GSO_TEST_FRAG_LIST,
	GSO_TEST_FRAG_LIST_PURE,
	GSO_TEST_FRAG_LIST_NON_UNIFORM,
	GSO_TEST_FRAG_LIST_HEAD_FRAG,
	GSO_TEST_FRAG_LIST_NO_HEAD_FRAG,
	GSO_TEST_GSO_BY_FRAGS,
	GSO_TEST_RESEGMENT,
	GSO_TEST_RESEGMENT_MULTI,
	GSO_TEST_RESEGMENT_TAIL,
	GSO_TEST_RESEGMENT_ONE_MSS,
};

struct gso_test_case {
	enum gso_test_nr id;
	const char *name;

	/* input */
	unsigned int linear_len;
	unsigned int nr_frags;
	const unsigned int *frags;
	unsigned int nr_frag_skbs;
	const unsigned int *frag_skbs;
	unsigned int max_segs;
	const unsigned int *frag_skb_frags;
	unsigned int gso_type;
	/* skbs from alloc_skb() instead of build_skb(), head_frag clear */
	bool no_head_frag;

	/* output as expected */
	unsigned int nr_segs;
	const unsigned int *segs;
	const unsigned int *gso_segs;
};

static struct gso_test_case cases[] = {
	{
		.id = GSO_TEST_NO_GSO,
		.name = "no_gso",
		.linear_len = GSO_TEST_SIZE,
		.nr_segs = 1,
		.segs = (const unsigned int[]) { GSO_TEST_SIZE },
	},
	{
		.id = GSO_TEST_LINEAR,
		.name = "linear",
		.linear_len = GSO_TEST_SIZE + GSO_TEST_SIZE + 1,
		.nr_segs = 3,
		.segs = (const unsigned int[]) { GSO_TEST_SIZE, GSO_TEST_SIZE, 1 },
	},
	{
		.id = GSO_TEST_FRAGS,
		.name = "frags",
		.linear_len = GSO_TEST_SIZE,
		.nr_frags = 2,
		.frags = (const unsigned int[]) { GSO_TEST_SIZE, 1 },
		.nr_segs = 3,
		.segs = (const unsigned int[]) { GSO_TEST_SIZE, GSO_TEST_SIZE, 1 },
	},
	{
		.id = GSO_TEST_FRAGS_PURE,
		.name = "frags_pure",
		.nr_frags = 3,
		.frags = (const unsigned int[]) { GSO_TEST_SIZE, GSO_TEST_SIZE, 2 },
		.nr_segs = 3,
		.segs = (const unsigned int[]) { GSO_TEST_SIZE, GSO_TEST_SIZE, 2 },
	},
	{
		.id = GSO_TEST_GSO_PARTIAL,
		.name = "gso_partial",
		.linear_len = GSO_TEST_SIZE,
		.nr_frags = 2,
		.frags = (const unsigned int[]) { GSO_TEST_SIZE, 3 },
		.nr_segs = 2,
		.segs = (const unsigned int[]) { 2 * GSO_TEST_SIZE, 3 },
	},
	{
		/* commit 89319d3801d1: frag_list on mss boundaries */
		.id = GSO_TEST_FRAG_LIST,
		.name = "frag_list",
		.linear_len = GSO_TEST_SIZE,
		.nr_frag_skbs = 2,
		.frag_skbs = (const unsigned int[]) { GSO_TEST_SIZE, GSO_TEST_SIZE },
		.nr_segs = 3,
		.segs = (const unsigned int[]) { GSO_TEST_SIZE, GSO_TEST_SIZE, GSO_TEST_SIZE },
	},
	{
		.id = GSO_TEST_FRAG_LIST_PURE,
		.name = "frag_list_pure",
		.nr_frag_skbs = 2,
		.frag_skbs = (const unsigned int[]) { GSO_TEST_SIZE, GSO_TEST_SIZE },
		.nr_segs = 2,
		.segs = (const unsigned int[]) { GSO_TEST_SIZE, GSO_TEST_SIZE },
	},
	{
		/* commit 43170c4e0ba7: GRO of frag_list trains */
		.id = GSO_TEST_FRAG_LIST_NON_UNIFORM,
		.name = "frag_list_non_uniform",
		.linear_len = GSO_TEST_SIZE,
		.nr_frag_skbs = 4,
		.frag_skbs = (const unsigned int[]) { GSO_TEST_SIZE, 1, GSO_TEST_SIZE, 2 },
		.nr_segs = 4,
		.segs = (const unsigned int[]) { GSO_TEST_SIZE, GSO_TEST_SIZE, GSO_TEST_SIZE, 3 },
	},
	{
		/* commit 13acc94eff12: frag_list members with linear data in a
		 * page fragment, shared as a page frag of the segment
		 */
		.id = GSO_TEST_FRAG_LIST_HEAD_FRAG,
		.name = "frag_list_head_frag",
		.linear_len = 8,
		.nr_frags = 1,
		.frags = (const unsigned int[]) { 64 },
		.nr_frag_skbs = 1,
		.frag_skbs = (const unsigned int[]) { 8 },
		.frag_skb_frags = (const unsigned int[]) { 64 },
		.gso_type = SKB_GSO_DODGY,
		.nr_segs = 1,
		.segs = (const unsigned int[]) { 144 },
	},
	{
		/* commit 3dcbdb134f32: gso_size smaller than the linear data,
		 * as after bpf_skb_change_proto() grew the header, with
		 * frag_list members whose linear data is not in a page fragment
		 */
		.id = GSO_TEST_FRAG_LIST_NO_HEAD_FRAG,
		.name = "frag_list_no_head_frag",
		.linear_len = GSO_TEST_SIZE + 20,
		.nr_frag_skbs = 1,
		.frag_skbs = (const unsigned int[]) { GSO_TEST_SIZE + 20 },
		.gso_type = SKB_GSO_DODGY,
		.no_head_frag = true,
		.nr_segs = 3,
		.segs = (const unsigned int[]) { GSO_TEST_SIZE, GSO_TEST_SIZE, 40 },
	},
	{
		/* commit 3953c46c3ac7 ("sk_buff: allow segmenting based on frag sizes") and
		 * commit 90017accff61 ("sctp: Add GSO support")
		 *
		 * "there will be a cover skb with protocol headers and
		 *  children ones containing the actual segments"
		 */
		.id = GSO_TEST_GSO_BY_FRAGS,
		.name = "gso_by_frags",
		.nr_frag_skbs = 4,
		.frag_skbs = (const unsigned int[]) { 100, 200, 300, 400 },
		.nr_segs = 4,
		.segs = (const unsigned int[]) { 100, 200, 300, 400 },
	},
	{
		.id = GSO_TEST_RESEGMENT,
		.name = "resegment",
		.linear_len = GSO_TEST_SIZE,
		.nr_frags = 3,
		.frags = (const unsigned int[]) {
			GSO_TEST_SIZE, GSO_TEST_SIZE, 3,
		},
		.max_segs = 2,
		.nr_segs = 2,
		.segs = (const unsigned int[]) {
			2 * GSO_TEST_SIZE, GSO_TEST_SIZE + 3,
		},
		.gso_segs = (const unsigned int[]) { 2, 2 },
	},
	{
		.id = GSO_TEST_RESEGMENT_MULTI,
		.name = "resegment_multi",
		.linear_len = 2 * GSO_TEST_SIZE,
		.nr_frags = 4,
		.frags = (const unsigned int[]) {
			GSO_TEST_SIZE, GSO_TEST_SIZE, GSO_TEST_SIZE, 3,
		},
		.max_segs = 2,
		.nr_segs = 3,
		.segs = (const unsigned int[]) {
			2 * GSO_TEST_SIZE, 2 * GSO_TEST_SIZE, GSO_TEST_SIZE + 3,
		},
		.gso_segs = (const unsigned int[]) { 2, 2, 2 },
	},
	{
		/* The last output is not a GSO skb. */
		.id = GSO_TEST_RESEGMENT_TAIL,
		.name = "resegment_tail",
		.linear_len = GSO_TEST_SIZE,
		.nr_frags = 2,
		.frags = (const unsigned int[]) {
			GSO_TEST_SIZE, 400,
		},
		.max_segs = 2,
		.nr_segs = 2,
		.segs = (const unsigned int[]) {
			2 * GSO_TEST_SIZE, 400,
		},
		.gso_segs = (const unsigned int[]) { 2, 0 },
	},
	{
		/* max_segs of 1 is the same as no limit. */
		.id = GSO_TEST_RESEGMENT_ONE_MSS,
		.name = "resegment_one_mss",
		.linear_len = GSO_TEST_SIZE,
		.nr_frags = 3,
		.frags = (const unsigned int[]) {
			GSO_TEST_SIZE, GSO_TEST_SIZE, 3,
		},
		.max_segs = 1,
		.nr_segs = 4,
		.segs = (const unsigned int[]) {
			GSO_TEST_SIZE, GSO_TEST_SIZE, GSO_TEST_SIZE, 3,
		},
		.gso_segs = (const unsigned int[]) { 0, 0, 0, 0 },
	},
};

static void gso_test_case_to_desc(struct gso_test_case *t, char *desc)
{
	sprintf(desc, "%s", t->name);
}

KUNIT_ARRAY_PARAM(gso_test, cases, gso_test_case_to_desc);

static void gso_test_func(struct kunit *test)
{
	const int shinfo_size = SKB_DATA_ALIGN(sizeof(struct skb_shared_info));
	struct sk_buff *skb, *segs, *cur, *next, *last;
	const struct gso_test_case *tcase;
	netdev_features_t features;
	struct page *page;
	int i;

	tcase = test->param_value;

	if (tcase->no_head_frag) {
		skb = alloc_skb(sizeof(hdr) + tcase->linear_len, GFP_KERNEL);
	} else {
		page = alloc_page(GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, page);
		skb = build_skb(page_address(page), sizeof(hdr) + tcase->linear_len + shinfo_size);
	}
	KUNIT_ASSERT_NOT_NULL(test, skb);
	__skb_put(skb, sizeof(hdr) + tcase->linear_len);

	__init_skb(skb);
	skb_shinfo(skb)->gso_type = tcase->gso_type;

	if (tcase->nr_frags) {
		unsigned int pg_off = 0;

		page = alloc_page(GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, page);
		page_ref_add(page, tcase->nr_frags - 1);

		for (i = 0; i < tcase->nr_frags; i++) {
			skb_fill_page_desc(skb, i, page, pg_off, tcase->frags[i]);
			pg_off += tcase->frags[i];
		}

		KUNIT_ASSERT_LE(test, pg_off, PAGE_SIZE);

		skb->data_len = pg_off;
		skb->len += skb->data_len;
		skb->truesize += skb->data_len;
	}

	if (tcase->frag_skbs) {
		unsigned int total_size = 0, total_true_size = 0;
		struct sk_buff *frag_skb, *prev = NULL;

		for (i = 0; i < tcase->nr_frag_skbs; i++) {
			unsigned int frag_size, frag_len;

			frag_size = tcase->frag_skbs[i];
			if (tcase->no_head_frag) {
				frag_skb = alloc_skb(frag_size, GFP_KERNEL);
			} else {
				page = alloc_page(GFP_KERNEL);
				KUNIT_ASSERT_NOT_NULL(test, page);
				frag_skb = build_skb(page_address(page),
						     frag_size + shinfo_size);
			}
			KUNIT_ASSERT_NOT_NULL(test, frag_skb);
			__skb_put(frag_skb, frag_size);

			frag_len = tcase->frag_skb_frags ? tcase->frag_skb_frags[i] : 0;
			if (frag_len) {
				page = alloc_page(GFP_KERNEL);
				KUNIT_ASSERT_NOT_NULL(test, page);
				skb_fill_page_desc(frag_skb, 0, page, 0, frag_len);

				frag_skb->data_len = frag_len;
				frag_skb->len += frag_len;
				frag_skb->truesize += frag_len;
			}

			if (prev)
				prev->next = frag_skb;
			else
				skb_shinfo(skb)->frag_list = frag_skb;
			prev = frag_skb;

			total_size += frag_skb->len;
			total_true_size += frag_skb->truesize;
		}

		skb->len += total_size;
		skb->data_len += total_size;
		skb->truesize += total_true_size;

		if (tcase->id == GSO_TEST_GSO_BY_FRAGS)
			skb_shinfo(skb)->gso_size = GSO_BY_FRAGS;
	}

	features = NETIF_F_SG | NETIF_F_HW_CSUM;
	if (tcase->id == GSO_TEST_GSO_PARTIAL)
		features |= NETIF_F_GSO_PARTIAL;

	/* TODO: this should also work with SG,
	 * rather than hit BUG_ON(i >= nfrags)
	 */
	if (tcase->id == GSO_TEST_FRAG_LIST_NON_UNIFORM)
		features &= ~NETIF_F_SG;

	SKB_GSO_CB(skb)->max_segs = tcase->max_segs;
	segs = skb_segment(skb, features);
	if (IS_ERR(segs)) {
		KUNIT_FAIL(test, "segs error %pe", segs);
		goto free_gso_skb;
	} else if (!segs) {
		KUNIT_FAIL(test, "no segments");
		goto free_gso_skb;
	}

	last = segs->prev;
	for (cur = segs, i = 0; cur; cur = next, i++) {
		next = cur->next;

		if (i >= tcase->nr_segs)
			goto consume;

		KUNIT_ASSERT_EQ(test, cur->len, sizeof(hdr) + tcase->segs[i]);

		/* segs have skb->data pointing to the mac header */
		KUNIT_ASSERT_PTR_EQ(test, skb_mac_header(cur), cur->data);
		KUNIT_ASSERT_PTR_EQ(test, skb_network_header(cur), cur->data + sizeof(hdr));

		/* header was copied to all segs */
		KUNIT_ASSERT_EQ(test, memcmp(skb_mac_header(cur), hdr, sizeof(hdr)), 0);
		if (tcase->gso_segs) {
			unsigned int gso_segs = tcase->gso_segs[i];

			KUNIT_EXPECT_EQ(test, skb_shinfo(cur)->gso_segs,
					gso_segs);
			if (!gso_segs) {
				KUNIT_EXPECT_FALSE(test, skb_is_gso(cur));
			} else {
				KUNIT_EXPECT_TRUE(test, skb_is_gso(cur));
				KUNIT_EXPECT_EQ(test, skb_shinfo(cur)->gso_size,
						GSO_TEST_SIZE);
			}
		}

		/* last seg can be found through segs->prev pointer */
		if (!next)
			KUNIT_ASSERT_PTR_EQ(test, cur, last);

consume:
		consume_skb(cur);
	}

	KUNIT_ASSERT_EQ(test, i, tcase->nr_segs);

free_gso_skb:
	consume_skb(skb);
}

/* IP tunnel flags */

#include <net/ip_tunnels.h>

struct ip_tunnel_flags_test {
	const char	*name;

	const u16	*src_bits;
	const u16	*exp_bits;
	u8		src_num;
	u8		exp_num;

	__be16		exp_val;
	bool		exp_comp;
};

#define IP_TUNNEL_FLAGS_TEST(n, src, comp, eval, exp) {	\
	.name		= (n),				\
	.src_bits	= (src),			\
	.src_num	= ARRAY_SIZE(src),		\
	.exp_comp	= (comp),			\
	.exp_val	= (eval),			\
	.exp_bits	= (exp),			\
	.exp_num	= ARRAY_SIZE(exp),		\
}

/* These are __be16-compatible and can be compared as is */
static const u16 ip_tunnel_flags_1[] = {
	IP_TUNNEL_KEY_BIT,
	IP_TUNNEL_STRICT_BIT,
	IP_TUNNEL_ERSPAN_OPT_BIT,
};

/* Due to the previous flags design limitation, setting either
 * ``IP_TUNNEL_CSUM_BIT`` (on Big Endian) or ``IP_TUNNEL_DONT_FRAGMENT_BIT``
 * (on Little) also sets VTI/ISATAP bit. In the bitmap implementation, they
 * correspond to ``BIT(16)``, which is bigger than ``U16_MAX``, but still is
 * backward-compatible.
 */
#ifdef __LITTLE_ENDIAN
#define IP_TUNNEL_CONFLICT_BIT	IP_TUNNEL_DONT_FRAGMENT_BIT
#else
#define IP_TUNNEL_CONFLICT_BIT	IP_TUNNEL_CSUM_BIT
#endif

static const u16 ip_tunnel_flags_2_src[] = {
	IP_TUNNEL_CONFLICT_BIT,
};

static const u16 ip_tunnel_flags_2_exp[] = {
	IP_TUNNEL_CONFLICT_BIT,
	IP_TUNNEL_SIT_ISATAP_BIT,
};

/* Bits 17 and higher are not compatible with __be16 flags */
static const u16 ip_tunnel_flags_3_src[] = {
	IP_TUNNEL_VXLAN_OPT_BIT,
	17,
	18,
	20,
};

static const u16 ip_tunnel_flags_3_exp[] = {
	IP_TUNNEL_VXLAN_OPT_BIT,
};

static const struct ip_tunnel_flags_test ip_tunnel_flags_test[] = {
	IP_TUNNEL_FLAGS_TEST("compat", ip_tunnel_flags_1, true,
			     cpu_to_be16(BIT(IP_TUNNEL_KEY_BIT) |
					 BIT(IP_TUNNEL_STRICT_BIT) |
					 BIT(IP_TUNNEL_ERSPAN_OPT_BIT)),
			     ip_tunnel_flags_1),
	IP_TUNNEL_FLAGS_TEST("conflict", ip_tunnel_flags_2_src, true,
			     VTI_ISVTI, ip_tunnel_flags_2_exp),
	IP_TUNNEL_FLAGS_TEST("new", ip_tunnel_flags_3_src, false,
			     cpu_to_be16(BIT(IP_TUNNEL_VXLAN_OPT_BIT)),
			     ip_tunnel_flags_3_exp),
};

static void
ip_tunnel_flags_test_case_to_desc(const struct ip_tunnel_flags_test *t,
				  char *desc)
{
	strscpy(desc, t->name, KUNIT_PARAM_DESC_SIZE);
}
KUNIT_ARRAY_PARAM(ip_tunnel_flags_test, ip_tunnel_flags_test,
		  ip_tunnel_flags_test_case_to_desc);

static void ip_tunnel_flags_test_run(struct kunit *test)
{
	const struct ip_tunnel_flags_test *t = test->param_value;
	IP_TUNNEL_DECLARE_FLAGS(src) = { };
	IP_TUNNEL_DECLARE_FLAGS(exp) = { };
	IP_TUNNEL_DECLARE_FLAGS(out);

	for (u32 j = 0; j < t->src_num; j++)
		__set_bit(t->src_bits[j], src);
	for (u32 j = 0; j < t->exp_num; j++)
		__set_bit(t->exp_bits[j], exp);

	KUNIT_ASSERT_EQ(test, t->exp_comp,
			ip_tunnel_flags_is_be16_compat(src));
	KUNIT_ASSERT_EQ(test, (__force u16)t->exp_val,
			(__force u16)ip_tunnel_flags_to_be16(src));

	ip_tunnel_flags_from_be16(out, t->exp_val);
	KUNIT_ASSERT_TRUE(test, __ipt_flag_op(bitmap_equal, exp, out));
}

/* Netmem & SKB fragment refcounting */

#include <linux/etherdevice.h>
#include <linux/rhashtable.h>
#include <linux/scatterlist.h>
#include <linux/skbuff_ref.h>
#include <net/gro.h>
#include <net/inet_frag.h>
#include <net/ip.h>
#if IS_REACHABLE(CONFIG_IPV6)
#include <net/ipv6.h>
#endif
#include <net/netdev_lock.h>
#include <net/netdev_rx_queue.h>
#include <net/netmem.h>
#include <net/page_pool/helpers.h>
#include <net/page_pool/memory_provider.h>
#if IS_REACHABLE(CONFIG_STREAM_PARSER)
#include <net/strparser.h>
#endif
#include <net/tcp.h>
#include "devmem.h"
#include "netmem_priv.h"

static void netmem_ref_test_page(struct kunit *test)
{
	struct sk_buff *skb;
	netmem_ref netmem;
	struct page *page;
	int base_ref;

	page = alloc_page(GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, page);
	netmem = page_to_netmem(page);
	base_ref = page_ref_count(page);

	/* Layer 1: netmem_inc_ref / netmem_dec_ref use page non-pp refcount */
	netmem_inc_ref(netmem);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref + 1);
	netmem_dec_ref(netmem);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);

#ifdef CONFIG_PAGE_POOL
	/* Layer 2: napi_pp_get/put_page return false on non-PP page */
	KUNIT_EXPECT_FALSE(test, napi_pp_get_page(netmem));
	KUNIT_EXPECT_FALSE(test, napi_pp_put_page(netmem));
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);
#endif

	/* Layer 3: skb_netmem_ref / unref fall back to non-pp on non-PP page */
	skb_netmem_ref(netmem, false);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref + 1);
	skb_netmem_unref(netmem, false);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);

	skb_netmem_ref(netmem, true);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref + 1);
	skb_netmem_unref(netmem, true);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);

	/* Layer 4: skb_frag_ref / skb_frag_unref on non-PP page */
	skb = alloc_skb(64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb_fill_netmem_desc(skb, 0, netmem, 0, 64);

	skb->pp_recycle = 1;
	skb_frag_ref(skb, 0);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref + 1);
	skb_frag_unref(skb, 0);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);

	skb_shinfo(skb)->nr_frags = 0;
	consume_skb(skb);
	__free_page(page);
}

#ifdef CONFIG_PAGE_POOL
static void netmem_ref_test_pp_page(struct kunit *test)
{
	struct page_pool_params pp_params = {
		.order = 0,
		.pool_size = 4,
		.nid = NUMA_NO_NODE,
	};
	struct page_pool *pool;
	struct sk_buff *skb, *copy, *clone, *split;
	netmem_ref netmem;
	struct page *page;
	long base_pp_ref;
	int base_ref;

	pool = page_pool_create(&pp_params);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, pool);

	page = page_pool_dev_alloc_pages(pool);
	KUNIT_ASSERT_NOT_NULL(test, page);
	netmem = page_to_netmem(page);
	base_ref = page_ref_count(page);
	base_pp_ref = atomic_long_read(&page->pp_ref_count);

	/* Layer 1: netmem_inc/dec_ref always use non-pp refcount */
	netmem_inc_ref(netmem);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref + 1);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref);
	netmem_dec_ref(netmem);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);

	/* Layer 2: napi_pp_get/put_page use pp_ref_count */
	KUNIT_EXPECT_TRUE(test, napi_pp_get_page(netmem));
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref + 1);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);
	KUNIT_EXPECT_TRUE(test, napi_pp_put_page(netmem));
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref);

	/* Layer 3: skb_netmem_ref / unref obey recycle flag */
	skb_netmem_ref(netmem, false);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref + 1);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref);
	skb_netmem_unref(netmem, false);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);

	skb_netmem_ref(netmem, true);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref + 1);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);
	skb_netmem_unref(netmem, true);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref);

	/* Layer 4: skb_frag_ref / skb_frag_unref match on pp_recycle=1 & 0 */
	skb = alloc_skb(64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb_fill_netmem_desc(skb, 0, netmem, 0, 64);
	skb->len = 64;
	skb->data_len = 64;

	skb->pp_recycle = 1;
	skb_frag_ref(skb, 0);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref + 1);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);
	skb_frag_unref(skb, 0);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref);

	/* pskb_copy on pp_recycle=1 skb propagates pp_recycle & pp_ref_count */
	copy = pskb_copy(skb, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, copy);
	KUNIT_EXPECT_TRUE(test, copy->pp_recycle);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref + 1);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);
	consume_skb(copy);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref);

	/* skb_zerocopy on pp_recycle=1 skb propagates pp_ref_count */
	copy = alloc_skb(0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, copy);
	skb_put(copy, skb_tailroom(copy));
	skb->head_frag = 1;
	KUNIT_ASSERT_EQ(test, skb_zerocopy(copy, skb, skb->len, 0), 0);
	skb->head_frag = 0;
	KUNIT_EXPECT_TRUE(test, copy->pp_recycle);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref + 1);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);
	consume_skb(copy);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref);

	/* skb_clone + pskb_expand_head preserves pp_recycle and pp_ref_count */
	clone = skb_clone(skb, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, clone);
	KUNIT_ASSERT_EQ(test, pskb_expand_head(clone, 32, 0, GFP_KERNEL), 0);
	KUNIT_EXPECT_TRUE(test, clone->pp_recycle);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref + 1);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);
	consume_skb(clone);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref);

	/* skb_split inside linear header & inside nonlinear page_pool frags */
	skb_shinfo(skb)->nr_frags = 0;
	skb->len = 0;
	skb->data_len = 0;
	skb_reset_tail_pointer(skb);
	skb_put(skb, 32);
	skb_fill_netmem_desc(skb, 0, netmem, 0, 64);
	skb->len += 64;
	skb->data_len = 64;
	split = alloc_skb(32, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, split);
	skb_split(skb, split, 16);
	KUNIT_EXPECT_TRUE(test, split->pp_recycle);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);
	skb_shinfo(split)->nr_frags = 0;
	consume_skb(split);
	skb->len = 0;
	skb->data_len = 0;
	skb_reset_tail_pointer(skb);
	skb_fill_netmem_desc(skb, 0, netmem, 0, 64);
	skb->len = 64;
	skb->data_len = 64;

	split = alloc_skb(0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, split);
	skb_split(skb, split, 32);
	KUNIT_EXPECT_TRUE(test, split->pp_recycle);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref + 1);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);
	consume_skb(split);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref);

	/* skb_segment on pp_recycle=1 skb propagates pp_recycle to segments */
	skb->protocol = htons(ETH_P_IP);
	skb_reset_mac_header(skb);
	skb_reset_network_header(skb);
	skb_shinfo(skb)->gso_size = 16;
	split = skb_segment(skb, NETIF_F_SG | NETIF_F_HW_CSUM);
	KUNIT_ASSERT_FALSE(test, IS_ERR_OR_NULL(split));
	KUNIT_EXPECT_TRUE(test, split->pp_recycle);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref + 2);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);
	kfree_skb_list(split);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref);

	/* skb_shift balances pp_ref_count across split, partial coalesce,
	 * multi-frag coalesce + partial next-frag shift, and full merge.
	 */
	skb_fill_netmem_desc(skb, 0, netmem, 0, 32);
	skb_fill_netmem_desc(skb, 1, netmem, 64, 32);
	page_pool_ref_page(page);
	skb->len = 64;
	skb->data_len = 64;
	split = alloc_skb(0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, split);
	split->pp_recycle = 1;
	KUNIT_EXPECT_EQ(test, skb_shift(split, skb, 16), 16);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref + 2);
	KUNIT_EXPECT_EQ(test, skb_shift(split, skb, 8), 8);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref + 2);
	KUNIT_EXPECT_EQ(test, skb_shift(split, skb, 24), 24);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref + 2);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);
	KUNIT_EXPECT_EQ(test, skb_shift(split, skb, 16), 16);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref + 1);
	skb_shinfo(split)->nr_frags = 0;
	consume_skb(split);
	page_pool_put_full_page(pool, page, false);
	skb_fill_netmem_desc(skb, 0, netmem, 0, 64);
	skb->len = 64;
	skb->data_len = 64;

	skb->pp_recycle = 0;
	skb_frag_ref(skb, 0);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref + 1);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref);
	skb_frag_unref(skb, 0);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);

	skb_shinfo(skb)->nr_frags = 0;
	consume_skb(skb);
	page_pool_put_full_page(pool, page, false);
	page_pool_destroy(pool);

	/* Order-1 compound page_pool page: tail netmem resolves to head &
	 * build_skb(head_frag=1, pp_recycle=1) skb_zerocopy uses pp_ref_count.
	 */
	pp_params.order = 1;
	pool = page_pool_create(&pp_params);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, pool);
	page = page_pool_dev_alloc_pages(pool);
	KUNIT_ASSERT_NOT_NULL(test, page);
	base_ref = page_ref_count(page);
	base_pp_ref = atomic_long_read(&page->pp_ref_count);

	netmem = page_to_netmem(page + 1);
	KUNIT_EXPECT_TRUE(test, napi_pp_get_page(netmem));
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref + 1);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);
	KUNIT_EXPECT_TRUE(test, napi_pp_put_page(netmem));
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref);

	skb = build_skb(page_address(page), PAGE_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb->pp_recycle = 1;
	skb_put(skb, 64);
	page_pool_ref_page(page);

	copy = alloc_skb(0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, copy);
	skb_put(copy, skb_tailroom(copy));
	KUNIT_ASSERT_EQ(test, skb_zerocopy(copy, skb, skb->len, 0), 0);
	KUNIT_EXPECT_TRUE(test, copy->pp_recycle);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref + 2);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);
	consume_skb(copy);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref + 1);
	consume_skb(skb);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref);

	page_pool_put_full_page(pool, page, false);
	page_pool_destroy(pool);
}
#endif

#if defined(CONFIG_PAGE_POOL) && defined(CONFIG_NET_DEVMEM)
static struct net_devmem_dmabuf_binding binding;

static void dummy_percpu_ref_release(struct percpu_ref *ref)
{
}

static void netmem_ref_test_net_iov(struct kunit *test)
{
	struct page_pool_params pp_params = {
		.order = 0,
		.pool_size = 4,
		.nid = NUMA_NO_NODE,
	};
	struct sk_buff *skb, *clone, *copy;
	struct page_pool *pool;
	struct net_iov niov = {};
	netmem_ref netmem;
	long base_ref;
	int err;

	memset(&binding, 0, sizeof(binding));
	err = percpu_ref_init(&binding.ref, dummy_percpu_ref_release,
			      PERCPU_REF_INIT_ATOMIC, GFP_KERNEL);
	KUNIT_ASSERT_EQ(test, err, 0);

	net_iov_init(&niov, &binding.area, NET_IOV_DMABUF);
	netmem = net_iov_to_netmem(&niov);
	base_ref = atomic_long_read(&binding.ref.data->count);

	/* Non-PP net_iov: net_iov_inc/dec_ref & netmem_inc/dec_ref */
	net_iov_inc_ref(&niov);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&binding.ref.data->count),
			base_ref + 1);
	net_iov_dec_ref(&niov);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&binding.ref.data->count),
			base_ref);

	KUNIT_EXPECT_FALSE(test, napi_pp_get_page(netmem));
	KUNIT_EXPECT_FALSE(test, napi_pp_put_page(netmem));

	skb_netmem_ref(netmem, true);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&binding.ref.data->count),
			base_ref + 1);
	skb_netmem_unref(netmem, true);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&binding.ref.data->count),
			base_ref);

	/* Attach net_iov to a page_pool to test PP net_iov behavior */
	pool = page_pool_create(&pp_params);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, pool);
	netmem_set_pp(netmem, pool);
	netmem_or_pp_magic(netmem, PP_SIGNATURE);
	atomic_long_set(&niov.desc.pp_ref_count, 2);

	/* Layer 0 & 1: net_iov/netmem_inc_ref grab non-pp ref on PP */
	net_iov_inc_ref(&niov);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&binding.ref.data->count),
			base_ref + 1);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 2L);
	net_iov_dec_ref(&niov);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&binding.ref.data->count),
			base_ref);

	/* Layer 2: napi_pp_get/put_page use pp_ref_count */
	KUNIT_EXPECT_TRUE(test, napi_pp_get_page(netmem));
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 3L);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&binding.ref.data->count),
			base_ref);
	KUNIT_EXPECT_TRUE(test, napi_pp_put_page(netmem));
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 2L);

	/* Layer 4: skb_frag_ref / skb_frag_unref on PP net_iov */
	skb = alloc_skb(64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb_fill_netmem_desc(skb, 0, netmem, 0, 64);
	skb->len = 64;
	skb->data_len = 64;

	skb->pp_recycle = 1;
	skb_frag_ref(skb, 0);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 3L);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&binding.ref.data->count),
			base_ref);
	skb_frag_unref(skb, 0);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 2L);

	/* pskb_copy on pp_recycle=1 net_iov skb keeps pp_ref_count */
	copy = pskb_copy(skb, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, copy);
	KUNIT_EXPECT_TRUE(test, copy->pp_recycle);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 3L);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&binding.ref.data->count),
			base_ref);
	consume_skb(copy);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 2L);

	/* skb_zerocopy on pp_recycle=1 net_iov skb keeps pp_ref_count */
	copy = alloc_skb(0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, copy);
	skb_put(copy, skb_tailroom(copy));
	skb->head_frag = 1;
	skb->unreadable = 1;
	KUNIT_ASSERT_EQ(test, skb_zerocopy(copy, skb, skb->len, 0), 0);
	skb->head_frag = 0;
	KUNIT_EXPECT_TRUE(test, copy->pp_recycle);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 3L);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&binding.ref.data->count),
			base_ref);
	consume_skb(copy);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 2L);

	/* skb_shift balances pp_ref_count on split and merge */
	copy = alloc_skb(0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, copy);
	copy->pp_recycle = 1;
	KUNIT_EXPECT_EQ(test, skb_shift(copy, skb, 16), 16);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 3L);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&binding.ref.data->count),
			base_ref);
	KUNIT_EXPECT_EQ(test, skb_shift(copy, skb, 48), 48);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 2L);
	skb_shinfo(copy)->nr_frags = 0;
	consume_skb(copy);
	skb_fill_netmem_desc(skb, 0, netmem, 0, 64);
	skb->len = 64;
	skb->data_len = 64;

	/* Uncloning a cloned pp_recycle=1 net_iov skb keeps pp_ref_count */
	clone = skb_clone(skb, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, clone);
	KUNIT_ASSERT_EQ(test, pskb_expand_head(skb, 32, 0, GFP_KERNEL), 0);
	KUNIT_EXPECT_TRUE(test, skb->pp_recycle);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 3L);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&binding.ref.data->count),
			base_ref);
	consume_skb(clone);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 2L);

	skb->pp_recycle = 0;
	skb_frag_ref(skb, 0);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&binding.ref.data->count),
			base_ref + 1);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 2L);
	skb_frag_unref(skb, 0);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&binding.ref.data->count),
			base_ref);

	skb_shinfo(skb)->nr_frags = 0;
	consume_skb(skb);
	netmem_clear_pp_magic(netmem);
	netmem_set_pp(netmem, NULL);
	page_pool_destroy(pool);
	percpu_ref_exit(&binding.ref);
}

static void netmem_ref_test_release_data(struct kunit *test)
{
	struct page_pool_params pp_params = {
		.order = 0,
		.pool_size = 4,
		.nid = NUMA_NO_NODE,
	};
	struct sk_buff *skb, *clone1, *clone2, *ext;
	struct net_iov niov = {};
	struct page_pool *pool;
	struct page *page;
	netmem_ref netmem;
	long base_pp_ref;
	int base_ref;
	int i;

	memset(&binding, 0, sizeof(binding));
	pool = page_pool_create(&pp_params);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pool));
	page = page_pool_dev_alloc_pages(pool);
	KUNIT_ASSERT_NOT_NULL(test, page);
	netmem = page_to_netmem(page);
	page_pool_ref_netmem(netmem);

	/* 3-way clone chain: only last clone drops pp_ref_count */
	skb = alloc_skb(64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb_put(skb, 32);
	skb->pp_recycle = 1;
	skb_fill_netmem_desc(skb, 0, netmem, 0, 64);
	skb->len += 64;
	skb->data_len = 64;
	base_ref = page_ref_count(page);
	base_pp_ref = atomic_long_read(&page->pp_ref_count);

	page_pool_ref_netmem(netmem);
	clone1 = skb_clone(skb, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, clone1);
	clone2 = skb_clone(clone1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, clone2);

	/* Freeing head skb first leaves clone1/clone2 pp_recycle=1 intact */
	consume_skb(skb);
	KUNIT_EXPECT_TRUE(test, clone1->pp_recycle);
	KUNIT_EXPECT_TRUE(test, clone2->pp_recycle);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref + 1);
	consume_skb(clone2);
	KUNIT_EXPECT_TRUE(test, clone1->pp_recycle);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref + 1);
	consume_skb(clone1);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref);

	/* All 4 combinations of (unclone skb vs clone) x (free order) */
	for (i = 0; i < 4; i++) {
		skb = alloc_skb(64, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, skb);
		skb_put(skb, 32);
		skb->pp_recycle = 1;
		skb_fill_netmem_desc(skb, 0, netmem, 0, 64);
		skb->len += 64;
		skb->data_len = 64;
		page_pool_ref_netmem(netmem);

		clone1 = skb_clone(skb, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, clone1);
		KUNIT_ASSERT_EQ(test,
				pskb_expand_head((i & 1) ? clone1 : skb,
						 32, 0, GFP_KERNEL), 0);
		KUNIT_EXPECT_TRUE(test, skb->pp_recycle);
		KUNIT_EXPECT_TRUE(test, clone1->pp_recycle);
		KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
				base_pp_ref + 2);
		KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);

		if (i & 2) {
			consume_skb(clone1);
			KUNIT_EXPECT_EQ(test,
					atomic_long_read(&page->pp_ref_count),
					base_pp_ref + 1);
			consume_skb(skb);
		} else {
			consume_skb(skb);
			KUNIT_EXPECT_EQ(test,
					atomic_long_read(&page->pp_ref_count),
					base_pp_ref + 1);
			consume_skb(clone1);
		}
		KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
				base_pp_ref);
		KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);
	}

	/* pskb_extract carving inside header & inside nonlinear frags */
	skb = alloc_skb(64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb_put(skb, 32);
	skb->pp_recycle = 1;
	skb_fill_netmem_desc(skb, 0, netmem, 0, 64);
	skb->len += 64;
	skb->data_len = 64;
	page_pool_ref_netmem(netmem);

	/* Carve inside header keeping frag -> pp_ref_count +1 until free */
	ext = pskb_extract(skb, 16, skb->len - 16, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ext);
	KUNIT_EXPECT_TRUE(test, ext->pp_recycle);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref + 2);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);
	consume_skb(ext);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref + 1);

	/* Carve + trim + skb_condense ref/unrefs pp_ref_count cleanly */
	ext = pskb_extract(skb, 16, 48, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ext);
	KUNIT_EXPECT_TRUE(test, ext->pp_recycle);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref + 1);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);
	consume_skb(ext);

	/* Carve inside nonlinear keeping frag -> pp_ref_count +1 until free */
	ext = pskb_extract(skb, 48, skb->len - 48, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ext);
	KUNIT_EXPECT_TRUE(test, ext->pp_recycle);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref + 2);
	KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);
	consume_skb(ext);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref + 1);

	/* skb_morph drops old skb data via skb_release_data */
	page_pool_ref_netmem(netmem);
	clone1 = alloc_skb(64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, clone1);
	clone1->pp_recycle = 1;
	skb_fill_netmem_desc(clone1, 0, netmem, 0, 64);
	clone1->len = 64;
	clone1->data_len = 64;
	skb_morph(clone1, skb);
	KUNIT_EXPECT_TRUE(test, clone1->pp_recycle);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
			base_pp_ref + 1);
	consume_skb(clone1);
	kfree_skb(skb);
	page_pool_put_full_page(pool, page, false);
	page_pool_put_full_page(pool, page, false);

	/* Also verify pskb_extract on page_pool net_iov */
	KUNIT_ASSERT_EQ(test,
			percpu_ref_init(&binding.ref, dummy_percpu_ref_release,
					PERCPU_REF_INIT_ATOMIC, GFP_KERNEL),
			0);
	net_iov_init(&niov, &binding.area, NET_IOV_DMABUF);
	netmem = net_iov_to_netmem(&niov);
	netmem_set_pp(netmem, pool);
	netmem_or_pp_magic(netmem, PP_SIGNATURE);
	atomic_long_set(&niov.desc.pp_ref_count, 2);

	skb = alloc_skb(64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb_put(skb, 32);
	skb->pp_recycle = 1;
	skb_fill_netmem_desc(skb, 0, netmem, 0, 64);
	skb->len += 64;
	skb->data_len = 64;

	ext = pskb_extract(skb, 48, skb->len - 48, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ext);
	KUNIT_EXPECT_TRUE(test, ext->pp_recycle);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 3L);
	consume_skb(ext);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 2L);

	skb_shinfo(skb)->nr_frags = 0;
	consume_skb(skb);
	netmem_clear_pp_magic(netmem);
	netmem_set_pp(netmem, NULL);
	page_pool_destroy(pool);
	percpu_ref_exit(&binding.ref);
}

static void netmem_ref_test_skb_segment(struct kunit *test)
{
	struct page_pool_params pp_params = {
		.order = 0,
		.pool_size = 4,
		.nid = NUMA_NO_NODE,
	};
	struct ubuf_info uarg = {
		.flags = SKBFL_ZEROCOPY_ENABLE,
	};
	struct sk_buff *head, *list, *segs, *seg;
	struct net_iov niov = {};
	struct page *pp_page, *reg_page;
	netmem_ref pp_nm, niov_nm;
	struct page_pool *pool;
	long base_pp_ref, base_iov_ref;
	int base_pp_page_ref, base_reg_ref;

	memset(&binding, 0, sizeof(binding));
	pool = page_pool_create(&pp_params);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pool));
	pp_page = page_pool_dev_alloc_pages(pool);
	KUNIT_ASSERT_NOT_NULL(test, pp_page);
	pp_nm = page_to_netmem(pp_page);
	page_pool_ref_netmem(pp_nm);
	reg_page = alloc_page(GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, reg_page);

	KUNIT_ASSERT_EQ(test,
			percpu_ref_init(&binding.ref, dummy_percpu_ref_release,
					PERCPU_REF_INIT_ATOMIC, GFP_KERNEL),
			0);
	net_iov_init(&niov, &binding.area, NET_IOV_DMABUF);
	niov_nm = net_iov_to_netmem(&niov);
	netmem_set_pp(niov_nm, pool);
	netmem_or_pp_magic(niov_nm, PP_SIGNATURE);
	atomic_long_set(&niov.desc.pp_ref_count, 2);

	base_pp_ref = atomic_long_read(&pp_page->pp_ref_count);
	base_pp_page_ref = page_ref_count(pp_page);
	base_reg_ref = page_ref_count(reg_page);
	base_iov_ref = atomic_long_read(&binding.ref.data->count);

	/* 1. Single GSO skb with page_pool net_iov frags */
	head = alloc_skb(64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, head);
	head->pp_recycle = 1;
	head->protocol = htons(ETH_P_IP);
	skb_reset_mac_header(head);
	skb_reset_network_header(head);
	skb_fill_netmem_desc(head, 0, niov_nm, 0, 64);
	head->len = 64;
	head->data_len = 64;
	skb_shinfo(head)->gso_size = 16;

	segs = skb_segment(head, NETIF_F_SG | NETIF_F_HW_CSUM);
	KUNIT_ASSERT_FALSE(test, IS_ERR_OR_NULL(segs));
	for (seg = segs; seg; seg = seg->next)
		KUNIT_EXPECT_TRUE(test, seg->pp_recycle);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 6L);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&binding.ref.data->count),
			base_iov_ref);
	kfree_skb_list(segs);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 2L);
	skb_shinfo(head)->nr_frags = 0;
	consume_skb(head);

	/* 2. GRO frag_list fast path (skb_clone of pp_recycle=1 list_skb) */
	head = alloc_skb(64, GFP_KERNEL);
	list = alloc_skb(64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, head);
	KUNIT_ASSERT_NOT_NULL(test, list);
	head->pp_recycle = 1;
	list->pp_recycle = 1;
	head->protocol = htons(ETH_P_IP);
	skb_reset_mac_header(head);
	skb_reset_network_header(head);
	skb_put(head, 16);
	skb_fill_netmem_desc(head, 0, pp_nm, 0, 16);
	head->len += 16;
	head->data_len = 16;
	page_pool_ref_netmem(pp_nm);

	skb_put(list, 16);
	skb_fill_netmem_desc(list, 0, pp_nm, 16, 16);
	list->len += 16;
	list->data_len = 16;
	page_pool_ref_netmem(pp_nm);

	skb_shinfo(head)->frag_list = list;
	head->len += list->len;
	head->data_len += list->len;
	skb_shinfo(head)->gso_size = 32;

	segs = skb_segment(head, NETIF_F_SG | NETIF_F_HW_CSUM);
	KUNIT_ASSERT_FALSE(test, IS_ERR_OR_NULL(segs));
	for (seg = segs; seg; seg = seg->next)
		KUNIT_EXPECT_TRUE(test, seg->pp_recycle);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&pp_page->pp_ref_count),
			base_pp_ref + 4);
	KUNIT_EXPECT_EQ(test, page_ref_count(pp_page), base_pp_page_ref);
	kfree_skb_list(segs);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&pp_page->pp_ref_count),
			base_pp_ref + 2);
	consume_skb(head);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&pp_page->pp_ref_count),
			base_pp_ref);

	/* 3. Mixed GRO frag_list (head pp_recycle=1 + list pp_recycle=0):
	 * straddling segment linearizes its pp_recycle=1 prefix before
	 * attaching the pp_recycle=0 frag so no nskb mixes incompatible
	 * fragment refcount types; non-straddling segments stay zero-copy SG.
	 */
	head = alloc_skb(64, GFP_KERNEL);
	list = alloc_skb(0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, head);
	KUNIT_ASSERT_NOT_NULL(test, list);
	head->pp_recycle = 1;
	list->pp_recycle = 0;
	head->protocol = htons(ETH_P_IP);
	skb_reset_mac_header(head);
	skb_reset_network_header(head);
	skb_fill_netmem_desc(head, 0, pp_nm, 0, 24);
	head->len = 24;
	head->data_len = 24;
	page_pool_ref_netmem(pp_nm);

	skb_fill_page_desc(list, 0, reg_page, 0, 24);
	get_page(reg_page);
	list->len = 24;
	list->data_len = 24;

	skb_shinfo(head)->frag_list = list;
	head->len += list->len;
	head->data_len += list->len;
	skb_shinfo(head)->gso_size = 16;

	segs = skb_segment(head, NETIF_F_SG | NETIF_F_HW_CSUM);
	KUNIT_ASSERT_FALSE(test, IS_ERR_OR_NULL(segs));
	KUNIT_EXPECT_TRUE(test, segs->pp_recycle);
	KUNIT_EXPECT_FALSE(test, segs->next->pp_recycle);
	KUNIT_EXPECT_FALSE(test, segs->next->next->pp_recycle);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&pp_page->pp_ref_count),
			base_pp_ref + 2);
	KUNIT_EXPECT_EQ(test, page_ref_count(pp_page), base_pp_page_ref);
	KUNIT_EXPECT_EQ(test, page_ref_count(reg_page), base_reg_ref + 3);
	kfree_skb_list(segs);
	consume_skb(head);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&pp_page->pp_ref_count),
			base_pp_ref);
	KUNIT_EXPECT_EQ(test, page_ref_count(pp_page), base_pp_page_ref);
	KUNIT_EXPECT_EQ(test, page_ref_count(reg_page), base_reg_ref);

	/* 4. Reverse mixed frag_list (head pp_recycle=0 + list pp_recycle=1):
	 * Crossing from pp_recycle=0 head into pp_recycle=1 list_skb must not
	 * elevate page_ref_count(pp_page) instead of pp_ref_count.
	 */
	head = alloc_skb(64, GFP_KERNEL);
	list = alloc_skb(0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, head);
	KUNIT_ASSERT_NOT_NULL(test, list);
	head->pp_recycle = 0;
	list->pp_recycle = 1;
	head->protocol = htons(ETH_P_IP);
	skb_reset_mac_header(head);
	skb_reset_network_header(head);
	skb_fill_page_desc(head, 0, reg_page, 0, 24);
	get_page(reg_page);
	head->len = 24;
	head->data_len = 24;

	skb_fill_netmem_desc(list, 0, pp_nm, 0, 24);
	page_pool_ref_netmem(pp_nm);
	list->len = 24;
	list->data_len = 24;

	skb_shinfo(head)->frag_list = list;
	head->len += list->len;
	head->data_len += list->len;
	skb_shinfo(head)->gso_size = 16;

	segs = skb_segment(head, NETIF_F_SG | NETIF_F_HW_CSUM);
	KUNIT_ASSERT_FALSE(test, IS_ERR_OR_NULL(segs));
	KUNIT_EXPECT_FALSE(test, segs->pp_recycle);
	KUNIT_EXPECT_TRUE(test, segs->next->pp_recycle);
	KUNIT_EXPECT_TRUE(test, segs->next->next->pp_recycle);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&pp_page->pp_ref_count),
			base_pp_ref + 3);
	KUNIT_EXPECT_EQ(test, page_ref_count(pp_page), base_pp_page_ref);
	KUNIT_EXPECT_EQ(test, page_ref_count(reg_page), base_reg_ref + 2);
	kfree_skb_list(segs);
	consume_skb(head);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&pp_page->pp_ref_count),
			base_pp_ref);
	KUNIT_EXPECT_EQ(test, page_ref_count(pp_page), base_pp_page_ref);
	KUNIT_EXPECT_EQ(test, page_ref_count(reg_page), base_reg_ref);

	/* 5. Linear head_skb (nr_frags=0) + mixed pp_recycle frag_list where
	 * member A has linear + frag (pp_recycle=1) and tail member B has
	 * linear len == skb_headlen(A) (pp_recycle=0): keeps SG clone path
	 * synchronized without hitting BUG_ON(i >= nfrags).
	 */
	head = alloc_skb(64, GFP_KERNEL);
	list = alloc_skb(64, GFP_KERNEL);
	seg = alloc_skb(64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, head);
	KUNIT_ASSERT_NOT_NULL(test, list);
	KUNIT_ASSERT_NOT_NULL(test, seg);
	head->pp_recycle = 0;
	list->pp_recycle = 1;
	seg->pp_recycle = 0;
	head->protocol = htons(ETH_P_IP);
	skb_reset_mac_header(head);
	skb_reset_network_header(head);
	skb_put(head, 32);
	skb_put(list, 8);
	skb_fill_netmem_desc(list, 0, pp_nm, 0, 24);
	page_pool_ref_netmem(pp_nm);
	list->len += 24;
	list->data_len = 24;
	skb_put(seg, 8);
	list->next = seg;
	skb_shinfo(head)->frag_list = list;
	head->len += list->len + seg->len;
	head->data_len = list->len + seg->len;
	skb_shinfo(head)->gso_size = 32;

	segs = skb_segment(head, NETIF_F_SG | NETIF_F_HW_CSUM);
	KUNIT_ASSERT_FALSE(test, IS_ERR_OR_NULL(segs));
	KUNIT_EXPECT_FALSE(test, segs->pp_recycle);
	KUNIT_EXPECT_TRUE(test, segs->next->pp_recycle);
	KUNIT_EXPECT_FALSE(test, segs->next->next->pp_recycle);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&pp_page->pp_ref_count),
			base_pp_ref + 2);
	KUNIT_EXPECT_EQ(test, page_ref_count(pp_page), base_pp_page_ref);
	kfree_skb_list(segs);
	consume_skb(head);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&pp_page->pp_ref_count),
			base_pp_ref);

	/* 6. skb_zerocopy -EFAULT rollback when from->head_frag (pp_page) is
	 * followed by unreadable net_iov frag drops pp_ref_count via
	 * skb_frag_unref(to, 0).
	 */
	head = build_skb(page_address(pp_page), PAGE_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, head);
	head->pp_recycle = 1;
	skb_put(head, 32);
	page_pool_ref_netmem(pp_nm);
	skb_fill_netmem_desc(head, 0, niov_nm, 0, 32);
	napi_pp_get_page(niov_nm);
	head->len += 32;
	head->data_len += 32;

	seg = alloc_skb(0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, seg);
	skb_put(seg, skb_tailroom(seg));
	KUNIT_EXPECT_EQ(test, skb_zerocopy(seg, head, head->len, 0), -EFAULT);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&pp_page->pp_ref_count),
			base_pp_ref + 1);
	skb_shinfo(seg)->nr_frags = 0;
	consume_skb(seg);
	consume_skb(head);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&pp_page->pp_ref_count),
			base_pp_ref);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 2L);

	/* 7. skb_zerocopy -ENOMEM rollback when skb_orphan_frags() fails on
	 * shared zerocopy skb drops pp_ref_count via skb_frag_unref(to, 0).
	 */
	head = build_skb(page_address(pp_page), PAGE_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, head);
	head->pp_recycle = 1;
	skb_put(head, 32);
	page_pool_ref_netmem(pp_nm);
	skb_zcopy_init(head, &uarg);
	skb_get(head);

	seg = alloc_skb(0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, seg);
	skb_put(seg, skb_tailroom(seg));
	KUNIT_EXPECT_EQ(test, skb_zerocopy(seg, head, head->len, 0), -ENOMEM);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&pp_page->pp_ref_count),
			base_pp_ref + 1);
	KUNIT_EXPECT_EQ(test, page_ref_count(pp_page), base_pp_page_ref);
	skb_shinfo(seg)->nr_frags = 0;
	consume_skb(seg);
	consume_skb(head);
	skb_shinfo(head)->flags &= ~SKBFL_ZEROCOPY_ENABLE;
	consume_skb(head);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&pp_page->pp_ref_count),
			base_pp_ref);

	page_pool_put_full_page(pool, pp_page, false);
	page_pool_put_full_page(pool, pp_page, false);
	__free_page(reg_page);
	netmem_clear_pp_magic(niov_nm);
	netmem_set_pp(niov_nm, NULL);
	page_pool_destroy(pool);
	percpu_ref_exit(&binding.ref);
}

static void netmem_ref_test_try_coalesce(struct kunit *test)
{
	struct page_pool_params pp_params = {
		.order = 0,
		.pool_size = 4,
		.nid = NUMA_NO_NODE,
	};
	struct sk_buff *to, *from, *clone;
	struct net_iov niov = {};
	struct page *pp_page, *reg_page;
	netmem_ref pp_nm, niov_nm;
	struct page_pool *pool;
	long base_pp_ref, base_iov_ref;
	int base_pp_page_ref, base_reg_ref;
	bool fragstolen;
	int delta;

	memset(&binding, 0, sizeof(binding));
	pool = page_pool_create(&pp_params);
	KUNIT_ASSERT_FALSE(test, IS_ERR(pool));
	pp_page = page_pool_dev_alloc_pages(pool);
	KUNIT_ASSERT_NOT_NULL(test, pp_page);
	pp_nm = page_to_netmem(pp_page);
	page_pool_ref_netmem(pp_nm);

	reg_page = alloc_page(GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, reg_page);

	KUNIT_ASSERT_EQ(test,
			percpu_ref_init(&binding.ref, dummy_percpu_ref_release,
					PERCPU_REF_INIT_ATOMIC, GFP_KERNEL),
			0);
	net_iov_init(&niov, &binding.area, NET_IOV_DMABUF);
	niov_nm = net_iov_to_netmem(&niov);
	netmem_set_pp(niov_nm, pool);
	netmem_or_pp_magic(niov_nm, PP_SIGNATURE);
	atomic_long_set(&niov.desc.pp_ref_count, 2);

	base_pp_ref = atomic_long_read(&pp_page->pp_ref_count);
	base_pp_page_ref = page_ref_count(pp_page);
	base_reg_ref = page_ref_count(reg_page);
	base_iov_ref = atomic_long_read(&binding.ref.data->count);

	/* 1. Uncloned pp_recycle=1 from: frags stolen without extra ref */
	to = alloc_skb(0, GFP_KERNEL);
	from = alloc_skb(0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, to);
	KUNIT_ASSERT_NOT_NULL(test, from);
	skb_put(to, skb_tailroom(to));
	to->pp_recycle = 1;
	from->pp_recycle = 1;
	skb_add_rx_frag(from, 0, pp_page, 0, 64, PAGE_SIZE);
	page_pool_ref_netmem(pp_nm);
	KUNIT_EXPECT_TRUE(test, skb_try_coalesce(to, from, &fragstolen,
						 &delta));
	KUNIT_EXPECT_EQ(test, skb_shinfo(from)->nr_frags, 0);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&pp_page->pp_ref_count),
			base_pp_ref + 1);
	consume_skb(from);
	consume_skb(to);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&pp_page->pp_ref_count),
			base_pp_ref);

	/* 2. Cloned pp_recycle=1 from (pp_page + non-PP reg_page fallback):
	 * skb_frag_ref(from, i) increments pp_ref_count for pp_page and
	 * page_ref_count for reg_page.
	 */
	to = alloc_skb(0, GFP_KERNEL);
	from = alloc_skb(0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, to);
	KUNIT_ASSERT_NOT_NULL(test, from);
	skb_put(to, skb_tailroom(to));
	to->pp_recycle = 1;
	from->pp_recycle = 1;
	skb_add_rx_frag(from, 0, pp_page, 0, 32, PAGE_SIZE);
	page_pool_ref_netmem(pp_nm);
	skb_add_rx_frag(from, 1, reg_page, 0, 32, PAGE_SIZE);
	get_page(reg_page);

	clone = skb_clone(from, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, clone);
	KUNIT_EXPECT_TRUE(test, skb_try_coalesce(to, from, &fragstolen,
						 &delta));
	KUNIT_EXPECT_EQ(test, atomic_long_read(&pp_page->pp_ref_count),
			base_pp_ref + 2);
	KUNIT_EXPECT_EQ(test, page_ref_count(pp_page), base_pp_page_ref);
	KUNIT_EXPECT_EQ(test, page_ref_count(reg_page), base_reg_ref + 2);
	consume_skb(from);
	consume_skb(clone);
	consume_skb(to);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&pp_page->pp_ref_count),
			base_pp_ref);
	KUNIT_EXPECT_EQ(test, page_ref_count(pp_page), base_pp_page_ref);
	KUNIT_EXPECT_EQ(test, page_ref_count(reg_page), base_reg_ref);

	/* 3. Cloned unreadable pp_recycle=1 net_iov skb: skb_try_coalesce
	 * increments niov.desc.pp_ref_count via skb_frag_ref(from, i).
	 */
	to = alloc_skb(0, GFP_KERNEL);
	from = alloc_skb(0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, to);
	KUNIT_ASSERT_NOT_NULL(test, from);
	skb_put(to, skb_tailroom(to));
	to->pp_recycle = 1;
	to->unreadable = 1;
	from->pp_recycle = 1;
	skb_add_rx_frag_netmem(from, 0, niov_nm, 0, 64, PAGE_SIZE);
	napi_pp_get_page(niov_nm);

	clone = skb_clone(from, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, clone);
	KUNIT_EXPECT_TRUE(test, skb_try_coalesce(to, from, &fragstolen,
						 &delta));
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 4L);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&binding.ref.data->count),
			base_iov_ref);
	consume_skb(from);
	consume_skb(clone);
	consume_skb(to);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 2L);

	page_pool_put_full_page(pool, pp_page, false);
	page_pool_put_full_page(pool, pp_page, false);
	__free_page(reg_page);
	netmem_clear_pp_magic(niov_nm);
	netmem_set_pp(niov_nm, NULL);
	page_pool_destroy(pool);
	percpu_ref_exit(&binding.ref);
}

#ifdef CONFIG_INET
static void netmem_ref_test_tcp_devmem_recv(struct kunit *test)
{
	char cmsg_buf[CMSG_SPACE(sizeof(struct dmabuf_cmsg))]
		__aligned(__alignof__(struct cmsghdr)) = {};
	struct page_pool_params pp_params = {
		.order = 0,
		.pool_size = 4,
		.nid = NUMA_NO_NODE,
	};
	struct msghdr msg = {};
	struct dmabuf_token token;
	struct dmabuf_cmsg *cmsg;
	struct net_iov niov = {};
	struct page_pool *pool;
	struct cmsghdr *cm;
	struct socket *sock;
	struct sk_buff *skb;
	struct kvec iov = {};
	netmem_ref niov_nm;
	long base_iov_ref;
	int ret;

	memset(&binding, 0, sizeof(binding));
	KUNIT_ASSERT_EQ(test,
			sock_create_kern(&init_net, AF_INET, SOCK_STREAM,
					 IPPROTO_TCP, &sock),
			0);
	sock->sk->sk_state = TCP_ESTABLISHED;
	inet_csk(sock->sk)->icsk_ack.rcv_mss = 64;
	tcp_sk(sock->sk)->copied_seq = 0;

	pool = page_pool_create(&pp_params);
	if (IS_ERR(pool)) {
		sock->sk->sk_state = TCP_CLOSE;
		sock_release(sock);
		KUNIT_ASSERT_FALSE(test, IS_ERR(pool));
	}

	ret = percpu_ref_init(&binding.ref, dummy_percpu_ref_release,
			      PERCPU_REF_INIT_ATOMIC, GFP_KERNEL);
	if (ret) {
		page_pool_destroy(pool);
		sock->sk->sk_state = TCP_CLOSE;
		sock_release(sock);
		KUNIT_ASSERT_EQ(test, ret, 0);
	}
	binding.area.niovs = &niov;
	net_iov_init(&niov, &binding.area, NET_IOV_DMABUF);
	niov_nm = net_iov_to_netmem(&niov);
	netmem_set_pp(niov_nm, pool);
	netmem_or_pp_magic(niov_nm, PP_SIGNATURE);
	atomic_long_set(&niov.desc.pp_ref_count, 2);
	base_iov_ref = atomic_long_read(&binding.ref.data->count);

	/* 1. Receive via tcp_recvmsg_dmabuf -> SO_DEVMEM_DONTNEED release */
	skb = alloc_skb(0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb->pp_recycle = 1;
	skb_add_rx_frag_netmem(skb, 0, niov_nm, 0, 64, PAGE_SIZE);
	napi_pp_get_page(niov_nm);
	TCP_SKB_CB(skb)->seq = 0;
	TCP_SKB_CB(skb)->end_seq = 64;
	skb_queue_tail(&sock->sk->sk_receive_queue, skb);

	msg.msg_control = cmsg_buf;
	msg.msg_controllen = sizeof(cmsg_buf);
	ret = kernel_recvmsg(sock, &msg, &iov, 0, 64,
			     MSG_SOCK_DEVMEM | MSG_DONTWAIT);
	KUNIT_ASSERT_EQ(test, ret, 64);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 3L);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&binding.ref.data->count),
			base_iov_ref);

	cm = (struct cmsghdr *)cmsg_buf;
	cmsg = CMSG_DATA(cm);
	token.token_start = cmsg->frag_token;
	token.token_count = 1;
	KUNIT_EXPECT_EQ(test,
			sock_setsockopt(sock, SOL_SOCKET, SO_DEVMEM_DONTNEED,
					KERNEL_SOCKPTR(&token), sizeof(token)),
			1);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 2L);

	/* 2. Receive second packet & destroy socket to test
	 * tcp_release_user_frags() -> napi_pp_put_page().
	 */
	skb = alloc_skb(0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb->pp_recycle = 1;
	skb_add_rx_frag_netmem(skb, 0, niov_nm, 0, 64, PAGE_SIZE);
	napi_pp_get_page(niov_nm);
	TCP_SKB_CB(skb)->seq = 64;
	TCP_SKB_CB(skb)->end_seq = 128;
	skb_queue_tail(&sock->sk->sk_receive_queue, skb);

	msg.msg_control = cmsg_buf;
	msg.msg_controllen = sizeof(cmsg_buf);
	ret = kernel_recvmsg(sock, &msg, &iov, 0, 64,
			     MSG_SOCK_DEVMEM | MSG_DONTWAIT);
	KUNIT_ASSERT_EQ(test, ret, 64);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 3L);

	sock->sk->sk_state = TCP_CLOSE;
	sock_release(sock);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&niov.desc.pp_ref_count), 2L);

	netmem_clear_pp_magic(niov_nm);
	netmem_set_pp(niov_nm, NULL);
	page_pool_destroy(pool);
	percpu_ref_exit(&binding.ref);
}

struct netmem_unreadable_env {
	struct net_devmem_dmabuf_binding binding;
	struct page_pool *pool;
	struct net_iov niov;
	netmem_ref niov_nm;
	long base_ref;
};

static void netmem_unreadable_env_cleanup(struct netmem_unreadable_env *env)
{
	netmem_clear_pp_magic(env->niov_nm);
	netmem_set_pp(env->niov_nm, NULL);
	page_pool_destroy(env->pool);
	percpu_ref_exit(&env->binding.ref);
}

KUNIT_DEFINE_ACTION_WRAPPER(netmem_unreadable_env_cleanup_action,
			    netmem_unreadable_env_cleanup,
			    struct netmem_unreadable_env *);

static struct netmem_unreadable_env *
netmem_unreadable_env_init(struct kunit *test)
{
	struct page_pool_params pp_params = {
		.order = 0,
		.pool_size = 8,
		.nid = NUMA_NO_NODE,
	};
	struct netmem_unreadable_env *env;
	int ret;

	env = kunit_kzalloc(test, sizeof(*env), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, env);

	ret = percpu_ref_init(&env->binding.ref, dummy_percpu_ref_release,
			      PERCPU_REF_INIT_ATOMIC, GFP_KERNEL);
	KUNIT_ASSERT_EQ(test, ret, 0);

	env->pool = page_pool_create(&pp_params);
	if (IS_ERR(env->pool)) {
		percpu_ref_exit(&env->binding.ref);
		KUNIT_ASSERT_FALSE(test, IS_ERR(env->pool));
	}

	env->binding.area.niovs = &env->niov;
	net_iov_init(&env->niov, &env->binding.area, NET_IOV_DMABUF);
	env->niov_nm = net_iov_to_netmem(&env->niov);
	netmem_set_pp(env->niov_nm, env->pool);
	netmem_or_pp_magic(env->niov_nm, PP_SIGNATURE);
	atomic_long_set(&env->niov.desc.pp_ref_count, 2);
	env->base_ref = atomic_long_read(&env->binding.ref.data->count);

	ret = kunit_add_action_or_reset(test,
					netmem_unreadable_env_cleanup_action,
					env);
	KUNIT_ASSERT_EQ(test, ret, 0);

	return env;
}

static void netmem_unreadable_add_frag(struct sk_buff *skb,
				       struct netmem_unreadable_env *env,
				       u32 off, u32 len)
{
	skb->pp_recycle = 1;
	skb_add_rx_frag_netmem(skb, 0, env->niov_nm, off, len, PAGE_SIZE);
	napi_pp_get_page(env->niov_nm);
}

static void netmem_unreadable_env_check(struct kunit *test,
					struct netmem_unreadable_env *env)
{
	KUNIT_EXPECT_EQ(test, atomic_long_read(&env->niov.desc.pp_ref_count),
			2L);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&env->binding.ref.data->count),
			env->base_ref);
}

struct gro_test_napi_ctx {
	struct net_device *dev;
	struct napi_struct napi;
};

static int dummy_napi_poll(struct napi_struct *napi, int budget)
{
	return 0;
}

static void gro_test_napi_cleanup(struct gro_test_napi_ctx *ctx)
{
	netdev_lock(ctx->dev);
	__netif_napi_del_locked(&ctx->napi);
	netdev_unlock(ctx->dev);
	free_netdev(ctx->dev);
}

KUNIT_DEFINE_ACTION_WRAPPER(gro_test_napi_cleanup_action,
			    gro_test_napi_cleanup,
			    struct gro_test_napi_ctx *);

static struct gro_test_napi_ctx *alloc_gro_test_napi(struct kunit *test)
{
	struct gro_test_napi_ctx *ctx;
	int ret;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);

	ctx->dev = alloc_etherdev(0);
	KUNIT_ASSERT_NOT_NULL(test, ctx->dev);
	ctx->dev->features |= NETIF_F_GRO;
	netif_napi_add_weight(ctx->dev, &ctx->napi, dummy_napi_poll, 64);

	ret = kunit_add_action_or_reset(test, gro_test_napi_cleanup_action,
					ctx);
	KUNIT_ASSERT_EQ(test, ret, 0);

	return ctx;
}

static void fill_tcp4_headers(struct sk_buff *skb, __be32 saddr, __be32 daddr,
			      __be16 sport, __be16 dport, u32 seq, u32 ack_seq,
			      unsigned int payload_len)
{
	struct ethhdr *eth;
	struct tcphdr *th;
	struct iphdr *iph;

	skb_reset_mac_header(skb);
	eth = skb_put_zero(skb, sizeof(*eth));
	eth->h_proto = htons(ETH_P_IP);

	skb_set_network_header(skb, skb->len);
	iph = skb_put_zero(skb, sizeof(*iph));
	iph->version = 4;
	iph->ihl = 5;
	iph->ttl = 64;
	iph->protocol = IPPROTO_TCP;
	iph->saddr = saddr;
	iph->daddr = daddr;
	iph->tot_len = htons(sizeof(*iph) + sizeof(*th) + payload_len);
	ip_send_check(iph);

	skb_set_transport_header(skb, skb->len);
	th = skb_put_zero(skb, sizeof(*th));
	th->source = sport;
	th->dest = dport;
	th->seq = htonl(seq);
	th->ack_seq = htonl(ack_seq);
	th->doff = sizeof(*th) / 4;
	th->ack = 1;
	th->window = htons(65535);

	skb->protocol = htons(ETH_P_IP);
	skb->ip_summed = CHECKSUM_UNNECESSARY;
}

static void netmem_unreadable_test_napi_pull_fail(struct kunit *test)
{
	struct netmem_unreadable_env *env = netmem_unreadable_env_init(test);
	struct gro_test_napi_ctx *ctx = alloc_gro_test_napi(test);
	struct napi_struct *napi = &ctx->napi;
	gro_result_t ret = GRO_NORMAL;
	bool has_cached = true;
	struct sk_buff *skb;

	/* Attach only an unreadable net_iov without linear ETH_HLEN so
	 * napi_frags_skb() fails header pull: verify napi_gro_frags() returns
	 * GRO_CONSUMED without crashing, caching a dirty skb, or leaking the
	 * net_iov reference. napi_get_frags() and napi_gro_frags() require
	 * BH-disabled NAPI context.
	 */
	local_bh_disable();
	skb = napi_get_frags(napi);
	if (skb) {
		netmem_unreadable_add_frag(skb, env, 0, 64);
		ret = napi_gro_frags(napi);
		has_cached = !!napi->skb;
	}
	local_bh_enable();

	KUNIT_ASSERT_NOT_NULL(test, skb);
	KUNIT_EXPECT_EQ(test, ret, GRO_CONSUMED);
	KUNIT_EXPECT_FALSE(test, has_cached);

	kunit_release_action(test, gro_test_napi_cleanup_action, ctx);
	netmem_unreadable_env_check(test, env);
}

static void netmem_unreadable_test_napi_reuse(struct kunit *test)
{
	struct netmem_unreadable_env *env = netmem_unreadable_env_init(test);
	struct gro_test_napi_ctx *ctx = alloc_gro_test_napi(test);
	struct napi_struct *napi = &ctx->napi;
	gro_result_t ret1 = GRO_NORMAL, ret2 = GRO_NORMAL, ret3 = GRO_NORMAL;
	struct sk_buff *skb, *skb2 = NULL, *cached = NULL, *pp_cached = NULL;
	bool readable = false, pp_recycle = true;
	struct page *head_page;
	long base_pp_ref;
	int base_ref;

	/* Merge two unreadable pp_recycle segments via napi_gro_frags() so
	 * napi_reuse_skb() caches the second skb on napi->skb, then verify
	 * the same skb is returned by napi_get_frags() with unreadable and
	 * pp_recycle cleared. napi_get_frags() and napi_gro_frags() require
	 * BH-disabled context.
	 */
	local_bh_disable();
	skb = napi_get_frags(napi);
	if (!skb)
		goto out_bh;
	fill_tcp4_headers(skb, htonl(0xc0000201), htonl(0xc0000202),
			  htons(10000), htons(20000), 1000, 1, 64);
	netmem_unreadable_add_frag(skb, env, 0, 64);
	ret1 = napi_gro_frags(napi);

	skb2 = napi_get_frags(napi);
	skb = skb2;
	if (!skb2)
		goto out_bh;
	fill_tcp4_headers(skb2, htonl(0xc0000201), htonl(0xc0000202),
			  htons(10000), htons(20000), 1064, 1, 64);
	netmem_unreadable_add_frag(skb2, env, 64, 64);
	ret2 = napi_gro_frags(napi);
	cached = napi->skb;

	skb = napi_get_frags(napi);
	if (skb) {
		readable = skb_frags_readable(skb);
		pp_recycle = skb->pp_recycle;
		napi_free_frags(napi);
	}
out_bh:
	local_bh_enable();

	KUNIT_ASSERT_NOT_NULL(test, skb2);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	KUNIT_EXPECT_EQ(test, ret1, GRO_HELD);
	KUNIT_EXPECT_EQ(test, ret2, GRO_MERGED_FREE);
	KUNIT_EXPECT_PTR_EQ(test, cached, skb2);
	KUNIT_EXPECT_PTR_EQ(test, skb, skb2);
	KUNIT_EXPECT_TRUE(test, readable);
	KUNIT_EXPECT_FALSE(test, pp_recycle);

	/* An skb whose linear head itself comes from a page_pool page (for
	 * example via generic XDP skb_pp_cow_data()) must not be reused with
	 * pp_recycle cleared; napi_reuse_skb() must recycle it immediately.
	 */
	head_page = page_pool_dev_alloc_pages(env->pool);
	KUNIT_ASSERT_NOT_NULL(test, head_page);
	base_ref = page_ref_count(head_page);
	base_pp_ref = atomic_long_read(&head_page->pp_ref_count);

	skb = build_skb(page_address(head_page), PAGE_SIZE);
	if (!skb) {
		page_pool_put_full_page(env->pool, head_page, false);
		KUNIT_ASSERT_NOT_NULL(test, skb);
	}
	skb->dev = ctx->dev;
	skb->pp_recycle = 1;
	page_pool_ref_page(head_page);
	fill_tcp4_headers(skb, htonl(0xc0000201), htonl(0xc0000202),
			  htons(10000), htons(20000), 1128, 1, 64);
	netmem_unreadable_add_frag(skb, env, 128, 64);

	local_bh_disable();
	napi->skb = skb;
	ret3 = napi_gro_frags(napi);
	pp_cached = napi->skb;
	local_bh_enable();

	KUNIT_EXPECT_EQ(test, ret3, GRO_MERGED_FREE);
	KUNIT_EXPECT_NULL(test, pp_cached);

	kunit_release_action(test, gro_test_napi_cleanup_action, ctx);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&head_page->pp_ref_count),
			base_pp_ref);
	KUNIT_EXPECT_EQ(test, page_ref_count(head_page), base_ref);
	page_pool_put_full_page(env->pool, head_page, false);

	netmem_unreadable_env_check(test, env);
}

static void netmem_unreadable_test_gro_mismatch(struct kunit *test)
{
	struct netmem_unreadable_env *env = netmem_unreadable_env_init(test);
	struct gro_test_napi_ctx *ctx = alloc_gro_test_napi(test);
	struct sk_buff *readable, *unreadable;
	struct page *page;
	int err;

	page = page_pool_dev_alloc_pages(env->pool);
	KUNIT_ASSERT_NOT_NULL(test, page);

	readable = alloc_skb(128, GFP_KERNEL);
	unreadable = alloc_skb(128, GFP_KERNEL);
	if (!readable || !unreadable) {
		consume_skb(readable);
		consume_skb(unreadable);
		page_pool_put_full_page(env->pool, page, false);
		KUNIT_FAIL_AND_ABORT(test, "failed to allocate GRO test skbs");
	}

	readable->dev = ctx->dev;
	fill_tcp4_headers(readable, htonl(0xc0000201), htonl(0xc0000202),
			  htons(10000), htons(20000), 1000, 1, 64);
	readable->pp_recycle = 1;
	skb_add_rx_frag_netmem(readable, 0, page_to_netmem(page), 0, 64,
			       PAGE_SIZE);
	memset(NAPI_GRO_CB(readable), 0, sizeof(*NAPI_GRO_CB(readable)));
	NAPI_GRO_CB(readable)->data_offset = skb_headlen(readable);
	NAPI_GRO_CB(readable)->last = readable;
	NAPI_GRO_CB(readable)->count = 1;

	unreadable->dev = ctx->dev;
	fill_tcp4_headers(unreadable, htonl(0xc0000201), htonl(0xc0000202),
			  htons(10000), htons(20000), 1064, 1, 64);
	netmem_unreadable_add_frag(unreadable, env, 0, 64);
	memset(NAPI_GRO_CB(unreadable), 0, sizeof(*NAPI_GRO_CB(unreadable)));
	NAPI_GRO_CB(unreadable)->data_offset = skb_headlen(unreadable);
	NAPI_GRO_CB(unreadable)->last = unreadable;
	NAPI_GRO_CB(unreadable)->count = 1;

	/* Both skbs share pp_recycle == 1; GRO must still reject merging
	 * across mismatched readability in both directions and paths.
	 */
	KUNIT_EXPECT_EQ(test, skb_gro_receive(readable, unreadable),
			-ETOOMANYREFS);
	KUNIT_EXPECT_EQ(test, skb_gro_receive(unreadable, readable),
			-ETOOMANYREFS);
	err = skb_gro_receive_list(readable, unreadable);
	KUNIT_EXPECT_EQ(test, err, -ETOOMANYREFS);
	if (!err) {
		consume_skb(readable);
		goto out_cleanup;
	}

	err = skb_gro_receive_list(unreadable, readable);
	KUNIT_EXPECT_EQ(test, err, -ETOOMANYREFS);
	if (!err) {
		consume_skb(unreadable);
		goto out_cleanup;
	}

	KUNIT_EXPECT_TRUE(test, skb_frags_readable(readable));
	KUNIT_EXPECT_FALSE(test, skb_frags_readable(unreadable));
	KUNIT_EXPECT_EQ(test, skb_shinfo(readable)->nr_frags, 1);
	KUNIT_EXPECT_EQ(test, skb_shinfo(unreadable)->nr_frags, 1);
	KUNIT_EXPECT_FALSE(test, skb_has_frag_list(readable));
	KUNIT_EXPECT_FALSE(test, skb_has_frag_list(unreadable));

	consume_skb(readable);
	consume_skb(unreadable);

out_cleanup:
	kunit_release_action(test, gro_test_napi_cleanup_action, ctx);
	netmem_unreadable_env_check(test, env);
}

static void netmem_unreadable_test_gro_head_frag(struct kunit *test)
{
	struct netmem_unreadable_env *env = netmem_unreadable_env_init(test);
	struct gro_test_napi_ctx *ctx = alloc_gro_test_napi(test);
	struct sk_buff *p, *skb;
	struct page *head_page;
	unsigned int offset;
	long base_pp_ref;
	int base_ref, err;

	head_page = page_pool_dev_alloc_pages(env->pool);
	KUNIT_ASSERT_NOT_NULL(test, head_page);
	base_ref = page_ref_count(head_page);
	base_pp_ref = atomic_long_read(&head_page->pp_ref_count);

	p = alloc_skb(128, GFP_KERNEL);
	skb = build_skb(page_address(head_page), PAGE_SIZE);
	if (!p || !skb) {
		consume_skb(p);
		if (skb) {
			skb->pp_recycle = 1;
			page_pool_ref_page(head_page);
			consume_skb(skb);
		}
		page_pool_put_full_page(env->pool, head_page, false);
		KUNIT_FAIL_AND_ABORT(test,
				     "failed to allocate GRO head_frag skbs");
	}
	skb->pp_recycle = 1;
	page_pool_ref_page(head_page);

	p->dev = ctx->dev;
	fill_tcp4_headers(p, htonl(0xc0000201), htonl(0xc0000202),
			  htons(10000), htons(20000), 1000, 1, 64);
	netmem_unreadable_add_frag(p, env, 0, 64);
	skb_shinfo(p)->gso_size = 64;
	memset(NAPI_GRO_CB(p), 0, sizeof(*NAPI_GRO_CB(p)));
	NAPI_GRO_CB(p)->data_offset = skb_headlen(p);
	NAPI_GRO_CB(p)->last = p;
	NAPI_GRO_CB(p)->count = 1;

	/* Unreadable skb with linear payload (16 B) in a page-backed head_frag
	 * plus a 48 B net_iov frag: skb_gro_receive() must not splice
	 * head_page into pinfo->frags[], and instead chain skb onto frag_list.
	 */
	skb->dev = ctx->dev;
	fill_tcp4_headers(skb, htonl(0xc0000201), htonl(0xc0000202),
			  htons(10000), htons(20000), 1064, 1, 64);
	offset = skb_headlen(skb);
	skb_put_zero(skb, 16);
	netmem_unreadable_add_frag(skb, env, 0, 48);
	memset(NAPI_GRO_CB(skb), 0, sizeof(*NAPI_GRO_CB(skb)));
	NAPI_GRO_CB(skb)->data_offset = offset;
	NAPI_GRO_CB(skb)->last = skb;
	NAPI_GRO_CB(skb)->count = 1;

	KUNIT_ASSERT_TRUE(test, skb->head_frag);
	err = skb_gro_receive(p, skb);
	KUNIT_EXPECT_EQ(test, err, 0);
	if (err) {
		consume_skb(skb);
	} else {
		skb_frag_t *frag = &skb_shinfo(p)->frags[0];
		u8 gro_free = NAPI_GRO_CB(skb)->free;

		KUNIT_EXPECT_TRUE(test, skb_has_frag_list(p));
		KUNIT_EXPECT_EQ(test, skb_shinfo(p)->nr_frags, 1);
		KUNIT_EXPECT_TRUE(test, skb_frag_is_net_iov(frag));
		KUNIT_EXPECT_FALSE(test, skb_frags_readable(p));
		KUNIT_EXPECT_EQ(test, gro_free, 0);
		if (gro_free == NAPI_GRO_FREE)
			consume_skb(skb);
		else if (gro_free == NAPI_GRO_FREE_STOLEN_HEAD)
			kfree_skb_partial(skb, true);
	}

	consume_skb(p);
	kunit_release_action(test, gro_test_napi_cleanup_action, ctx);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&head_page->pp_ref_count),
			base_pp_ref);
	KUNIT_EXPECT_EQ(test, page_ref_count(head_page), base_ref);
	page_pool_put_full_page(env->pool, head_page, false);
	netmem_unreadable_env_check(test, env);
}

#define TEST_IPV4_SRC	htonl(0xc0000201)
#define TEST_IPV4_DST	htonl(0xc0000202)

static struct sk_buff *alloc_ipv4_frag_skb(u16 id, u16 frag_off)
{
	struct sk_buff *skb;
	struct iphdr *iph;

	skb = alloc_skb(64, GFP_KERNEL);
	if (!skb)
		return NULL;

	skb->dev = init_net.loopback_dev;
	skb->protocol = htons(ETH_P_IP);
	skb_reset_network_header(skb);
	iph = skb_put_zero(skb, sizeof(*iph));
	iph->version = 4;
	iph->ihl = 5;
	iph->ttl = 64;
	iph->id = htons(id);
	iph->protocol = IPPROTO_UDP;
	iph->saddr = TEST_IPV4_SRC;
	iph->daddr = TEST_IPV4_DST;
	iph->frag_off = htons(frag_off);
	iph->tot_len = htons(sizeof(*iph) + 16);
	ip_send_check(iph);
	return skb;
}

/* Look up and pin the fragment queue for @id so the failure path can
 * synchronously kill, flush, and wait for any in-flight ip_expire() timer
 * before env is torn down, even if ip_expire() has already unhashed @q.
 */
static struct inet_frag_queue *lookup_ipv4_frag_queue(u16 id)
{
	struct fqdir *fqdir = init_net.ipv4.fqdir;
	struct frag_v4_compare_key key = {
		.saddr = TEST_IPV4_SRC,
		.daddr = TEST_IPV4_DST,
		.user = IP_DEFRAG_LOCAL_DELIVER,
		.vif = 0,
		.id = htons(id),
		.protocol = IPPROTO_UDP,
	};
	struct inet_frag_queue *q;

	rcu_read_lock();
	q = rhashtable_lookup_fast(&fqdir->rhashtable, &key,
				   fqdir->f->rhash_params);
	if (q && !refcount_inc_not_zero(&q->refcnt))
		q = NULL;
	rcu_read_unlock();

	return q;
}

static void kill_frag_queue_ref(struct inet_frag_queue *q)
{
	int refs = 0;

	if (!q)
		return;

	spin_lock_bh(&q->lock);
	inet_frag_kill(q, &refs);
	inet_frag_queue_flush(q, 0);
	spin_unlock_bh(&q->lock);

	timer_delete_sync(&q->timer);
	inet_frag_putn(q, refs + 1);
}

static struct sk_buff *run_ipv4_defrag_pair(struct kunit *test, u16 id,
					    struct sk_buff *frag1,
					    struct sk_buff *frag2)
{
	struct inet_frag_queue *q1 = NULL;
	int err1, err2 = -EINVAL;

	local_bh_disable();
	err1 = ip_defrag(&init_net, frag1, IP_DEFRAG_LOCAL_DELIVER);
	if (err1 == -EINPROGRESS) {
		q1 = lookup_ipv4_frag_queue(id);
		err2 = ip_defrag(&init_net, frag2, IP_DEFRAG_LOCAL_DELIVER);
	}
	local_bh_enable();

	if (err1 != -EINPROGRESS) {
		if (!err1)
			consume_skb(frag1);
		consume_skb(frag2);
		kill_frag_queue_ref(lookup_ipv4_frag_queue(id));
		KUNIT_FAIL_AND_ABORT(test, "frag1 ip_defrag failed: %d", err1);
	}

	if (err2) {
		kill_frag_queue_ref(q1);
		kill_frag_queue_ref(lookup_ipv4_frag_queue(id));
		KUNIT_FAIL_AND_ABORT(test, "frag2 ip_defrag failed: %d", err2);
	}

	if (q1) {
		timer_delete_sync(&q1->timer);
		inet_frag_putn(q1, 1);
	}

	return frag2;
}

static bool run_ipv4_defrag_expect_reject(struct kunit *test, u16 id,
					  struct sk_buff *frag1,
					  struct sk_buff *frag2)
{
	struct inet_frag_queue *q1 = NULL, *q2;
	int err1, err2 = 0;

	local_bh_disable();
	err1 = ip_defrag(&init_net, frag1, IP_DEFRAG_LOCAL_DELIVER);
	if (err1 == -EINPROGRESS) {
		q1 = lookup_ipv4_frag_queue(id);
		err2 = ip_defrag(&init_net, frag2, IP_DEFRAG_LOCAL_DELIVER);
	}
	local_bh_enable();

	if (err1 != -EINPROGRESS) {
		if (!err1)
			consume_skb(frag1);
		consume_skb(frag2);
		kill_frag_queue_ref(lookup_ipv4_frag_queue(id));
		KUNIT_FAIL(test, "frag1 ip_defrag failed: %d", err1);
		return false;
	}

	if (!err2)
		consume_skb(frag2);

	q2 = lookup_ipv4_frag_queue(id);
	KUNIT_EXPECT_NULL(test, q2);
	kill_frag_queue_ref(q2);

	if (q1) {
		timer_delete_sync(&q1->timer);
		inet_frag_putn(q1, 1);
	}

	KUNIT_EXPECT_EQ(test, err2, -EINVAL);
	return true;
}

static void netmem_unreadable_test_ip_defrag(struct kunit *test)
{
	struct sk_buff *frag1, *frag2, *child, *res, *flist, *out;
	struct netmem_unreadable_env *env;
	struct ip_frag_state state;
	struct page *page;
	long base_pp_ref;
	int base_ref;
	u8 buf[16];
	bool ok;

	if (READ_ONCE(init_net.ipv4.fqdir->timeout) < HZ)
		kunit_skip(test, "ipfrag_time too small for defrag test");

	env = netmem_unreadable_env_init(test);

	/* 1. Readable page_pool first fragment + unreadable net_iov second
	 * fragment must be rejected by IPFRAG_MIXED_READABILITY without
	 * leaking either fragment or its page_pool reference.
	 */
	page = page_pool_dev_alloc_pages(env->pool);
	KUNIT_ASSERT_NOT_NULL(test, page);
	base_ref = page_ref_count(page);
	base_pp_ref = atomic_long_read(&page->pp_ref_count);

	frag1 = alloc_ipv4_frag_skb(0x4242, IP_MF);
	frag2 = alloc_ipv4_frag_skb(0x4242, 16 >> 3);
	if (!frag1 || !frag2) {
		consume_skb(frag1);
		consume_skb(frag2);
		page_pool_put_full_page(env->pool, page, false);
		KUNIT_FAIL_AND_ABORT(test, "failed to allocate IPv4 frags");
	}
	frag1->pp_recycle = 1;
	page_pool_ref_page(page);
	skb_add_rx_frag_netmem(frag1, 0, page_to_netmem(page), 0, 16,
			       PAGE_SIZE);
	netmem_unreadable_add_frag(frag2, env, 0, 16);

	ok = run_ipv4_defrag_expect_reject(test, 0x4242, frag1, frag2);
	if (ok) {
		KUNIT_EXPECT_EQ(test, atomic_long_read(&page->pp_ref_count),
				base_pp_ref);
		KUNIT_EXPECT_EQ(test, page_ref_count(page), base_ref);
	}
	page_pool_put_full_page(env->pool, page, false);
	if (!ok)
		return;

	/* 2. Unreadable first fragment + readable linear second fragment
	 * must also be rejected.
	 */
	frag1 = alloc_ipv4_frag_skb(0x4243, IP_MF);
	frag2 = alloc_ipv4_frag_skb(0x4243, 16 >> 3);
	if (!frag1 || !frag2) {
		consume_skb(frag1);
		consume_skb(frag2);
		KUNIT_FAIL_AND_ABORT(test, "failed to allocate IPv4 frags");
	}
	netmem_unreadable_add_frag(frag1, env, 0, 16);
	skb_put_zero(frag2, 16);

	if (!run_ipv4_defrag_expect_reject(test, 0x4243, frag1, frag2))
		return;

	/* 3. Uniformly unreadable fragments reassemble cleanly and refuse
	 * CPU pull/copy operations without crashing.
	 */
	frag1 = alloc_ipv4_frag_skb(0x4244, IP_MF);
	frag2 = alloc_ipv4_frag_skb(0x4244, 16 >> 3);
	if (!frag1 || !frag2) {
		consume_skb(frag1);
		consume_skb(frag2);
		KUNIT_FAIL_AND_ABORT(test, "failed to allocate IPv4 frags");
	}
	netmem_unreadable_add_frag(frag1, env, 0, 16);
	netmem_unreadable_add_frag(frag2, env, 0, 16);

	res = run_ipv4_defrag_pair(test, 0x4244, frag1, frag2);
	KUNIT_EXPECT_EQ(test, res->len, sizeof(struct iphdr) + 32);
	if (skb_frags_readable(res)) {
		consume_skb(res);
		KUNIT_FAIL_AND_ABORT(test,
				     "reassembled unreadable skb became readable");
	}
	KUNIT_EXPECT_FALSE(test, pskb_may_pull(res, res->len));
	KUNIT_EXPECT_EQ(test, skb_copy_bits(res, sizeof(struct iphdr) + 16,
					    buf, sizeof(buf)),
			-EFAULT);
	consume_skb(res);

	/* 4. Unreadable first fragment that already carries a frag_list
	 * propagates unreadable to the wrapper skb in inet_frag_reasm_prepare.
	 */
	frag1 = alloc_ipv4_frag_skb(0x4245, IP_MF);
	frag2 = alloc_ipv4_frag_skb(0x4245, 16 >> 3);
	child = alloc_skb(0, GFP_KERNEL);
	if (!frag1 || !frag2 || !child) {
		consume_skb(frag1);
		consume_skb(frag2);
		consume_skb(child);
		KUNIT_FAIL_AND_ABORT(test, "failed to allocate IPv4 frags");
	}
	netmem_unreadable_add_frag(child, env, 0, 16);
	skb_shinfo(frag1)->frag_list = child;
	frag1->data_len = child->len;
	frag1->len += child->len;
	frag1->truesize += child->truesize;
	frag1->unreadable = 1;
	netmem_unreadable_add_frag(frag2, env, 0, 16);

	res = run_ipv4_defrag_pair(test, 0x4245, frag1, frag2);
	KUNIT_EXPECT_FALSE(test, skb_frags_readable(res));
	flist = skb_shinfo(res)->frag_list;
	KUNIT_EXPECT_NOT_NULL(test, flist);
	if (flist)
		KUNIT_EXPECT_FALSE(test, skb_frags_readable(flist));
	consume_skb(res);

	/* 5. Slow-path IPv4/IPv6 fragmentation must reject unreadable skbs
	 * with -EFAULT instead of hitting BUG() in skb_copy_bits().
	 */
	frag1 = alloc_ipv4_frag_skb(0x4246, 0);
	KUNIT_ASSERT_NOT_NULL(test, frag1);
	ip_hdr(frag1)->tot_len = htons(sizeof(struct iphdr) + 64);
	ip_send_check(ip_hdr(frag1));
	netmem_unreadable_add_frag(frag1, env, 0, 64);

	ip_frag_init(frag1, sizeof(struct iphdr), 0, 32, false, &state);
	out = ip_frag_next(frag1, &state);
	KUNIT_EXPECT_EQ(test, PTR_ERR_OR_ZERO(out), -EFAULT);
	if (!IS_ERR(out))
		consume_skb(out);
	consume_skb(frag1);

#if IS_REACHABLE(CONFIG_IPV6)
	{
		struct ip6_frag_state state6;
		struct ipv6hdr *ip6h;

		frag1 = alloc_skb(64, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, frag1);
		frag1->dev = init_net.loopback_dev;
		frag1->protocol = htons(ETH_P_IPV6);
		skb_reset_network_header(frag1);
		ip6h = skb_put_zero(frag1, sizeof(*ip6h));
		ip6h->version = 6;
		ip6h->payload_len = htons(64);
		ip6h->nexthdr = IPPROTO_UDP;
		ip6h->hop_limit = 64;
		netmem_unreadable_add_frag(frag1, env, 0, 64);

		ip6_frag_init(frag1, sizeof(*ip6h), 32, 0, 0, &ip6h->nexthdr,
			      IPPROTO_UDP, htonl(1), &state6);
		out = ip6_frag_next(frag1, &state6);
		KUNIT_EXPECT_EQ(test, PTR_ERR_OR_ZERO(out), -EFAULT);
		if (!IS_ERR(out))
			consume_skb(out);
		consume_skb(frag1);
	}
#endif

	netmem_unreadable_env_check(test, env);
}

KUNIT_DEFINE_ACTION_WRAPPER(sock_release_action, sock_release, struct socket *);
KUNIT_DEFINE_ACTION_WRAPPER(consume_skb_action, consume_skb, struct sk_buff *);

static int dummy_sendmsg_locked(struct sock *sk, struct msghdr *msg,
				size_t size)
{
	size_t *sent = sk->sk_user_data;

	*sent += size;
	return size;
}

static void netmem_unreadable_test_sg_and_send(struct kunit *test)
{
	static const struct proto_ops test_ops = {
		.sendmsg_locked = dummy_sendmsg_locked,
	};
	struct netmem_unreadable_env *env = netmem_unreadable_env_init(test);
	const struct proto_ops *orig_ops;
	struct sk_buff *skb, *head, *child;
	struct scatterlist sg[4];
	struct socket *tx_sock;
	size_t sent_bytes = 0;
	int ret;

	skb = alloc_skb(32, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb_put_zero(skb, 8);
	netmem_unreadable_add_frag(skb, env, 0, 64);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, consume_skb_action,
						  skb),
			0);

	/* Linear prefix is readable; spanning into unreadable frag fails. */
	sg_init_table(sg, ARRAY_SIZE(sg));
	KUNIT_EXPECT_EQ(test, skb_to_sgvec(skb, sg, 0, 8), 1);
	sg_init_table(sg, ARRAY_SIZE(sg));
	KUNIT_EXPECT_EQ(test, skb_to_sgvec(skb, sg, 0, skb->len), -EFAULT);

	KUNIT_ASSERT_EQ(test,
			sock_create_kern(&init_net, AF_INET, SOCK_DGRAM,
					 IPPROTO_UDP, &tx_sock),
			0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, sock_release_action,
						  tx_sock),
			0);

	orig_ops = tx_sock->ops;

	/* Linear-only send succeeds; spanning send must fail with -EFAULT
	 * before transmitting the linear prefix.
	 */
	lock_sock(tx_sock->sk);
	tx_sock->sk->sk_user_data = &sent_bytes;
	tx_sock->ops = &test_ops;

	ret = skb_send_sock_locked(tx_sock->sk, skb, 0, 8);
	KUNIT_EXPECT_EQ(test, ret, 8);
	KUNIT_EXPECT_EQ(test, sent_bytes, (size_t)8);

	sent_bytes = 0;
	ret = skb_send_sock_locked(tx_sock->sk, skb, 0, skb->len);
	KUNIT_EXPECT_EQ(test, ret, -EFAULT);
	KUNIT_EXPECT_EQ(test, sent_bytes, (size_t)0);

	ret = skb_send_sock_locked(tx_sock->sk, skb, 8, 64);
	KUNIT_EXPECT_EQ(test, ret, -EFAULT);
	KUNIT_EXPECT_EQ(test, sent_bytes, (size_t)0);

	tx_sock->ops = orig_ops;
	tx_sock->sk->sk_user_data = NULL;
	release_sock(tx_sock->sk);

	/* Unreadable frag_list child (uniformly marked unreadable). */
	head = alloc_skb(32, GFP_KERNEL);
	child = alloc_skb(0, GFP_KERNEL);
	if (!head || !child) {
		consume_skb(head);
		consume_skb(child);
		KUNIT_FAIL_AND_ABORT(test, "failed to allocate frag_list skbs");
	}
	skb_put_zero(head, 8);
	netmem_unreadable_add_frag(child, env, 0, 64);
	skb_shinfo(head)->frag_list = child;
	head->data_len = child->len;
	head->len += child->len;
	head->truesize += child->truesize;
	head->unreadable = 1;

	sg_init_table(sg, ARRAY_SIZE(sg));
	KUNIT_EXPECT_EQ(test, skb_to_sgvec(head, sg, 0, 8), 1);
	sg_init_table(sg, ARRAY_SIZE(sg));
	KUNIT_EXPECT_EQ(test, skb_to_sgvec(head, sg, 0, head->len), -EFAULT);

	lock_sock(tx_sock->sk);
	tx_sock->sk->sk_user_data = &sent_bytes;
	tx_sock->ops = &test_ops;

	sent_bytes = 0;
	ret = skb_send_sock_locked(tx_sock->sk, head, 0, 8);
	KUNIT_EXPECT_EQ(test, ret, 8);
	KUNIT_EXPECT_EQ(test, sent_bytes, (size_t)8);

	sent_bytes = 0;
	ret = skb_send_sock_locked(tx_sock->sk, head, 0, head->len);
	KUNIT_EXPECT_EQ(test, ret, -EFAULT);
	KUNIT_EXPECT_EQ(test, sent_bytes, (size_t)0);

	tx_sock->ops = orig_ops;
	tx_sock->sk->sk_user_data = NULL;
	release_sock(tx_sock->sk);

	consume_skb(head);
	kunit_release_action(test, sock_release_action, tx_sock);
	kunit_release_action(test, consume_skb_action, skb);

	netmem_unreadable_env_check(test, env);
}

static void netmem_unreadable_test_try_coalesce(struct kunit *test)
{
	struct netmem_unreadable_env *env = netmem_unreadable_env_init(test);
	bool fragstolen, coalesced;
	struct sk_buff *to, *from;
	struct page *head_page;
	int base_ref, delta;
	long base_pp_ref;

	/* Unreadable @from carrying linear data in an unlocked head_frag must
	 * not coalesce into unreadable @to by stealing head_page into
	 * to->shinfo->frags[] alongside net_iov frags.
	 */
	head_page = page_pool_dev_alloc_pages(env->pool);
	KUNIT_ASSERT_NOT_NULL(test, head_page);
	base_ref = page_ref_count(head_page);
	base_pp_ref = atomic_long_read(&head_page->pp_ref_count);

	to = alloc_skb(32, GFP_KERNEL);
	from = build_skb(page_address(head_page), PAGE_SIZE);
	if (!to || !from) {
		consume_skb(to);
		if (from) {
			from->pp_recycle = 1;
			page_pool_ref_page(head_page);
			consume_skb(from);
		}
		page_pool_put_full_page(env->pool, head_page, false);
		KUNIT_FAIL_AND_ABORT(test, "failed to allocate coalesce skbs");
	}

	from->pp_recycle = 1;
	page_pool_ref_page(head_page);
	skb_put_zero(from, 16);
	netmem_unreadable_add_frag(from, env, 0, 48);

	netmem_unreadable_add_frag(to, env, 0, 64);

	KUNIT_EXPECT_FALSE(test, skb_head_is_locked(from));
	coalesced = skb_try_coalesce(to, from, &fragstolen, &delta);
	KUNIT_EXPECT_FALSE(test, coalesced);
	KUNIT_EXPECT_FALSE(test, fragstolen);
	KUNIT_EXPECT_EQ(test, skb_shinfo(to)->nr_frags, 1);

	if (coalesced)
		kfree_skb_partial(from, fragstolen);
	else
		consume_skb(from);
	consume_skb(to);
	KUNIT_EXPECT_EQ(test, atomic_long_read(&head_page->pp_ref_count),
			base_pp_ref);
	KUNIT_EXPECT_EQ(test, page_ref_count(head_page), base_ref);
	page_pool_put_full_page(env->pool, head_page, false);
	netmem_unreadable_env_check(test, env);
}

#if IS_REACHABLE(CONFIG_STREAM_PARSER)
struct test_strp_ctx {
	struct strparser strp;
	struct socket *sock;
	bool rcv_called;
};

static void test_strp_ctx_cleanup(struct test_strp_ctx *ctx)
{
	strp_stop(&ctx->strp);
	strp_done(&ctx->strp);
	ctx->sock->sk->sk_state = TCP_CLOSE;
	sock_release(ctx->sock);
}

KUNIT_DEFINE_ACTION_WRAPPER(test_strp_cleanup_act, test_strp_ctx_cleanup,
			    struct test_strp_ctx *);

static int dummy_strp_parse(struct strparser *strp, struct sk_buff *skb)
{
	return 64;
}

static void dummy_strp_rcv(struct strparser *strp, struct sk_buff *skb)
{
	struct test_strp_ctx *ctx =
		container_of(strp, struct test_strp_ctx, strp);

	ctx->rcv_called = true;
	kfree_skb(skb);
}

static struct test_strp_ctx *alloc_test_strp_ctx(struct kunit *test,
						 u32 rcv_nxt)
{
	static const struct strp_callbacks cb = {
		.parse_msg = dummy_strp_parse,
		.rcv_msg = dummy_strp_rcv,
	};
	struct test_strp_ctx *ctx;
	int ret;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_EQ(test,
			sock_create_kern(&init_net, AF_INET, SOCK_STREAM,
					 IPPROTO_TCP, &ctx->sock),
			0);
	ctx->sock->sk->sk_state = TCP_ESTABLISHED;
	ctx->sock->sk->sk_shutdown = RCV_SHUTDOWN;
	tcp_sk(ctx->sock->sk)->copied_seq = 0;
	tcp_sk(ctx->sock->sk)->rcv_nxt = rcv_nxt;

	ret = strp_init(&ctx->strp, ctx->sock->sk, &cb);
	if (ret) {
		ctx->sock->sk->sk_state = TCP_CLOSE;
		sock_release(ctx->sock);
		KUNIT_ASSERT_EQ(test, ret, 0);
	}
	ret = kunit_add_action_or_reset(test, test_strp_cleanup_act, ctx);
	KUNIT_ASSERT_EQ(test, ret, 0);

	return ctx;
}
#endif

static void netmem_unreadable_test_strp(struct kunit *test)
{
#if !IS_REACHABLE(CONFIG_STREAM_PARSER)
	kunit_skip(test, "CONFIG_STREAM_PARSER not reachable");
#else
	struct netmem_unreadable_env *env = netmem_unreadable_env_init(test);
	struct test_strp_ctx *ctx;
	struct sk_buff *skb1, *skb2;

	/* 1. Appending an unreadable skb onto a readable message head must
	 * abort the strparser with -EFAULT rather than mixing readability.
	 */
	ctx = alloc_test_strp_ctx(test, 64);
	skb1 = alloc_skb(32, GFP_KERNEL);
	skb2 = alloc_skb(0, GFP_KERNEL);
	if (!skb1 || !skb2) {
		consume_skb(skb1);
		consume_skb(skb2);
		KUNIT_FAIL_AND_ABORT(test, "failed to allocate strp skbs");
	}
	skb_put_zero(skb1, 32);
	TCP_SKB_CB(skb1)->seq = 0;
	TCP_SKB_CB(skb1)->end_seq = 32;

	netmem_unreadable_add_frag(skb2, env, 0, 32);
	TCP_SKB_CB(skb2)->seq = 32;
	TCP_SKB_CB(skb2)->end_seq = 64;

	skb_queue_tail(&ctx->sock->sk->sk_receive_queue, skb1);
	skb_queue_tail(&ctx->sock->sk->sk_receive_queue, skb2);

	local_bh_disable();
	bh_lock_sock(ctx->sock->sk);
	strp_data_ready(&ctx->strp);
	bh_unlock_sock(ctx->sock->sk);
	local_bh_enable();

	flush_work(&ctx->strp.work);
	lock_sock(ctx->sock->sk);
	KUNIT_EXPECT_FALSE(test, ctx->rcv_called);
	KUNIT_EXPECT_TRUE(test, ctx->strp.stopped);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->sock->sk->sk_err), EFAULT);
	release_sock(ctx->sock->sk);
	kunit_release_action(test, test_strp_cleanup_act, ctx);

	/* 2. Mid-message non-zero orig_offset on an unreadable skb (matching
	 * an unreadable head) fails pskb_pull() and must abort with -EFAULT
	 * instead of -ENOMEM retry.
	 */
	ctx = alloc_test_strp_ctx(test, 88);
	skb1 = alloc_skb(0, GFP_KERNEL);
	skb2 = alloc_skb(0, GFP_KERNEL);
	if (!skb1 || !skb2) {
		consume_skb(skb1);
		consume_skb(skb2);
		KUNIT_FAIL_AND_ABORT(test, "failed to allocate strp skbs");
	}
	netmem_unreadable_add_frag(skb1, env, 0, 32);
	TCP_SKB_CB(skb1)->seq = 0;
	TCP_SKB_CB(skb1)->end_seq = 32;

	netmem_unreadable_add_frag(skb2, env, 0, 64);
	TCP_SKB_CB(skb2)->seq = 24;
	TCP_SKB_CB(skb2)->end_seq = 88;

	skb_queue_tail(&ctx->sock->sk->sk_receive_queue, skb1);
	skb_queue_tail(&ctx->sock->sk->sk_receive_queue, skb2);

	local_bh_disable();
	bh_lock_sock(ctx->sock->sk);
	strp_data_ready(&ctx->strp);
	bh_unlock_sock(ctx->sock->sk);
	local_bh_enable();

	flush_work(&ctx->strp.work);
	lock_sock(ctx->sock->sk);
	KUNIT_EXPECT_TRUE(test, ctx->strp.stopped);
	KUNIT_EXPECT_EQ(test, READ_ONCE(ctx->sock->sk->sk_err), EFAULT);
	release_sock(ctx->sock->sk);
	kunit_release_action(test, test_strp_cleanup_act, ctx);

	netmem_unreadable_env_check(test, env);
#endif
}
#endif
#endif

/* Can @nr pages of @order be allocated and held at the same time? */
static bool alloc_skb_with_frags_test_have_pages(unsigned int nr,
						 unsigned int order)
{
	struct page *pages[MAX_SKB_FRAGS];
	unsigned int i, n;

	for (n = 0; n < nr; n++) {
		pages[n] = alloc_pages(GFP_KERNEL | __GFP_NOWARN |
				       __GFP_NORETRY, order);
		if (!pages[n])
			break;
	}
	for (i = 0; i < n; i++)
		__free_pages(pages[i], order);

	return n == nr;
}

static void alloc_skb_with_frags_test_tail(struct kunit *test)
{
	/* MAX_SKB_FRAGS - 2 full chunks plus a 7 page tail: rounding the
	 * tail down to 4 + 2 + 1 pages would need one frag too many.
	 */
	unsigned long len = (MAX_SKB_FRAGS - 2) *
			    (PAGE_SIZE << PAGE_ALLOC_COSTLY_ORDER) +
			    7 * PAGE_SIZE;
	unsigned long frags_len = 0;
	struct sk_buff *skb;
	int err, i;

	skb = alloc_skb_with_frags(0, len, PAGE_ALLOC_COSTLY_ORDER, &err,
				   GFP_KERNEL);
	/* The full chunks can't fall back to smaller pages here, so the
	 * call needs up to MAX_SKB_FRAGS - 1 order-3 pages at once. Don't
	 * report a lack of them as a failure.
	 */
	if (!skb && !alloc_skb_with_frags_test_have_pages(MAX_SKB_FRAGS - 1,
							  PAGE_ALLOC_COSTLY_ORDER))
		kunit_skip(test, "not enough order-%d pages",
			   PAGE_ALLOC_COSTLY_ORDER);
	KUNIT_ASSERT_NOT_NULL_MSG(test, skb, "err %d", err);

	for (i = 0; i < skb_shinfo(skb)->nr_frags; i++)
		frags_len += skb_frag_size(&skb_shinfo(skb)->frags[i]);
	KUNIT_EXPECT_EQ(test, frags_len, len);

	kfree_skb(skb);
}

static struct kunit_case net_test_cases[] = {
	KUNIT_CASE(alloc_skb_with_frags_test_tail),
	KUNIT_CASE_PARAM(gso_test_func, gso_test_gen_params),
	KUNIT_CASE_PARAM(ip_tunnel_flags_test_run,
			 ip_tunnel_flags_test_gen_params),
	KUNIT_CASE(netmem_ref_test_page),
#ifdef CONFIG_PAGE_POOL
	KUNIT_CASE(netmem_ref_test_pp_page),
#endif
#if defined(CONFIG_PAGE_POOL) && defined(CONFIG_NET_DEVMEM)
	KUNIT_CASE(netmem_ref_test_net_iov),
	KUNIT_CASE(netmem_ref_test_release_data),
	KUNIT_CASE(netmem_ref_test_skb_segment),
	KUNIT_CASE(netmem_ref_test_try_coalesce),
#ifdef CONFIG_INET
	KUNIT_CASE(netmem_ref_test_tcp_devmem_recv),
	KUNIT_CASE(netmem_unreadable_test_napi_pull_fail),
	KUNIT_CASE(netmem_unreadable_test_napi_reuse),
	KUNIT_CASE(netmem_unreadable_test_gro_mismatch),
	KUNIT_CASE(netmem_unreadable_test_gro_head_frag),
	KUNIT_CASE(netmem_unreadable_test_ip_defrag),
	KUNIT_CASE(netmem_unreadable_test_sg_and_send),
	KUNIT_CASE(netmem_unreadable_test_try_coalesce),
	KUNIT_CASE(netmem_unreadable_test_strp),
#endif
#endif
	{ },
};

static struct kunit_suite net_test_suite = {
	.name		= "net_core",
	.test_cases	= net_test_cases,
};
kunit_test_suite(net_test_suite);

MODULE_DESCRIPTION("KUnit tests for networking core");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
MODULE_LICENSE("GPL");
