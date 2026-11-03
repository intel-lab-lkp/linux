/* SPDX-License-Identifier: GPL-2.0 */
/*
 * * Copyright (c) 2024, Oracle and/or its affiliates.
 */

#ifndef _LINUX_SUNRPC_RDMA_RN_H
#define _LINUX_SUNRPC_RDMA_RN_H

#include <rdma/ib_verbs.h>

struct rpc_xprt;

/**
 * struct rpcrdma_notification_ref - references acquired for a notification
 * @rr_owner: pinned notification owner, or NULL if not acquired
 * @rr_xprt: optional RPC transport reference, or NULL if not acquired
 *
 * The record is initialized to zero before rn_get(). Record all acquired
 * references here, including on partial failure, for release by rn_put().
 */
struct rpcrdma_notification_ref {
	void			*rr_owner;
	struct rpc_xprt		*rr_xprt;
};

/**
 * struct rpcrdma_notification - request removal notification
 * @rn_done: device removal callback
 * @rn_get: acquire references as described in rpcrdma_rn_register()
 * @rn_put: release references as described in rpcrdma_rn_register()
 * @rn_index: index of this notification in the device's XArray
 */
struct rpcrdma_notification {
	void			(*rn_done)(struct rpcrdma_notification *rn);
	bool			(*rn_get)(struct rpcrdma_notification *rn,
					  struct rpcrdma_notification_ref *ref);
	void			(*rn_put)(struct rpcrdma_notification_ref *ref);
	u32			rn_index;
};

int rpcrdma_rn_register(struct ib_device *device,
			struct rpcrdma_notification *rn,
			void (*done)(struct rpcrdma_notification *rn),
			bool (*get)(struct rpcrdma_notification *rn,
				    struct rpcrdma_notification_ref *ref),
			void (*put)(struct rpcrdma_notification_ref *ref));
void rpcrdma_rn_unregister(struct ib_device *device,
			   struct rpcrdma_notification *rn);
int rpcrdma_ib_client_register(void);
void rpcrdma_ib_client_unregister(void);

#endif /* _LINUX_SUNRPC_RDMA_RN_H */
