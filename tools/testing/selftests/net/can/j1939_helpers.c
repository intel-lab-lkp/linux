// SPDX-License-Identifier: (GPL-2.0-only OR BSD-3-Clause)
/* Code of the shared J1939 selftest helpers, see j1939_helpers.h. */
#include "j1939_helpers.h"

char CANIF[IFNAMSIZ];
char CANIF_RAW[IFNAMSIZ];
bool j1939_needs_raw;

int j1939_id_prio(canid_t id)
{
	return (id >> J1939_ID_PRIO_SHIFT) & J1939_ID_PRIO_MASK;
}

int j1939_id_pgn(canid_t id)
{
	return (id >> J1939_ID_PGN_SHIFT) & J1939_PGN_MAX;
}

int j1939_id_pf(canid_t id)
{
	return J1939_PF(j1939_id_pgn(id));
}

int j1939_id_ps(canid_t id)
{
	return j1939_id_pgn(id) & UINT8_MAX;
}

int j1939_id_sa(canid_t id)
{
	return id & UINT8_MAX;
}

bool j1939_is_data_frame(canid_t can_id)
{
	return (can_id & (CAN_EFF_FLAG | CAN_RTR_FLAG | CAN_ERR_FLAG)) ==
	       CAN_EFF_FLAG;
}

int j1939_timing_ms(int relaxed_ms, int strict_ms)
{
	return getenv("J1939_STRICT_TIMING") ? strict_ms : relaxed_ms;
}

static int if_index(const char *ifname)
{
	struct ifreq ifr = {};
	int s, idx = -1;

	s = socket(PF_CAN, SOCK_DGRAM, CAN_J1939);
	if (s < 0)
		return -1;
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
	if (ioctl(s, SIOCGIFINDEX, &ifr) >= 0)
		idx = ifr.ifr_ifindex;
	close(s);
	return idx;
}

int j1939_if_index(void)
{
	return if_index(CANIF);
}

int j1939_open_flags(int ifindex, name_t name, uint8_t sa,
		     pgn_t pgn, int flags)
{
	struct sockaddr_can addr = {
		.can_family = AF_CAN,
		.can_ifindex = ifindex,
	};
	int s, one = 1;

	s = socket(PF_CAN, SOCK_DGRAM, CAN_J1939);
	if (s < 0)
		return -1;

	if ((flags & J1939_OPEN_BCAST) &&
	    setsockopt(s, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one))) {
		close(s);
		return -1;
	}

	addr.can_addr.j1939.name = name;
	addr.can_addr.j1939.addr = sa;
	addr.can_addr.j1939.pgn = pgn;
	if (bind(s, (struct sockaddr *)&addr, sizeof(addr))) {
		close(s);
		return -1;
	}
	return s;
}

int j1939_open(int ifindex, uint8_t sa, pgn_t pgn)
{
	return j1939_open_flags(ifindex, J1939_NO_NAME, sa, pgn,
				J1939_OPEN_NONE);
}

bool j1939_connect_name_ok(int s, int ifindex, name_t name,
			   uint8_t da, pgn_t pgn)
{
	struct sockaddr_can addr = {
		.can_family = AF_CAN,
		.can_ifindex = ifindex,
	};

	addr.can_addr.j1939.name = name;
	addr.can_addr.j1939.addr = da;
	addr.can_addr.j1939.pgn = pgn;
	return !connect(s, (struct sockaddr *)&addr, sizeof(addr));
}

bool j1939_connect_ok(int s, int ifindex, uint8_t da, pgn_t pgn)
{
	return j1939_connect_name_ok(s, ifindex, J1939_NO_NAME, da, pgn);
}

void j1939_fill_sockaddr(struct sockaddr_can *addr, int ifindex,
			 name_t name, uint8_t da, pgn_t pgn)
{
	memset(addr, 0, sizeof(*addr));
	addr->can_family = AF_CAN;
	addr->can_ifindex = ifindex;
	addr->can_addr.j1939.name = name;
	addr->can_addr.j1939.addr = da;
	addr->can_addr.j1939.pgn = pgn;
}

ssize_t j1939_sendto_addr(int s, const void *buf, size_t len,
			  const struct sockaddr_can *dst)
{
	return sendto(s, buf, len, 0, (const struct sockaddr *)dst,
		      sizeof(*dst));
}

