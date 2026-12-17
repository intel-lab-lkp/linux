// SPDX-License-Identifier: GPL-2.0
/*
 * tc action for PSP tunnel mode.
 *
 * encap: give the packet PSP tunnel metadata, like tunnel_key set: a Tx
 *        association referenced by its ID, and the outer addresses. It is
 *        offload only, and requires skip_sw: a driver offloads it, with a
 *        redirect to the PSP tunnel device ("ip link add ... type psp"), as
 *        one encapsulation, and the device encrypts the packet.
 * decap: remove the PSP Rx state of a decrypted packet, so that the rule
 *        can redirect it, e.g. to a VF's representor. It is offload only
 *        too, but can't require skip_sw: it goes in the rules of the PSP
 *        tunnel device, which, like those of any tunnel device, can't be
 *        skip_sw. In software, it drops the packet. It takes no
 *        association. A rule which should only take the packets of one Rx
 *        SPI matches what they were decrypted with (flower psp_spi /
 *        psp_ver / psp_dev).
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/skbuff.h>
#include <net/netlink.h>
#include <net/pkt_cls.h>
#include <net/pkt_sched.h>
#include <net/psp/functions.h>
#include <net/tc_act/tc_psp.h>
#include <net/tc_wrapper.h>

static struct tc_action_ops act_psp_ops;

TC_INDIRECT_SCOPE int tcf_psp_act(struct sk_buff *skb,
				  const struct tc_action *a,
				  struct tcf_result *res)
{
	struct tcf_psp *p = to_psp(a);

	/* encap is skip_sw and never runs here. decap is offload only:
	 * what reaches it in software, it drops, so Rx forwarding only
	 * happens in hardware.
	 */
	tcf_lastuse_update(&p->tcf_tm);
	tcf_action_update_bstats(&p->common, skb);
	tcf_action_inc_drop_qstats(&p->common);

	return TC_ACT_SHOT;
}

static const struct nla_policy psp_policy[TCA_PSP_MAX + 1] = {
	[TCA_PSP_PARMS]		= NLA_POLICY_EXACT_LEN(sizeof(struct tc_psp)),
	[TCA_PSP_ACTION]	= NLA_POLICY_RANGE(NLA_U32, TCA_PSP_ACT_ENCAP,
						   TCA_PSP_ACT_DECAP),
	[TCA_PSP_ASSOC_ID]	= NLA_POLICY_MIN(NLA_U32, 1),
	[TCA_PSP_ENC_IPV4_SRC]	= { .type = NLA_U32 },
	[TCA_PSP_ENC_IPV4_DST]	= { .type = NLA_U32 },
	[TCA_PSP_ENC_IPV6_SRC]	= NLA_POLICY_EXACT_LEN(sizeof(struct in6_addr)),
	[TCA_PSP_ENC_IPV6_DST]	= NLA_POLICY_EXACT_LEN(sizeof(struct in6_addr)),
	[TCA_PSP_ENC_TOS]	= { .type = NLA_U8 },
	[TCA_PSP_ENC_TTL]	= { .type = NLA_U8 },
};

static void tcf_psp_release_params_rcu(struct rcu_head *head)
{
	struct tcf_psp_params *params = container_of(head, typeof(*params),
						     rcu);

	psp_assoc_put(params->pas);
	kfree(params);
}

static void tcf_psp_release_params(struct tcf_psp_params *params)
{
	if (params)
		call_rcu(&params->rcu, tcf_psp_release_params_rcu);
}

/* The outer header, from the encap attributes */
static int tcf_psp_parse_tun(struct nlattr **tb, struct ip_tunnel_info *tun,
			     struct netlink_ext_ack *extack)
{
	bool v4 = tb[TCA_PSP_ENC_IPV4_DST], v6 = tb[TCA_PSP_ENC_IPV6_DST];

	memset(tun, 0, sizeof(*tun));
	if (v4 == v6) {
		NL_SET_ERR_MSG(extack,
			       "PSP encap requires one outer destination, IPv4 or IPv6");
		return -EINVAL;
	}
	if ((v4 && tb[TCA_PSP_ENC_IPV6_SRC]) ||
	    (v6 && tb[TCA_PSP_ENC_IPV4_SRC])) {
		NL_SET_ERR_MSG(extack,
			       "PSP encap outer source and destination must be of the same family");
		return -EINVAL;
	}

