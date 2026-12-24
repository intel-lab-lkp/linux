// SPDX-License-Identifier: GPL-2.0-or-later
/* QUIC kernel implementation
 *
 * This file is part of the QUIC kernel implementation
 *
 * These functions implement quic diag support.
 *
 * Written or modified by:
 *    Svyatoslav Nikolenko <nsvatoslav515@gmail.com>
 */

#include <linux/module.h>
#include <linux/inet_diag.h>
#include <linux/sock_diag.h>

#include "socket.h"

struct quic_diag_dump_ctx {
	u32 slot;
	u32 num;
	u8 table;
};

static bool quic_diag_addr_equal(const union quic_addr *a, const union quic_addr *b)
{
	if (a->sa.sa_family != b->sa.sa_family)
		return false;

	if (a->sa.sa_family == AF_INET)
		return a->v4.sin_port == b->v4.sin_port &&
		       a->v4.sin_addr.s_addr == b->v4.sin_addr.s_addr;

	if (a->sa.sa_family == AF_INET6)
		return a->v6.sin6_port == b->v6.sin6_port &&
		       ipv6_addr_equal(&a->v6.sin6_addr, &b->v6.sin6_addr);

	return false;
}

static struct sock *quic_diag_lookup_one(struct net *net,
					 const struct inet_diag_req_v2 *req)
{
	union quic_addr saddr = {}, daddr = {};
	bool listen = !req->id.idiag_dport;
	struct quic_shash_head *head;
	struct hlist_nulls_node *node;
	struct sock *sk = NULL, *tmp;
	struct quic_path_group *paths;
	unsigned int hash, seq;
	bool match;

	if (req->sdiag_family == AF_INET) {
		saddr.v4.sin_family = AF_INET;
		saddr.v4.sin_port = req->id.idiag_sport;
		saddr.v4.sin_addr.s_addr = req->id.idiag_src[0];
		daddr.v4.sin_family = AF_INET;
		daddr.v4.sin_port = req->id.idiag_dport;
		daddr.v4.sin_addr.s_addr = req->id.idiag_dst[0];
	} else if (req->sdiag_family == AF_INET6) {
		saddr.v6.sin6_family = AF_INET6;
		saddr.v6.sin6_port = req->id.idiag_sport;
		saddr.v6.sin6_addr = *(const struct in6_addr *)req->id.idiag_src;
		daddr.v6.sin6_family = AF_INET6;
		daddr.v6.sin6_port = req->id.idiag_dport;
		daddr.v6.sin6_addr = *(const struct in6_addr *)req->id.idiag_dst;
	} else {
		return NULL;
	}

	if (listen) {
		hash = quic_listen_sock_hash(net, ntohs(req->id.idiag_sport));
		head = quic_listen_sock_head(hash);
	} else {
		hash = quic_sock_hash(net, &saddr, &daddr);
		head = quic_sock_head(hash);
	}
	rcu_read_lock();
begin:
	sk_nulls_for_each_rcu(tmp, node, &head->head) {
		if (net != sock_net(tmp))
			continue;
		if (req->id.idiag_if && tmp->sk_bound_dev_if &&
		    tmp->sk_bound_dev_if != req->id.idiag_if)
			continue;
		paths = quic_paths(tmp);
		do {
			seq = read_seqcount_begin(&paths->path_seq);
			match = quic_diag_addr_equal(quic_path_saddr(paths, 0), &saddr);
			if (match && !listen)
				match = quic_diag_addr_equal(quic_path_daddr(paths, 0),
							     &daddr);
		} while (read_seqcount_retry(&paths->path_seq, seq));

		if (match) {
			sk = tmp;
			break;
		}
	}

	if (!sk && get_nulls_value(node) != hash)
		goto begin;

	if (sk && unlikely(!refcount_inc_not_zero(&sk->sk_refcnt)))
		sk = NULL;

	rcu_read_unlock();
	return sk;
}

