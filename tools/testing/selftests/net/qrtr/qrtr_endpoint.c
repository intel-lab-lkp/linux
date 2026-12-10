// SPDX-License-Identifier: GPL-2.0
/*
 * Tests for QRTR frame validation in qrtr_endpoint_post().
 *
 * /dev/qrtr-tun (CONFIG_QRTR_TUN) lets userspace act as a QRTR endpoint:
 * a write() is copied and handed to qrtr_endpoint_post(), so its length and
 * header checks (apart from len == 0, which qrtr-tun rejects itself) are
 * reachable from here with no Qualcomm hardware. A rejected frame makes
 * write() fail with EINVAL; an accepted one returns the full length.
 *
 * Where possible, each rejected frame below fails only the check its test is
 * named for, so removing that check makes the test fail. That is not possible
 * for the version 1 and version 2 header length checks, nor on 64-bit for the
 * size-larger-than-frame check: other length checks reject the same frames,
 * so removing one of them does not change what write() returns. Those tests
 * still check that such frames are refused.
 *
 * On-wire header fields are little endian, and qrtr_endpoint_post() reads the
 * version from the first byte of the frame and decodes the rest with
 * le32_to_cpu()/le16_to_cpu(), so every multi-byte field is built with
 * htole32()/htole16() rather than in host order.
 */

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include <linux/qrtr.h>
#include <sys/socket.h>

#include "../../kselftest_harness.h"

/* From net/qrtr/af_qrtr.c */
#define QRTR_PROTO_VER_1	1
#define QRTR_PROTO_VER_2	3
#define QRTR_PORT_CTRL_LEGACY	0xffff

/*
 * The node id the test endpoint claims. Accepted frames make the kernel assign
 * it to the qrtr-tun endpoint, even if another node already has it, so it must
 * not be the id of a real remote processor on a Qualcomm board. Those ids come
 * from firmware and are small; use one near the top of the 16-bit node fields
 * of a version 2 header instead.
 */
#define TEST_SRC_NODE		0xfff0

/*
 * An ordinary (non-control) port, inside the unprivileged ephemeral range,
 * for a frame that needs no socket bound to its destination.
 */
#define TEST_NORMAL_PORT	0x4321

struct qrtr_hdr_v1 {
	__le32 version;
	__le32 type;
	__le32 src_node_id;
	__le32 src_port_id;
	__le32 confirm_rx;
	__le32 size;
	__le32 dst_node_id;
	__le32 dst_port_id;
} __attribute__((packed));

struct qrtr_hdr_v2 {
	uint8_t version;
	uint8_t type;
	uint8_t flags;
	uint8_t optlen;
	__le32 size;
	__le16 src_node_id;
	__le16 src_port_id;
	__le16 dst_node_id;
	__le16 dst_port_id;
};

/* One header plus one control packet: the smallest realistic valid frame. */
struct v1_frame {
	struct qrtr_hdr_v1 hdr;
	struct qrtr_ctrl_pkt pkt;
} __attribute__((packed));

static void v1_init(struct v1_frame *f, uint32_t type)
{
	memset(f, 0, sizeof(*f));
	f->hdr.version = htole32(QRTR_PROTO_VER_1);
	f->hdr.type = htole32(type);
	f->hdr.src_node_id = htole32(TEST_SRC_NODE);
	f->hdr.src_port_id = htole32(QRTR_PORT_CTRL);
	f->hdr.size = htole32(sizeof(f->pkt));
	f->hdr.dst_node_id = htole32(0);
	f->hdr.dst_port_id = htole32(QRTR_PORT_CTRL);
	f->pkt.cmd = htole32(type);
}

/*
 * Bind a fresh socket on the local node to a port the kernel picks, so no
 * other QRTR user can already hold it, and return the fd with the port in
 * *portp. bind() insists the address name the socket's own node, so that is
 * read back from the socket rather than assumed. Returns -1 only if no QRTR
 * socket can be created here, as outside the initial network namespace,
 * where /dev/qrtr-tun can still be opened; any other failure fails the test.
 */