	tun->mode = IP_TUNNEL_INFO_TX;
	if (v4) {
		tun->key.u.ipv4.dst = nla_get_in_addr(tb[TCA_PSP_ENC_IPV4_DST]);
		if (tb[TCA_PSP_ENC_IPV4_SRC])
			tun->key.u.ipv4.src =
				nla_get_in_addr(tb[TCA_PSP_ENC_IPV4_SRC]);
	} else {
		tun->mode |= IP_TUNNEL_INFO_IPV6;
		tun->key.u.ipv6.dst = nla_get_in6_addr(tb[TCA_PSP_ENC_IPV6_DST]);
		if (tb[TCA_PSP_ENC_IPV6_SRC])
			tun->key.u.ipv6.src =
				nla_get_in6_addr(tb[TCA_PSP_ENC_IPV6_SRC]);
	}
	tun->key.tos = nla_get_u8_default(tb[TCA_PSP_ENC_TOS], 0);
	tun->key.ttl = nla_get_u8_default(tb[TCA_PSP_ENC_TTL], 0);
	tun->key.tp_dst = htons(PSP_DEFAULT_UDP_PORT);

	return 0;
}

static bool tcf_psp_has_tun_attr(struct nlattr **tb)
{
	return tb[TCA_PSP_ENC_IPV4_SRC] || tb[TCA_PSP_ENC_IPV4_DST] ||
	       tb[TCA_PSP_ENC_IPV6_SRC] || tb[TCA_PSP_ENC_IPV6_DST] ||
	       tb[TCA_PSP_ENC_TOS] || tb[TCA_PSP_ENC_TTL];
}

static int tcf_psp_init(struct net *net, struct nlattr *nla,
			struct nlattr *est, struct tc_action **a,
			struct tcf_proto *tp, u32 flags,
			struct netlink_ext_ack *extack)
{
	struct tc_action_net *tn = net_generic(net, act_psp_ops.net_id);
	bool bind = flags & TCA_ACT_FLAGS_BIND;
	struct nlattr *tb[TCA_PSP_MAX + 1];
	struct tcf_psp_params *params_new;
	struct tcf_chain *goto_ch = NULL;
	struct ip_tunnel_info tun = {};
	struct psp_assoc *pas = NULL;
	struct tc_psp *parm;
	bool exists = false;
	int ret = 0, err;
	struct tcf_psp *p;
	u32 psp_action;
	u32 index;

	if (!nla) {
		NL_SET_ERR_MSG(extack, "PSP action requires attributes");
		return -EINVAL;
	}

	err = nla_parse_nested(tb, TCA_PSP_MAX, nla, psp_policy, extack);
	if (err < 0)
		return err;

	if (!tb[TCA_PSP_PARMS]) {
		NL_SET_ERR_MSG(extack, "Missing PSP action parameters");
		return -EINVAL;
	}

	parm = nla_data(tb[TCA_PSP_PARMS]);
	index = parm->index;
	err = tcf_idr_check_alloc(tn, &index, a, bind);
	if (err < 0)
		return err;
	exists = err;
	if (exists && bind)
		return ACT_P_BOUND;

	/* Drivers offload a filter with its actions: replacing an action by
	 * itself wouldn't update them. Replace the filter instead.
	 */
	if (exists) {
		if (flags & TCA_ACT_FLAGS_REPLACE) {
			NL_SET_ERR_MSG(extack,
				       "PSP actions can't be replaced, replace the filter instead");
			ret = -EOPNOTSUPP;
		} else {
			NL_SET_ERR_MSG(extack, "PSP action already exists");
			ret = -EEXIST;
		}
		goto err_out;
	}

	if (NL_REQ_ATTR_CHECK(extack, nla, tb, TCA_PSP_ACTION)) {
		NL_SET_ERR_MSG(extack, "Missing PSP action, encap or decap");
		ret = -EINVAL;
		goto err_out;
	}
	psp_action = nla_get_u32(tb[TCA_PSP_ACTION]);

	switch (psp_action) {
	case TCA_PSP_ACT_ENCAP:
		if (NL_REQ_ATTR_CHECK(extack, nla, tb, TCA_PSP_ASSOC_ID)) {
			NL_SET_ERR_MSG(extack, "Missing PSP association ID");
			ret = -EINVAL;
			goto err_out;
		}
		ret = tcf_psp_parse_tun(tb, &tun, extack);
		if (ret)
			goto err_out;
		/* Offload only: a skip_sw action never runs in software, and
		 * act_api refuses to bind it to a filter which isn't skip_sw
		 */
		if (!(flags & TCA_ACT_FLAGS_SKIP_SW)) {
			NL_SET_ERR_MSG(extack,
				       "PSP encap is offload only: it requires skip_sw");
			ret = -EOPNOTSUPP;
			goto err_out;
		}
		pas = psp_assoc_get_by_id(net,
					  nla_get_u32(tb[TCA_PSP_ASSOC_ID]));
		if (!pas) {
			NL_SET_ERR_MSG_ATTR(extack, tb[TCA_PSP_ASSOC_ID],
					    "PSP association not found");
			ret = -ENOENT;
			goto err_out;
		}
		break;
	case TCA_PSP_ACT_DECAP:
		if (tb[TCA_PSP_ASSOC_ID] || tcf_psp_has_tun_attr(tb)) {
			NL_SET_ERR_MSG(extack,
				       "decap takes no PSP association or outer header");
			ret = -EINVAL;
			goto err_out;
		}
		break;
	}