static int quic_diag_dump_table(struct sk_buff *skb,
				struct netlink_callback *cb,
				const struct inet_diag_req_v2 *r,
				struct net *net, bool net_admin,
				struct quic_diag_dump_ctx *ctx,
				bool listen)
{
	u32 size, slot, s_slot, num, s_num;
	struct quic_shash_head *head;
	struct hlist_nulls_node *node;
	struct quic_path_group *paths;
	union quic_addr sa, da;
	unsigned int seq;
	__be16 sport, dport;
	struct sock *sk;
	int err;

	if (listen)
		size = quic_listen_sock_hash_size();
	else
		size = quic_sock_hash_size();

	s_slot = ctx->slot;
	s_num = ctx->num;

	for (slot = s_slot; slot < size; s_num = 0, slot++) {
		num = 0;
		if (listen)
			head = quic_listen_sock_head(slot);
		else
			head = quic_sock_head(slot);

		if (hlist_nulls_empty(&head->head))
			continue;

		spin_lock_bh(&head->lock);
		sk_nulls_for_each(sk, node, &head->head) {
			if (net != sock_net(sk))
				continue;
			if (num < s_num)
				goto next;
			if (!(r->idiag_states & (1 << sk->sk_state)))
				goto next;
			if (r->sdiag_family != AF_UNSPEC &&
			    sk->sk_family != r->sdiag_family)
				goto next;
			if (r->id.idiag_sport || r->id.idiag_dport) {
				paths = quic_paths(sk);
				do {
					seq = read_seqcount_begin(&paths->path_seq);
					sa = *quic_path_saddr(paths, 0);
					if (!listen)
						da = *quic_path_daddr(paths, 0);
				} while (read_seqcount_retry(&paths->path_seq, seq));

				if (sa.sa.sa_family == AF_INET)
					sport = sa.v4.sin_port;
				else if (sa.sa.sa_family == AF_INET6)
					sport = sa.v6.sin6_port;
				else
					sport = 0;

				if (listen)
					dport = 0;
				else if (da.sa.sa_family == AF_INET)
					dport = da.v4.sin_port;
				else if (da.sa.sa_family == AF_INET6)
					dport = da.v6.sin6_port;
				else
					dport = 0;

				if ((r->id.idiag_sport && r->id.idiag_sport != sport) ||
				    (r->id.idiag_dport && r->id.idiag_dport != dport))
					goto next;
			}
			if (!inet_diag_bc_sk(cb->data, sk))
				goto next;
			err = inet_sk_diag_fill(sk, NULL, skb, cb, r, NLM_F_MULTI, net_admin);
			if (err < 0) {
				spin_unlock_bh(&head->lock);
				ctx->slot = slot;
				ctx->num = num;
				return err;
			}
next:
			num++;
		}
		spin_unlock_bh(&head->lock);
	}
	return 0;
}

static void quic_diag_dump(struct sk_buff *skb, struct netlink_callback *cb,
			   const struct inet_diag_req_v2 *r)
{
	bool net_admin = netlink_net_capable(cb->skb, CAP_NET_ADMIN);
	struct net *net = sock_net(skb->sk);
	struct quic_diag_dump_ctx *ctx = (void *)cb->ctx;

	BUILD_BUG_ON(sizeof(*ctx) > sizeof(cb->ctx));

	if (ctx->table == 0) {
		if (quic_diag_dump_table(skb, cb, r, net, net_admin,
					 ctx, true) < 0)
			return;
		ctx->slot = 0;
		ctx->num = 0;
		ctx->table = 1;
	}
	if (ctx->table == 1) {
		if (quic_diag_dump_table(skb, cb, r, net, net_admin,
					 ctx, false) < 0)
			return;
		ctx->table = 2;
	}
}

