// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for svcauth_gss_decode_credbody() on an rq_arg laid out as
 * svc_rdma_read_complete_one() lays out an RDMA_MSG call carrying one Read
 * chunk: head[0] holds the inline octets before the chunk position, the
 * pages hold the chunk payload, and tail[0] holds the inline octets after
 * the chunk, which follow head[0] in the same Receive buffer. One more case
 * lays out an RDMA_NOMSG call as svc_rdma_read_complete_pzrc() does. The
 * tests check only whether the decode accepts the layout.
 */
#include <kunit/test.h>
#include <linux/mm.h>
#include <linux/string.h>
#include <linux/sunrpc/msg_prot.h>
#include <linux/sunrpc/svcauth_gss.h>
#include <linux/sunrpc/xdr.h>

MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");

#define GSS_TEST_HANDLE_LEN	24
#define GSS_TEST_BODY_LEN	(XDR_UNIT * 5 + GSS_TEST_HANDLE_LEN)
#define GSS_TEST_LEN_WORD	(XDR_UNIT * 7)
#define GSS_TEST_CRED_END	(XDR_UNIT * 8 + GSS_TEST_BODY_LEN)
#define GSS_TEST_MSG_LEN	(GSS_TEST_CRED_END + XDR_UNIT * 10)

struct gss_test_layout {
	const char	*desc;
	bool		chunk;
	unsigned int	pos;
	unsigned int	len;
	bool		accept;
};

/*
 * The scratch buffer bridges one segment boundary, so a handle spanning
 * head[0], the pages, and tail[0] fails the decode with or without the
 * head[0] bound. A 32-octet chunk keeps the handle in at most two.
 */
#define GSS_TEST_IN_CRED(_pos) {					\
	.desc = "chunk inside credential at " #_pos,			\
	.chunk = true, .pos = _pos, .len = XDR_UNIT * 8,		\
	.accept = false,						\
}

static const struct gss_test_layout gss_test_layouts[] = {
	{
		.desc = "contiguous",
		.accept = true,
	},
	{
		.desc = "chunk at end of credential",
		.chunk = true, .pos = GSS_TEST_CRED_END, .len = XDR_UNIT * 2,
		.accept = true,
	},
	{
		.desc = "chunk past end of credential",
		.chunk = true, .pos = GSS_TEST_CRED_END + XDR_UNIT * 2,
		.len = XDR_UNIT * 2,
		.accept = true,
	},
	{
		.desc = "length word in chunk, credential ends in tail",
		.chunk = true, .pos = GSS_TEST_LEN_WORD, .len = XDR_UNIT * 2,
		.accept = false,
	},
	{
		.desc = "length word in chunk, credential ends in chunk",
		.chunk = true, .pos = GSS_TEST_LEN_WORD, .len = XDR_UNIT * 16,
		.accept = false,
	},
	{
		.desc = "empty chunk at length word",
		.chunk = true, .pos = GSS_TEST_LEN_WORD, .len = 0,
		.accept = false,
	},
	{
		.desc = "chunk before length word",
		.chunk = true, .pos = XDR_UNIT * 2, .len = XDR_UNIT * 2,
		.accept = false,
	},
	{
		.desc = "chunk from 8 through length word",
		.chunk = true, .pos = XDR_UNIT * 2, .len = XDR_UNIT * 6,
		.accept = false,
	},
	{
		.desc = "chunk from 8 holds credential",
		.chunk = true, .pos = XDR_UNIT * 2, .len = XDR_UNIT * 22,
		.accept = false,
	},
	GSS_TEST_IN_CRED(32),
	GSS_TEST_IN_CRED(36),
	GSS_TEST_IN_CRED(40),
	GSS_TEST_IN_CRED(44),
	GSS_TEST_IN_CRED(48),
	GSS_TEST_IN_CRED(52),
	GSS_TEST_IN_CRED(56),
	GSS_TEST_IN_CRED(60),
	GSS_TEST_IN_CRED(64),
	GSS_TEST_IN_CRED(68),
	GSS_TEST_IN_CRED(72),
};

KUNIT_ARRAY_PARAM_DESC(gss_test_layout, gss_test_layouts, desc);

static void gss_test_build_call(u8 *msg)
{
	__be32 *p = (__be32 *)msg;

	*p++ = cpu_to_be32(0x12345678);
	*p++ = cpu_to_be32(RPC_CALL);
	*p++ = cpu_to_be32(RPC_VERSION);
	*p++ = cpu_to_be32(100003);
	*p++ = cpu_to_be32(3);
	*p++ = cpu_to_be32(1);
	*p++ = cpu_to_be32(RPC_AUTH_GSS);
	*p++ = cpu_to_be32(GSS_TEST_BODY_LEN);
	*p++ = cpu_to_be32(RPC_GSS_VERSION);
	*p++ = cpu_to_be32(RPC_GSS_PROC_DATA);
	*p++ = cpu_to_be32(1);
	*p++ = cpu_to_be32(RPC_GSS_SVC_NONE);
	*p++ = cpu_to_be32(GSS_TEST_HANDLE_LEN);
	memset(p, 0xc5, GSS_TEST_HANDLE_LEN);
}