	ret = tcf_idr_create(tn, index, est, a, &act_psp_ops, bind, flags);
	if (ret)
		goto release_pas;
	ret = ACT_P_CREATED;

	err = tcf_action_check_ctrlact(parm->action, tp, &goto_ch, extack);
	if (err < 0) {
		ret = err;
		exists = true;
		goto release_pas;
	}
	p = to_psp(*a);

	params_new = kzalloc_obj(*params_new);
	if (!params_new) {
		ret = -ENOMEM;
		exists = true;
		goto put_chain;
	}
	params_new->action = parm->action;
	params_new->psp_action = psp_action;
	params_new->pas = pas;
	params_new->tun = tun;

	spin_lock_bh(&p->tcf_lock);
	goto_ch = tcf_action_set_ctrlact(*a, parm->action, goto_ch);
	params_new = rcu_replace_pointer(p->params, params_new,
					 lockdep_is_held(&p->tcf_lock));
	spin_unlock_bh(&p->tcf_lock);

	tcf_psp_release_params(params_new);
	if (goto_ch)
		tcf_chain_put_by_act(goto_ch);

	return ret;

put_chain:
	if (goto_ch)
		tcf_chain_put_by_act(goto_ch);
release_pas:
	psp_assoc_put(pas);
err_out:
	if (exists)
		tcf_idr_release(*a, bind);
	else
		tcf_idr_cleanup(tn, index);
	return ret;
}

static void tcf_psp_cleanup(struct tc_action *a)
{
	struct tcf_psp *p = to_psp(a);

	tcf_psp_release_params(rcu_dereference_protected(p->params, 1));
}

static int tcf_psp_dump_tun(struct sk_buff *skb,
			    const struct tcf_psp_params *params)
{
	const struct ip_tunnel_key *key = &params->tun.key;

	if (nla_put_u32(skb, TCA_PSP_ASSOC_ID, params->pas->id))
		return -EMSGSIZE;

	if (ip_tunnel_info_af(&params->tun) == AF_INET) {
		if (nla_put_in_addr(skb, TCA_PSP_ENC_IPV4_DST, key->u.ipv4.dst) ||
		    (key->u.ipv4.src &&
		     nla_put_in_addr(skb, TCA_PSP_ENC_IPV4_SRC,
				     key->u.ipv4.src)))
			return -EMSGSIZE;
	} else {
		if (nla_put_in6_addr(skb, TCA_PSP_ENC_IPV6_DST,
				     &key->u.ipv6.dst) ||
		    (!ipv6_addr_any(&key->u.ipv6.src) &&
		     nla_put_in6_addr(skb, TCA_PSP_ENC_IPV6_SRC,
				      &key->u.ipv6.src)))
			return -EMSGSIZE;
	}

	if (nla_put_u8(skb, TCA_PSP_ENC_TOS, key->tos) ||
	    nla_put_u8(skb, TCA_PSP_ENC_TTL, key->ttl))
		return -EMSGSIZE;

	return 0;
}

static int tcf_psp_dump(struct sk_buff *skb, struct tc_action *a,
			int bind, int ref)
{
	unsigned char *b = skb_tail_pointer(skb);
	struct tcf_psp *p = to_psp(a);
	struct tcf_psp_params *params;
	struct tc_psp opt = {
		.index    = p->tcf_index,
		.refcnt   = refcount_read(&p->tcf_refcnt) - ref,
		.bindcnt  = atomic_read(&p->tcf_bindcnt) - bind,
	};
	struct tcf_t t;

	rcu_read_lock();
	params = rcu_dereference(p->params);
	opt.action = params->action;

	if (nla_put(skb, TCA_PSP_PARMS, sizeof(opt), &opt) ||
	    nla_put_u32(skb, TCA_PSP_ACTION, params->psp_action))
		goto nla_put_failure;

	if (params->pas && tcf_psp_dump_tun(skb, params))
		goto nla_put_failure;

	tcf_tm_dump(&t, &p->tcf_tm);
	if (nla_put_64bit(skb, TCA_PSP_TM, sizeof(t), &t, TCA_PSP_PAD))
		goto nla_put_failure;
	rcu_read_unlock();

	return skb->len;

nla_put_failure:
	rcu_read_unlock();
	nlmsg_trim(skb, b);
	return -1;
}

