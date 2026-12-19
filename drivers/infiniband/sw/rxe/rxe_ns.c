/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */

#include <net/sock.h>
#include <net/netns/generic.h>
#include <net/net_namespace.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/skbuff.h>
#include <linux/pid_namespace.h>
#include <net/udp_tunnel.h>

#include "rxe.h"
#include "rxe_ns.h"

/*
 * Per network namespace data.
 *
 * The UDP tunnel sockets are shared by all rxe devices attached to the
 * namespace.  Their lifetime is tied to @devs (the set of attached rxe
 * devices), not to sk->sk_refcnt: the sockets exist iff @devs is not
 * empty.  @devs and the publication of rxe_sk4/rxe_sk6 are protected by
 * rxe_ns_mutex.  Lockless readers must use rcu_read_lock() and must not
 * use the socket after rcu_read_unlock() (UDP sockets are SOCK_RCU_FREE).
 */
struct rxe_ns_sock {
	struct sock __rcu *rxe_sk4;
	struct sock __rcu *rxe_sk6;
	struct list_head devs;
};

static DEFINE_MUTEX(rxe_ns_mutex);

/*
 * Index to store custom data for each network namespace.
 */
static unsigned int rxe_pernet_id;

static struct rxe_ns_sock *rxe_ns_sk(struct net *net)
{
	return net_generic(net, rxe_pernet_id);
}

/*
 * Called for every existing and added network namespaces
 */
static int rxe_ns_init(struct net *net)
{
	/* defer socket create in the namespace to the first
	 * device create.
	 */
	INIT_LIST_HEAD(&rxe_ns_sk(net)->devs);

	return 0;
}

/*
 * Unpublish both sockets and hand them back to the caller, which still
 * holds rxe_ns_mutex.  Deciding "I am the last user" stays atomic with
 * the unpublish, but the caller must drop rxe_ns_mutex before passing
 * the result to rxe_ns_finish_release() -- that step can block for a
 * full RCU grace period and must not hold a lock that cleanup_net()
 * (via rxe_ns_exit(), under pernet_ops_rwsem) or RTNL (via the
 * NETDEV_UNREGISTER notifier, via rxe_ns_detach()) may be waiting on.
 */
static void rxe_ns_unpublish(struct rxe_ns_sock *ns_sk, struct sock **sk4,
			     struct sock **sk6)
{
	lockdep_assert_held(&rxe_ns_mutex);

	*sk4 = rcu_replace_pointer(ns_sk->rxe_sk4, NULL,
				   lockdep_is_held(&rxe_ns_mutex));
	*sk6 = rcu_replace_pointer(ns_sk->rxe_sk6, NULL,
				   lockdep_is_held(&rxe_ns_mutex));
}

/*
 * Release sockets unpublished by rxe_ns_unpublish().  Called with
 * rxe_ns_mutex NOT held.  rxe_sk4 has no lockless reader anywhere in
 * this driver; only rxe_sk6 is read by rxe_find_route6() under
 * rcu_read_lock(), so the RCU grace period is only needed when sk6 is
 * present.
 */
static void rxe_ns_finish_release(struct sock *sk4, struct sock *sk6)
{
	if (!sk4 && !sk6)
		return;

	if (sk6)
		synchronize_rcu();

	if (sk4)
		udp_tunnel_sock_release(sk4);
	if (sk6)
		udp_tunnel_sock_release(sk6);
}

static void rxe_ns_exit(struct net *net)
{
	/* Called when the network namespace is removed, or for every
	 * namespace on module unload.  Devices that are still attached
	 * (e.g. their unregistration is queued, or ib_unregister_driver()
	 * did not go through dellink) are detached here, so that a later
	 * rxe_ns_detach() never dereferences the freed net.
	 */
	struct rxe_ns_sock *ns_sk = rxe_ns_sk(net);
	struct rxe_dev *rxe, *tmp;
	struct sock *sk4 = NULL, *sk6 = NULL;

	mutex_lock(&rxe_ns_mutex);
	list_for_each_entry_safe(rxe, tmp, &ns_sk->devs, ns_node) {
		list_del_init(&rxe->ns_node);
		rxe->ns_net = NULL;
	}
	rxe_ns_unpublish(ns_sk, &sk4, &sk6);
	mutex_unlock(&rxe_ns_mutex);

	rxe_ns_finish_release(sk4, sk6);
}

/*
 * callback to make the module network namespace aware
 */
static struct pernet_operations rxe_net_ops = {
	.init = rxe_ns_init,
	.exit = rxe_ns_exit,
	.id = &rxe_pernet_id,
	.size = sizeof(struct rxe_ns_sock),
};