static int quic_diag_dump_one(struct netlink_callback *cb,
			      const struct inet_diag_req_v2 *req)
{
	struct sk_buff *in_skb = cb->skb;
	struct sock *sk = NULL;
	struct sk_buff *rep;
	struct net *net;
	int err;

	net = sock_net(in_skb->sk);
	if (req->sdiag_family != AF_INET && req->sdiag_family != AF_INET6)
		return -EINVAL;

	sk = quic_diag_lookup_one(net, req);

	err = -ENOENT;
	if (!sk)
		goto out_nosk;

	err = sock_diag_check_cookie(sk, req->id.idiag_cookie);
	if (err)
		goto out;

	err = -ENOMEM;
	rep = nlmsg_new(nla_total_size(sizeof(struct inet_diag_msg)) +
			inet_diag_msg_attrs_size() +
			nla_total_size(sizeof(struct inet_diag_meminfo)) + 64,
			GFP_KERNEL);
	if (!rep)
		goto out;

	err = inet_sk_diag_fill(sk, NULL, rep, cb, req, 0,
				netlink_net_capable(in_skb, CAP_NET_ADMIN));
	if (err < 0) {
		WARN_ON(err == -EMSGSIZE);
		kfree_skb(rep);
		goto out;
	}
	err = nlmsg_unicast(net->diag_nlsk, rep, NETLINK_CB(in_skb).portid);

out:
	if (sk)
		sock_put(sk);
out_nosk:
	return err;
}

static void quic_diag_get_info(struct sock *sk, struct inet_diag_msg *r,
			       void *info)
{
	struct quic_path_group *paths = quic_paths(sk);
	bool listening = quic_is_listen(sk);
	union quic_addr sa, da;
	unsigned int seq;

	if (listening) {
		r->idiag_rqueue = READ_ONCE(sk->sk_ack_backlog);
		r->idiag_wqueue = READ_ONCE(sk->sk_max_ack_backlog);
	} else {
		r->idiag_rqueue = sk_rmem_alloc_get(sk);
		r->idiag_wqueue = sk_wmem_alloc_get(sk);
	}

	do {
		seq = read_seqcount_begin(&paths->path_seq);
		sa = *quic_path_saddr(paths, 0);
		if (!listening)
			da = *quic_path_daddr(paths, 0);
	} while (read_seqcount_retry(&paths->path_seq, seq));

	if (sa.sa.sa_family == AF_INET) {
		r->id.idiag_sport = sa.v4.sin_port;
		memset(&r->id.idiag_src, 0, sizeof(r->id.idiag_src));
		r->id.idiag_src[0] = sa.v4.sin_addr.s_addr;
	} else if (sa.sa.sa_family == AF_INET6) {
		r->id.idiag_sport = sa.v6.sin6_port;
		*(struct in6_addr *)r->id.idiag_src = sa.v6.sin6_addr;
	}

	if (!listening) {
		if (da.sa.sa_family == AF_INET) {
			r->id.idiag_dport = da.v4.sin_port;
			memset(&r->id.idiag_dst, 0, sizeof(r->id.idiag_dst));
			r->id.idiag_dst[0] = da.v4.sin_addr.s_addr;
		} else if (da.sa.sa_family == AF_INET6) {
			r->id.idiag_dport = da.v6.sin6_port;
			*(struct in6_addr *)r->id.idiag_dst = da.v6.sin6_addr;
		}
	}
}

static const struct inet_diag_handler quic_diag_handler = {
	.owner = THIS_MODULE,
	.dump = quic_diag_dump,
	.dump_one = quic_diag_dump_one,
	.idiag_get_info = quic_diag_get_info,
	.idiag_type = IPPROTO_QUIC,
	.idiag_info_size = 0,
};

static int __init quic_diag_init(void)
{
	return inet_diag_register(&quic_diag_handler);
}

static void __exit quic_diag_exit(void)
{
	inet_diag_unregister(&quic_diag_handler);
}

module_init(quic_diag_init);
module_exit(quic_diag_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("QUIC socket monitoring via SOCK_DIAG");
MODULE_ALIAS_NET_PF_PROTO_TYPE(PF_NETLINK, NETLINK_SOCK_DIAG, 2-261);