ssize_t j1939_sendto(int s, const void *buf, size_t len,
		     int ifindex, name_t name, uint8_t da,
		     pgn_t pgn)
{
	struct sockaddr_can dst;

	j1939_fill_sockaddr(&dst, ifindex, name, da, pgn);
	return j1939_sendto_addr(s, buf, len, &dst);
}

bool j1939_sendto_ok(int s, const void *buf, size_t len,
		     int ifindex, name_t name, uint8_t da,
		     pgn_t pgn)
{
	ssize_t want_len = len;

	return j1939_sendto(s, buf, len, ifindex, name, da, pgn) == want_len;
}

bool send_all_ok(int s, const void *buf, size_t len)
{
	ssize_t want_len = len;

	return send(s, buf, len, 0) == want_len;
}

bool write_all_ok(int fd, const void *buf, size_t len)
{
	ssize_t want_len = len;

	return write(fd, buf, len) == want_len;
}

bool read_all_ok(int fd, void *buf, size_t len)
{
	ssize_t want_len = len;

	return read(fd, buf, len) == want_len;
}

int open_raw_rcvbuf(int rcvbuf)
{
	struct sockaddr_can addr = {
		.can_family = AF_CAN,
	};
	int s;

	if (!j1939_needs_raw) {
		fprintf(stderr, "# %s: the test did not pass J1939_NEEDS_RAW\n",
			__func__);
		errno = EINVAL;
		return -1;
	}

	addr.can_ifindex = if_index(CANIF_RAW);

	s = socket(PF_CAN, SOCK_RAW, CAN_RAW);
	if (s < 0)
		return -1;

	if (rcvbuf != J1939_RAW_RCVBUF_DEFAULT &&
	    setsockopt(s, SOL_SOCKET, SO_RCVBUFFORCE, &rcvbuf, sizeof(rcvbuf)))
		fprintf(stderr, "# %s: SO_RCVBUFFORCE(%d) failed: %d\n",
			__func__, rcvbuf, errno);

	if (bind(s, (struct sockaddr *)&addr, sizeof(addr))) {
		close(s);
		return -1;
	}
	return s;
}

int open_raw(void)
{
	return open_raw_rcvbuf(J1939_RAW_RCVBUF_DEFAULT);
}

ssize_t recv_timeout(int s, void *buf, size_t len,
		     int timeout_ms)
{
	struct pollfd pfd = { .fd = s, .events = POLLIN };

	if (poll(&pfd, 1, timeout_ms) <= 0)
		return -1;
	return recv(s, buf, len, 0);
}

bool recv_none_ok(int s)
{
	struct pollfd pfd = { .fd = s, .events = POLLIN };
	uint8_t drop;

	if (poll(&pfd, 1, J1939_NEG_RECV_TIMEOUT_MS) == 0)
		return true;
	recv(s, &drop, sizeof(drop), MSG_DONTWAIT);
	return false;
}

bool recvfrom_verify_ok(int s, const void *want, size_t len,
			int timeout_ms, struct sockaddr_can *src)
{
	struct pollfd pfd = { .fd = s, .events = POLLIN };
	socklen_t src_len = sizeof(*src);
	size_t rx_len = len + 1;
	uint8_t *rx_buf = malloc(rx_len);
	ssize_t want_len = len, n = -1;
	bool ok;

	if (!rx_buf)
		return false;

	if (poll(&pfd, 1, timeout_ms) > 0)
		n = recvfrom(s, rx_buf, rx_len, 0, (struct sockaddr *)src,
			     &src_len);
	ok = n == want_len && !memcmp(want, rx_buf, len);

	free(rx_buf);
	return ok;
}

bool recv_verify_ok(int s, const void *want, size_t len,
		    int timeout_ms)
{
	return recvfrom_verify_ok(s, want, len, timeout_ms, NULL);
}

bool send_recv_verify_ok(int tx, int rx, const void *buf,
			 size_t len, int timeout_ms)
{
	if (!send_all_ok(tx, buf, len))
		return false;
	return recv_verify_ok(rx, buf, len, timeout_ms);
}

bool recv_frame_ok(int raw, struct can_frame *frame,
		   int timeout_ms)
{
	ssize_t want_len = sizeof(*frame);

	return recv_timeout(raw, frame, sizeof(*frame), timeout_ms) == want_len;
}