static size_t tcf_psp_get_fill_size(const struct tc_action *act)
{
	return nla_total_size(sizeof(struct tc_psp))
		+ nla_total_size(sizeof(u32)) /* TCA_PSP_ACTION */
		+ nla_total_size(sizeof(u32)) /* TCA_PSP_ASSOC_ID */
		+ 2 * nla_total_size(sizeof(struct in6_addr)) /* ENC_*_SRC/DST */
		+ nla_total_size(sizeof(u8)) /* TCA_PSP_ENC_TOS */
		+ nla_total_size(sizeof(u8)); /* TCA_PSP_ENC_TTL */
}

static void tcf_psp_stats_update(struct tc_action *a, u64 bytes, u64 packets,
				 u64 drops, u64 lastuse, bool hw)
{
	struct tcf_psp *p = to_psp(a);
	struct tcf_t *tm = &p->tcf_tm;

	tcf_action_update_stats(a, bytes, packets, drops, hw);
	tm->lastuse = max_t(u64, tm->lastuse, lastuse);
}

/* What an offloaded encap entry holds until its destructor */
struct tcf_psp_offload {
	struct psp_assoc	*pas;
	struct ip_tunnel_info	tun;
};

static void tcf_psp_offload_destructor(void *priv)
{
	struct tcf_psp_offload *o = priv;

	psp_assoc_put(o->pas);
	kfree(o);
}

static int tcf_psp_offload_act_setup(struct tc_action *act, void *entry_data,
				     u32 *index_inc, bool bind,
				     struct netlink_ext_ack *extack)
{
	struct flow_action_entry *entry = entry_data;
	struct tcf_psp *p = to_psp(act);
	struct tcf_psp_offload *o = NULL;
	struct tcf_psp_params *params;
	bool encap;

	/* Only in a filter, which goes to drivers which handle PSP */
	if (!bind) {
		NL_SET_ERR_MSG_MOD(extack, "psp can only be offloaded in a filter");
		return -EOPNOTSUPP;
	}

	/* Only encap has an association and outer addresses to pass on */
	rcu_read_lock();
	params = rcu_dereference(p->params);
	encap = params->psp_action == TCA_PSP_ACT_ENCAP;
	if (encap) {
		o = kzalloc_obj(*o, GFP_ATOMIC);
		if (o) {
			o->pas = psp_assoc_hold(params->pas);
			o->tun = params->tun;
		}
	}
	rcu_read_unlock();

	if (encap && !o)
		return -ENOMEM;

	if (o) {
		entry->id = FLOW_ACTION_PSP_ENCAP;
		entry->psp.pas = o->pas;
		entry->psp.tun_info = &o->tun;
		entry->destructor = tcf_psp_offload_destructor;
		entry->destructor_priv = o;
	} else {
		entry->id = FLOW_ACTION_PSP_DECAP;
		entry->psp.pas = NULL;
		entry->psp.tun_info = NULL;
	}
	*index_inc = 1;

	return 0;
}

static struct tc_action_ops act_psp_ops = {
	.kind		=	"psp",
	.id		=	TCA_ID_PSP,
	.owner		=	THIS_MODULE,
	.act		=	tcf_psp_act,
	.dump		=	tcf_psp_dump,
	.init		=	tcf_psp_init,
	.cleanup	=	tcf_psp_cleanup,
	.get_fill_size	=	tcf_psp_get_fill_size,
	.stats_update	=	tcf_psp_stats_update,
	.offload_act_setup =	tcf_psp_offload_act_setup,
	.size		=	sizeof(struct tcf_psp),
};
MODULE_ALIAS_NET_ACT("psp");

static __net_init int psp_init_net(struct net *net)
{
	struct tc_action_net *tn = net_generic(net, act_psp_ops.net_id);

	return tc_action_net_init(net, tn, &act_psp_ops);
}

static void __net_exit psp_exit_net(struct list_head *net_list)
{
	tc_action_net_exit(net_list, act_psp_ops.net_id);
}

static struct pernet_operations psp_net_ops = {
	.init = psp_init_net,
	.exit_batch = psp_exit_net,
	.id   = &act_psp_ops.net_id,
	.size = sizeof(struct tc_action_net),
};

static int __init psp_init_module(void)
{
	return tcf_register_action(&act_psp_ops, &psp_net_ops);
}

static void __exit psp_cleanup_module(void)
{
	tcf_unregister_action(&act_psp_ops, &psp_net_ops);
}

module_init(psp_init_module);
module_exit(psp_cleanup_module);

MODULE_DESCRIPTION("PSP tunnel tc action");
MODULE_LICENSE("GPL");