static int qrtr_bind_local(struct __test_metadata *_metadata, uint32_t *portp)
{
	struct sockaddr_qrtr sq = {};
	socklen_t len = sizeof(sq);
	int fd;

	fd = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
	if (fd < 0 && errno == EAFNOSUPPORT)
		return -1;
	ASSERT_LE(0, fd);
	ASSERT_EQ(0, getsockname(fd, (struct sockaddr *)&sq, &len));

	sq.sq_port = 0;
	ASSERT_EQ(0, bind(fd, (struct sockaddr *)&sq, sizeof(sq)));

	len = sizeof(sq);
	ASSERT_EQ(0, getsockname(fd, (struct sockaddr *)&sq, &len));
	*portp = sq.sq_port;
	return fd;
}

FIXTURE(tun)
{
	int fd;
};

FIXTURE_SETUP(tun)
{
	self->fd = open("/dev/qrtr-tun", O_RDWR | O_NONBLOCK);
	if (self->fd < 0) {
		if (errno == ENOENT)
			SKIP(return,
			     "no /dev/qrtr-tun: modprobe qrtr-tun, or CONFIG_QRTR_TUN=n");
		if (errno == EACCES || errno == EPERM)
			SKIP(return, "/dev/qrtr-tun needs root");
		ASSERT_LE(0, self->fd);
	}
}

FIXTURE_TEARDOWN(tun)
{
	if (self->fd >= 0)
		close(self->fd);
}

/* Baseline: a well formed HELLO to the control port is accepted. */
TEST_F(tun, valid_hello)
{
	struct v1_frame f;

	v1_init(&f, QRTR_TYPE_HELLO);

	EXPECT_EQ((ssize_t)sizeof(f), write(self->fd, &f, sizeof(f)));
}

/*
 * A length that is not a multiple of four is rejected before anything else.
 * A version 1 frame cannot isolate that check, because its header is 32 bytes
 * and the length must equal the padded payload plus the header. A version 2
 * header with three option bytes can: the frame below is 16 + 3 + 20 bytes,
 * consistent with its declared size and addressed to the control port, so the
 * alignment check is the only thing that rejects it.
 */
TEST_F(tun, unaligned_length)
{
	uint8_t buf[sizeof(struct qrtr_hdr_v2) + 3 +
		    sizeof(struct qrtr_ctrl_pkt)] = {};
	struct qrtr_ctrl_pkt pkt = {};
	struct qrtr_hdr_v2 hdr = {};

	hdr.version = QRTR_PROTO_VER_2;
	hdr.type = QRTR_TYPE_HELLO;
	hdr.optlen = 3;
	hdr.size = htole32(sizeof(pkt));
	hdr.src_node_id = htole16(TEST_SRC_NODE);
	hdr.src_port_id = htole16((uint16_t)QRTR_PORT_CTRL);
	hdr.dst_port_id = htole16((uint16_t)QRTR_PORT_CTRL);
	pkt.cmd = htole32(QRTR_TYPE_HELLO);

	memcpy(buf, &hdr, sizeof(hdr));
	memcpy(buf + sizeof(hdr) + 3, &pkt, sizeof(pkt));

	EXPECT_EQ(-1, write(self->fd, buf, sizeof(buf)));
	EXPECT_EQ(EINVAL, errno);
}

/*
 * Only protocol versions 1 and 3 exist. Apart from the version byte both
 * frames are valid version 1 HELLOs, so an unknown version parsed as
 * version 1 would be accepted.
 */
TEST_F(tun, bad_version)
{
	struct v1_frame f;

	v1_init(&f, QRTR_TYPE_HELLO);
	f.hdr.version = htole32(2);
	EXPECT_EQ(-1, write(self->fd, &f, sizeof(f)));
	EXPECT_EQ(EINVAL, errno);

	v1_init(&f, QRTR_TYPE_HELLO);
	f.hdr.version = htole32(0xff);
	EXPECT_EQ(-1, write(self->fd, &f, sizeof(f)));
	EXPECT_EQ(EINVAL, errno);
}