canid_t j1939_canid(uint8_t prio, pgn_t pgn, uint8_t da,
		    uint8_t sa)
{
	canid_t id = CAN_EFF_FLAG | (prio << J1939_ID_PRIO_SHIFT) |
		     (pgn << J1939_ID_PGN_SHIFT) | sa;

	/* PDU1: the destination goes into the PS byte; PDU2 ignores da */
	if (J1939_IS_PDU1(pgn))
		id |= da << J1939_ID_PGN_SHIFT;
	return id;
}

void cm_dat_init(uint8_t *dat, uint8_t cmd)
{
	memset(dat, J1939_FILL_BYTE, CAN_MAX_DLEN);
	dat[J1939_CM_CMD_OFF] = cmd;
}

void put_le(uint8_t *p, uint32_t v, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		p[i] = v >> (CHAR_BIT * i);
}

uint32_t get_le(const uint8_t *p, size_t n)
{
	uint32_t v = 0;
	size_t i;

	for (i = 0; i < n; i++) {
		uint32_t byte = p[i];

		v |= byte << (CHAR_BIT * i);
	}
	return v;
}

void put_le16(uint8_t *p, uint16_t v)
{
	put_le(p, v, sizeof(v));
}

void put_le24(uint8_t *p, uint32_t v)
{
	put_le(p, v, J1939_LE24_LEN);
}

void put_le32(uint8_t *p, uint32_t v)
{
	put_le(p, v, sizeof(v));
}

uint16_t get_le16(const uint8_t *p)
{
	return get_le(p, sizeof(uint16_t));
}

uint32_t get_le24(const uint8_t *p)
{
	return get_le(p, J1939_LE24_LEN);
}

uint32_t get_le32(const uint8_t *p)
{
	return get_le(p, sizeof(uint32_t));
}

void put_pgn(uint8_t *dat, pgn_t pgn)
{
	put_le24(&dat[J1939_CM_PGN_OFF], pgn);
}

bool send_raw8_ok(int raw, uint8_t prio, pgn_t pgn, uint8_t da,
		  uint8_t sa, const uint8_t dat[CAN_MAX_DLEN])
{
	struct can_frame f = {};

	f.can_id = j1939_canid(prio, pgn, da, sa);
	f.can_dlc = CAN_MAX_DLEN;
	memcpy(f.data, dat, CAN_MAX_DLEN);
	return write_all_ok(raw, &f, sizeof(f));
}

size_t j1939_dt_chunk_len(size_t size, size_t off)
{
	size_t n = size - off;

	return n < J1939_DT_DATA_LEN ? n : J1939_DT_DATA_LEN;
}

bool send_dt_ok(int raw, uint8_t prio, pgn_t dt_pgn, uint8_t da,
		uint8_t sa, uint8_t seq, const uint8_t *payload,
		size_t off, size_t size)
{
	uint8_t dat[CAN_MAX_DLEN];

	/*
	 * off >= size would make the size_t subtraction size - off
	 * underflow.
	 */
	if (off >= size)
		return false;

	memset(dat, J1939_FILL_BYTE, sizeof(dat));
	dat[J1939_DT_SEQ_OFF] = seq;
	memcpy(&dat[J1939_DT_DATA_OFF], payload + off,
	       j1939_dt_chunk_len(size, off));
	return send_raw8_ok(raw, prio, dt_pgn, da, sa, dat);
}

long timespec_diff_ms(const struct timespec *a,
		      const struct timespec *b)
{
	return ((b->tv_sec - a->tv_sec) * NSEC_PER_SEC +
		(b->tv_nsec - a->tv_nsec)) / NSEC_PER_MSEC;
}

void deadline_after_ms(struct timespec *deadline, int timeout_ms)
{
	clock_gettime(CLOCK_MONOTONIC, deadline);
	deadline->tv_sec += timeout_ms / MSEC_PER_SEC;
	deadline->tv_nsec += (timeout_ms % MSEC_PER_SEC) * NSEC_PER_MSEC;
	if (deadline->tv_nsec >= NSEC_PER_SEC) {
		deadline->tv_sec++;
		deadline->tv_nsec -= NSEC_PER_SEC;
	}
}

