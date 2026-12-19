/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */

#ifndef RXE_NS_H
#define RXE_NS_H

struct rxe_dev;

int rxe_ns_attach(struct rxe_dev *rxe, struct net *net);
void rxe_ns_detach(struct rxe_dev *rxe);
bool rxe_ns_has_moved(struct rxe_dev *rxe, struct net *net);

#if IS_ENABLED(CONFIG_IPV6)
struct sock *rxe_ns_pernet_sk6_rcu(struct net *net);
#else /* IPv6 */
static inline struct sock *rxe_ns_pernet_sk6_rcu(struct net *net)
{
	return NULL;
}
#endif /* IPv6 */

int rxe_namespace_init(void);
void rxe_namespace_exit(void);

#endif /* RXE_NS_H */