static void gss_test_free_page(void *page)
{
	__free_page(page);
}

static struct page *gss_test_alloc_page(struct kunit *test)
{
	struct page *page;

	page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	KUNIT_ASSERT_NOT_NULL(test, page);
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, gss_test_free_page,
						  page));
	return page;
}

static void gss_test_check_decode(struct kunit *test, struct xdr_buf *buf,
				  bool accept)
{
	struct rpc_gss_wire_cred gc;
	struct xdr_stream xdr;
	__be32 *rpcstart;
	unsigned int i;
	void *scratch;
	u32 word;

	scratch = kunit_kzalloc(test, RPC_MAX_AUTH_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, scratch);

	xdr_init_decode(&xdr, buf, buf->head[0].iov_base, NULL);
	/* A credential that crosses segments otherwise fails the decode. */
	xdr_set_scratch_buffer(&xdr, scratch, RPC_MAX_AUTH_SIZE);
	for (i = 0; i < GSS_TEST_LEN_WORD / XDR_UNIT; i++)
		KUNIT_ASSERT_EQ(test, xdr_stream_decode_u32(&xdr, &word), 0);

	KUNIT_EXPECT_EQ(test,
			svcauth_gss_decode_credbody(&xdr, &gc, &rpcstart),
			accept);
	if (accept) {
		KUNIT_EXPECT_PTR_EQ(test, rpcstart,
				    (__be32 *)buf->head[0].iov_base);
		KUNIT_EXPECT_EQ(test, gc.gc_ctx.len, GSS_TEST_HANDLE_LEN);
	}
}

static void gss_test_decode_credbody(struct kunit *test)
{
	const struct gss_test_layout *l = test->param_value;
	struct xdr_buf buf;
	struct page *page;
	u8 *msg, *recv;

	KUNIT_ASSERT_LE(test, l->pos + l->len, GSS_TEST_MSG_LEN);

	msg = kunit_kzalloc(test, GSS_TEST_MSG_LEN, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, msg);
	recv = kunit_kzalloc(test, GSS_TEST_MSG_LEN, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, recv);
	page = gss_test_alloc_page(test);

	gss_test_build_call(msg);

	memset(&buf, 0, sizeof(buf));
	buf.pages = &page;
	buf.len = GSS_TEST_MSG_LEN;
	buf.buflen = GSS_TEST_MSG_LEN;
	buf.head[0].iov_base = recv;
	if (!l->chunk) {
		memcpy(recv, msg, GSS_TEST_MSG_LEN);
		buf.head[0].iov_len = GSS_TEST_MSG_LEN;
		buf.tail[0].iov_base = recv + GSS_TEST_MSG_LEN;
	} else {
		memcpy(recv, msg, l->pos);
		memcpy(recv + l->pos, msg + l->pos + l->len,
		       GSS_TEST_MSG_LEN - l->pos - l->len);
		memcpy(page_address(page), msg + l->pos, l->len);
		buf.head[0].iov_len = l->pos;
		buf.page_len = l->len;
		buf.tail[0].iov_base = recv + l->pos;
		buf.tail[0].iov_len = GSS_TEST_MSG_LEN - l->pos - l->len;
	}

	gss_test_check_decode(test, &buf, l->accept);
}

/*
 * An RDMA_NOMSG call longer than a page, laid out as
 * svc_rdma_read_complete_pzrc() lays it out: the Read payload starts at
 * offset 0 of rq_pages[0], which becomes head[0], however large the
 * transport header is. That placement is what keeps a conforming RPC
 * header within head[0].
 */
static void gss_test_decode_credbody_pzrc(struct kunit *test)
{
	unsigned int readbytes = PAGE_SIZE + XDR_UNIT * 4;
	struct page *pages[2];
	struct xdr_buf buf;

	pages[0] = gss_test_alloc_page(test);
	pages[1] = gss_test_alloc_page(test);
	gss_test_build_call(page_address(pages[0]));

	memset(&buf, 0, sizeof(buf));
	buf.len = readbytes;
	buf.buflen = readbytes;
	buf.head[0].iov_base = page_address(pages[0]);
	buf.head[0].iov_len = min_t(size_t, PAGE_SIZE, readbytes);
	buf.pages = &pages[1];
	buf.page_len = readbytes - buf.head[0].iov_len;

	gss_test_check_decode(test, &buf, true);
}

static struct kunit_case svcauth_gss_test_cases[] = {
	KUNIT_CASE_PARAM(gss_test_decode_credbody,
			 gss_test_layout_gen_params),
	KUNIT_CASE(gss_test_decode_credbody_pzrc),
	{}
};

static struct kunit_suite svcauth_gss_test_suite = {
	.name = "svcauth_gss",
	.test_cases = svcauth_gss_test_cases,
};

kunit_test_suite(svcauth_gss_test_suite);

MODULE_DESCRIPTION("KUnit tests for the RPCSEC_GSS server credential decoder");
MODULE_LICENSE("GPL");
