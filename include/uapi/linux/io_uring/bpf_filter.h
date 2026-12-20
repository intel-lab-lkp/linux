/* SPDX-License-Identifier: (GPL-2.0 WITH Linux-syscall-note) OR MIT */
/*
 * Header file for the io_uring BPF filters.
 */
#ifndef LINUX_IO_URING_BPF_FILTER_H
#define LINUX_IO_URING_BPF_FILTER_H

#include <linux/types.h>

/*
 * Sockaddr context used by opcodes that pass a sockaddr to the kernel
 * (SEND, SEND_ZC, SENDMSG, SENDMSG_ZC and BIND).
 *
 * family is the address family supplied in the user sockaddr, zero
 * extended. It is not resolved against the socket and may differ from
 * the family the protocol ultimately uses to interpret the sockaddr.
 * The context does not expose the target socket's family, type or
 * protocol.
 *
 * flags is a bitmask of IO_URING_BPF_SOCKADDR_F_* values. If
 * IO_URING_BPF_SOCKADDR_F_ADDR_PRESENT is set, the request supplied a
 * non-empty sockaddr and addr_len is the length of the sockaddr copy
 * used by the request (at most 128 bytes). family is meaningful only
 * when addr_len is at least sizeof(sa_family_t). If ADDR_PRESENT is
 * clear, no address was supplied (e.g. SENDMSG without msg_name or
 * plain SEND) and family, port, addr_len and address are all zero.
 *
 * port and address fields are populated only for AF_INET (when
 * addr_len covers sizeof(struct sockaddr_in)) and AF_INET6 (when
 * addr_len covers the 24 bytes through sin6_addr); unpopulated fields
 * are zero. Explicit AF_UNSPEC keeps ADDR_PRESENT set, so it is
 * distinct from an omitted address. However, AF_UNSPEC with
 * ADDR_PRESENT set may still carry a destination or local address that
 * a protocol interprets (for example IPv4 bind accepts AF_UNSPEC and
 * binds the supplied port, and L2TPv6 sends to the supplied IPv6
 * address). Filters must reject AF_UNSPEC and any other family/layout
 * they do not understand instead of treating zero port/address as a
 * wildcard or connected send. BIND has no valid address-less form:
 * addr_len == 0 leaves ADDR_PRESENT clear and should be rejected, and
 * AF_UNSPEC with ADDR_PRESENT set must still be rejected as an unknown
 * family.
 *
 * port and v4_addr are network byte order. Filters may only issue
 * BPF_LD|BPF_W|BPF_ABS at 4-byte aligned offsets; load + mask for
 * sub-word fields.
 */
struct io_uring_bpf_sockaddr {
	__u32	family;
	__be16	port;
	__u8	flags;
	__u8	addr_len;
	union {
		__be32	v4_addr;
		__u8	v6_addr[16];
	};
};

enum {
	IO_URING_BPF_SOCKADDR_F_ADDR_PRESENT	= 1 << 0,
};

/*
 * Struct passed to filters.
 */
struct io_uring_bpf_ctx {
	__u64	user_data;
	__u8	opcode;
	__u8	sqe_flags;
	__u8	pdu_size;	/* size of aux data for filter */
	__u8	pad[5];
	union {
		struct {
			__u32	family;
			__u32	type;
			__u32	protocol;
		} socket;
		struct {
			__u64	flags;
			__u64	mode;
			__u64	resolve;
		} open;
		/*
		 * For CONNECT: fields are populated only when addr_len covers
		 * them; unpopulated fields are zero from the caller-side memset
		 * in io_uring_populate_bpf_ctx(). port and v4_addr are network
		 * byte order. Filters may only issue BPF_LD|BPF_W|BPF_ABS at
		 * 4-byte aligned offsets; load + mask for sub-word fields.
		 */
		struct {
			__u32	family;	/* sa_family_t zero-extended */
			__be16	port;
			__u8	pad[2];
			union {
				__be32	v4_addr;
				__u8	v6_addr[16];
			};
		} connect;
		/* SEND/SEND_ZC/SENDMSG/SENDMSG_ZC destination address */
		struct io_uring_bpf_sockaddr send;
		/* BIND local address */
		struct io_uring_bpf_sockaddr bind;
	};
};

enum {
	/*
	 * If set, any currently unset opcode will have a deny filter attached
	 */
	IO_URING_BPF_FILTER_DENY_REST	= 1,
	/*
	 * If set, if kernel and application don't agree on pdu_size for
	 * the given opcode, fail the registration of the filter.
	 */
	IO_URING_BPF_FILTER_SZ_STRICT	= 2,
};

struct io_uring_bpf_filter {
	__u32	opcode;		/* io_uring opcode to filter */
	__u32	flags;
	__u32	filter_len;	/* number of BPF instructions */
	__u8	pdu_size;	/* expected pdu size for opcode */
	__u8	resv[3];
	__u64	filter_ptr;	/* pointer to BPF filter */
	__u64	resv2[5];
};

enum {
	IO_URING_BPF_CMD_FILTER	= 1,
};

struct io_uring_bpf {
	__u16	cmd_type;	/* IO_URING_BPF_* values */
	__u16	cmd_flags;	/* none so far */
	__u32	resv;
	union {
		struct io_uring_bpf_filter	filter;
	};
};

#endif