/*
 * Attach @rxe to @net, creating the namespace sockets for the first
 * device.  Each successful call must be paired with rxe_ns_detach();
 * extra rxe_ns_detach() calls are harmless.
 */
int rxe_ns_attach(struct rxe_dev *rxe, struct net *net)
{
	struct rxe_ns_sock *ns_sk;
	struct socket *sock4, *sock6 = NULL;
	int err = 0;

	/*
	 * The caller holds a temporary reference on @net while this
	 * function runs (and until rxe_add() has completed).  The device
	 * itself must not keep a namespace reference: that would prevent
	 * cleanup_net() from ever tearing the namespace down while an rxe
	 * device is attached.  rxe_ns_exit() clears rxe->ns_net under
	 * rxe_ns_mutex before the namespace is freed.
	 */
	ns_sk = rxe_ns_sk(net);
	mutex_lock(&rxe_ns_mutex);
	if (WARN_ON_ONCE(rxe->ns_net)) {
		err = -EINVAL;
		goto out;
	}

	if (!list_empty(&ns_sk->devs))
		goto attach;

	sock4 = rxe_setup_udp_tunnel(net, htons(ROCE_V2_UDP_DPORT), false);
	if (IS_ERR(sock4)) {
		err = PTR_ERR(sock4);
		pr_err("Failed to create IPv4 UDP tunnel: %d\n", err);
		goto out;
	}

	if (IS_ENABLED(CONFIG_IPV6)) {
		sock6 = rxe_setup_udp_tunnel(net, htons(ROCE_V2_UDP_DPORT),
					     true);
		if (IS_ERR(sock6)) {
			err = PTR_ERR(sock6);
			sock6 = NULL;
			if (err != -EAFNOSUPPORT) {
				pr_err("Failed to create IPv6 UDP tunnel: %d\n",
				       err);
				udp_tunnel_sock_release(sock4->sk);
				goto out;
			}
			pr_warn("IPv6 is not supported, can not create a UDPv6 socket\n");
			err = 0;
		}
	}

	rcu_assign_pointer(ns_sk->rxe_sk4, sock4->sk);
	if (sock6)
		rcu_assign_pointer(ns_sk->rxe_sk6, sock6->sk);

attach:
	list_add_tail(&rxe->ns_node, &ns_sk->devs);
	rxe->ns_net = net;
out:
	mutex_unlock(&rxe_ns_mutex);
	return err;
}

/*
 * True if @rxe is attached to a namespace other than @net.  Reading
 * rxe->ns_net here under rxe_ns_mutex is required because all other
 * accesses to it (attach, detach, exit) use the same mutex, while the
 * post-registration recheck in rxe_net_add() holds only RTNL.
 */
bool rxe_ns_has_moved(struct rxe_dev *rxe, struct net *net)
{
	bool moved;

	mutex_lock(&rxe_ns_mutex);
	moved = rxe->ns_net && rxe->ns_net != net;
	mutex_unlock(&rxe_ns_mutex);

	return moved;
}

/* Drop @rxe's use of its namespace sockets.  Idempotent. */
void rxe_ns_detach(struct rxe_dev *rxe)
{
	struct rxe_ns_sock *ns_sk;
	struct sock *sk4 = NULL, *sk6 = NULL;

	mutex_lock(&rxe_ns_mutex);
	if (!rxe->ns_net) {
		mutex_unlock(&rxe_ns_mutex);
		return;
	}

	ns_sk = rxe_ns_sk(rxe->ns_net);
	list_del_init(&rxe->ns_node);
	rxe->ns_net = NULL;
	if (list_empty(&ns_sk->devs))
		rxe_ns_unpublish(ns_sk, &sk4, &sk6);
	mutex_unlock(&rxe_ns_mutex);

	rxe_ns_finish_release(sk4, sk6);
}

#if IS_ENABLED(CONFIG_IPV6)
/*
 * Caller must hold rcu_read_lock(); the returned socket (may be NULL)
 * must not be used after rcu_read_unlock() and no reference is taken.
 */
struct sock *rxe_ns_pernet_sk6_rcu(struct net *net)
{
	return rcu_dereference(rxe_ns_sk(net)->rxe_sk6);
}
#endif /* IPV6 */

int rxe_namespace_init(void)
{
	return register_pernet_subsys(&rxe_net_ops);
}

void rxe_namespace_exit(void)
{
	unregister_pernet_subsys(&rxe_net_ops);
}