/*
 * A frame shorter than the version 1 header cannot carry one. The size checks
 * reject these too, so without this check write() still fails, but the
 * header is read past the end of the frame (KASAN reports it).
 */
TEST_F(tun, truncated_v1_header)
{
	struct v1_frame f;
	size_t len;

	v1_init(&f, QRTR_TYPE_HELLO);

	for (len = 4; len < sizeof(struct qrtr_hdr_v1); len += 4) {
		EXPECT_EQ(-1, write(self->fd, &f, len));
		EXPECT_EQ(EINVAL, errno);
	}
}

/*
 * A frame shorter than the version 2 header cannot carry one. As above, the
 * size checks also reject these; this check is what stops the header being
 * read past the end of the frame.
 */
TEST_F(tun, truncated_v2_header)
{
	struct qrtr_hdr_v2 hdr = {};
	size_t len;

	hdr.version = QRTR_PROTO_VER_2;
	hdr.type = QRTR_TYPE_HELLO;

	for (len = 4; len < sizeof(hdr); len += 4) {
		EXPECT_EQ(-1, write(self->fd, &hdr, len));
		EXPECT_EQ(EINVAL, errno);
	}
}

/*
 * A declared payload size of zero is rejected. Only the header is written, so
 * the frame length equals the header length plus the (empty) padded payload
 * and the zero-size check is the only thing that rejects it.
 */
TEST_F(tun, zero_size)
{
	struct v1_frame f;

	v1_init(&f, QRTR_TYPE_HELLO);
	f.hdr.size = htole32(0);

	EXPECT_EQ(-1, write(self->fd, &f.hdr, sizeof(f.hdr)));
	EXPECT_EQ(EINVAL, errno);
}

/*
 * A declared size larger than the frame is rejected: it would over-read. The
 * frame is a bare header declaring a size just under 4 GiB. With a 32-bit
 * size_t, ALIGN(size, 4) wraps to 0, so the frame passes the frame length
 * check and only this check rejects it. On 64-bit the frame length check
 * rejects it as well, and no frame can tell the two checks apart.
 */
TEST_F(tun, size_exceeds_frame)
{
	struct v1_frame f;

	v1_init(&f, QRTR_TYPE_HELLO);
	f.hdr.size = htole32(0xfffffffd);

	EXPECT_EQ(-1, write(self->fd, &f.hdr, sizeof(f.hdr)));
	EXPECT_EQ(EINVAL, errno);
}

/* The frame length must be exactly the header plus the padded payload. */
TEST_F(tun, size_does_not_match_length)
{
	struct v1_frame f;

	v1_init(&f, QRTR_TYPE_HELLO);
	/* Fits in the frame, but leaves four unaccounted trailing bytes. */
	f.hdr.size = htole32(sizeof(f.pkt) - 4);

	EXPECT_EQ(-1, write(self->fd, &f, sizeof(f)));
	EXPECT_EQ(EINVAL, errno);
}

/*
 * NEW_SERVER and RESUME_TX are parsed as a struct qrtr_ctrl_pkt, so a
 * payload too small to hold one must be rejected rather than read past.
 */
TEST_F(tun, control_payload_too_small)
{
	struct {
		struct qrtr_hdr_v1 hdr;
		uint32_t body;
	} __attribute__((packed)) f;

	memset(&f, 0, sizeof(f));
	f.hdr.version = htole32(QRTR_PROTO_VER_1);
	f.hdr.src_node_id = htole32(TEST_SRC_NODE);
	f.hdr.src_port_id = htole32(QRTR_PORT_CTRL);
	f.hdr.size = htole32(sizeof(f.body));
	f.hdr.dst_port_id = htole32(QRTR_PORT_CTRL);

	f.hdr.type = htole32(QRTR_TYPE_NEW_SERVER);
	EXPECT_EQ(-1, write(self->fd, &f, sizeof(f)));
	EXPECT_EQ(EINVAL, errno);

	f.hdr.type = htole32(QRTR_TYPE_RESUME_TX);
	EXPECT_EQ(-1, write(self->fd, &f, sizeof(f)));
	EXPECT_EQ(EINVAL, errno);
}