bool recv_match_ok(int raw, int timeout_ms,
		   struct can_frame *frame,
		   bool (*match)(canid_t id, const void *ctx),
		   const void *ctx)
{
	struct pollfd pfd = { .fd = raw, .events = POLLIN };
	struct timespec now, deadline;
	int remaining = timeout_ms;

	deadline_after_ms(&deadline, timeout_ms);

	while (remaining > 0 && poll(&pfd, 1, remaining) > 0) {
		if (recv(raw, frame, sizeof(*frame), 0) < 0)
			return false;
		if (j1939_is_data_frame(frame->can_id) &&
		    match(frame->can_id, ctx))
			return true;
		clock_gettime(CLOCK_MONOTONIC, &now);
		remaining = timespec_diff_ms(&now, &deadline);
	}
	return false;
}

bool match_peer_dest(canid_t id, const void *ctx)
{
	const struct j1939_peer_match *m = ctx;

	return j1939_id_pf(id) == m->want_pf &&
	       j1939_id_ps(id) == m->want_da &&		/* destination */
	       j1939_id_sa(id) == m->want_sa;		/* source */
}

bool recv_for_peer_ok(int raw, uint8_t want_pf, uint8_t want_da,
		      uint8_t want_sa, struct can_frame *frame,
		      int timeout_ms)
{
	struct j1939_peer_match m = {
		.want_pf = want_pf, .want_da = want_da, .want_sa = want_sa,
	};

	return recv_match_ok(raw, timeout_ms, frame, match_peer_dest, &m);
}

bool recv_cm_cmd_ok(int raw, uint8_t want_pf, uint8_t want_da,
		    uint8_t want_sa, struct can_frame *frame,
		    int timeout_ms, uint8_t want_cmd)
{
	if (!recv_for_peer_ok(raw, want_pf, want_da, want_sa, frame,
			      timeout_ms))
		return false;
	return frame->data[J1939_CM_CMD_OFF] == want_cmd;
}

bool j1939_set_flag_ok(int s, int optname, int val)
{
	return setsockopt(s, SOL_CAN_J1939, optname, &val, sizeof(val)) >= 0;
}

bool errqueue_enable_ack_ok(int s)
{
	int tstamp_flags = SOF_TIMESTAMPING_TX_ACK;

	if (!j1939_set_flag_ok(s, SO_J1939_ERRQUEUE, 1))
		return false;

	return !setsockopt(s, SOL_SOCKET, SO_TIMESTAMPING, &tstamp_flags,
			   sizeof(tstamp_flags));
}

bool msg_has_tstamp_ack(struct msghdr *msg)
{
	struct cmsghdr *cmsg;

	for (cmsg = CMSG_FIRSTHDR(msg); cmsg; cmsg = CMSG_NXTHDR(msg, cmsg)) {
		struct sock_extended_err *serr;

		if (cmsg->cmsg_level != SOL_CAN_J1939 ||
		    cmsg->cmsg_type != SCM_J1939_ERRQUEUE)
			continue;

		serr = (struct sock_extended_err *)CMSG_DATA(cmsg);
		if (serr->ee_errno == ENOMSG &&
		    serr->ee_origin == SO_EE_ORIGIN_TIMESTAMPING &&
		    serr->ee_info == SCM_TSTAMP_ACK)
			return true;
	}
	return false;
}

bool errqueue_read_ack_ok(int s)
{
	struct pollfd pfd = { .fd = s, .events = POLLERR };
	union {
		char buf[CMSG_SPACE(sizeof(struct sock_extended_err))];
		struct cmsghdr align;	/* portable cmsg alignment */
	} ctrl;
	struct msghdr msg = {
		.msg_control = ctrl.buf,
		.msg_controllen = sizeof(ctrl.buf),
	};

	if (poll(&pfd, 1, J1939_RECV_TIMEOUT_MS) <= 0 ||
	    recvmsg(s, &msg, MSG_ERRQUEUE) < 0 ||
	    msg.msg_flags & MSG_CTRUNC)
		return false;

	return msg_has_tstamp_ack(&msg);
}

bool errqueue_empty_ok(int s)
{
	struct pollfd pfd = { .fd = s, .events = POLLERR };

	return poll(&pfd, 1, J1939_NEG_RECV_TIMEOUT_MS) == 0;
}

void fill_pattern(uint8_t *buf, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++)
		buf[i] = i ^ (i >> CHAR_BIT) ^ J1939_PATTERN_SEED;
}

bool can_proto_missing(int type, int proto)
{
	int probe = socket(PF_CAN, type, proto);

	if (probe < 0)
		return errno == EAFNOSUPPORT || errno == EPROTONOSUPPORT;

	close(probe);
	return false;
}