/*
 * DATA addressed to an ordinary port is accepted and delivered. This is the
 * positive half of control_type_to_normal_port below: it shows that a frame
 * to a bound ordinary port does reach qrtr_port_lookup() and succeeds, so the
 * EINVAL that test expects can only come from the control-type check.
 */
TEST_F(tun, data_to_normal_port)
{
	struct v1_frame f;
	uint32_t port;
	int peer;

	peer = qrtr_bind_local(_metadata, &port);
	if (peer < 0)
		SKIP(return,
		     "AF_QIPCRTR sockets only exist in the initial network namespace");

	v1_init(&f, QRTR_TYPE_DATA);
	f.hdr.dst_port_id = htole32(port);

	EXPECT_EQ((ssize_t)sizeof(f), write(self->fd, &f, sizeof(f)));

	close(peer);
}

/*
 * RESUME_TX may be addressed to an ordinary port too. It is handed to the
 * flow control code rather than to a socket, so nothing needs to be bound.
 * Its payload is exactly one struct qrtr_ctrl_pkt, the smallest the control
 * payload check accepts.
 */
TEST_F(tun, resume_tx_to_normal_port)
{
	struct v1_frame f;

	v1_init(&f, QRTR_TYPE_RESUME_TX);
	f.hdr.dst_port_id = htole32(TEST_NORMAL_PORT);

	EXPECT_EQ((ssize_t)sizeof(f), write(self->fd, &f, sizeof(f)));
}

/*
 * Only DATA and RESUME_TX may be addressed to an ordinary port. A control
 * message aimed at a normal port is rejected.
 *
 * A socket must be bound to the destination port for this to mean anything:
 * with nothing bound, qrtr_port_lookup() fails and qrtr_endpoint_post()
 * returns -EINVAL from there instead, so the test would still pass if the
 * control-type check were removed.
 */
TEST_F(tun, control_type_to_normal_port)
{
	struct v1_frame f;
	uint32_t port;
	int peer;

	peer = qrtr_bind_local(_metadata, &port);
	if (peer < 0)
		SKIP(return,
		     "AF_QIPCRTR sockets only exist in the initial network namespace");

	v1_init(&f, QRTR_TYPE_HELLO);
	f.hdr.dst_port_id = htole32(port);

	EXPECT_EQ(-1, write(self->fd, &f, sizeof(f)));
	EXPECT_EQ(EINVAL, errno);

	close(peer);
}

/* The legacy 16-bit control port number is still understood. */
TEST_F(tun, legacy_control_port)
{
	struct v1_frame f;

	v1_init(&f, QRTR_TYPE_HELLO);
	f.hdr.dst_port_id = htole32(QRTR_PORT_CTRL_LEGACY);

	EXPECT_EQ((ssize_t)sizeof(f), write(self->fd, &f, sizeof(f)));
}

/* A version 2 header is accepted on its own terms. */
TEST_F(tun, valid_v2_hello)
{
	struct {
		struct qrtr_hdr_v2 hdr;
		struct qrtr_ctrl_pkt pkt;
	} f;

	memset(&f, 0, sizeof(f));
	f.hdr.version = QRTR_PROTO_VER_2;
	f.hdr.type = QRTR_TYPE_HELLO;
	f.hdr.size = htole32(sizeof(f.pkt));
	f.hdr.src_node_id = htole16(TEST_SRC_NODE);
	f.hdr.src_port_id = htole16((uint16_t)QRTR_PORT_CTRL);
	f.hdr.dst_port_id = htole16((uint16_t)QRTR_PORT_CTRL);
	f.pkt.cmd = htole32(QRTR_TYPE_HELLO);

	EXPECT_EQ((ssize_t)sizeof(f), write(self->fd, &f, sizeof(f)));
}

TEST_HARNESS_MAIN
