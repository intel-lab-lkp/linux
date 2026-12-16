/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _IDPF_PSP_DEF_H_
#define _IDPF_PSP_DEF_H_

#include <linux/kref.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/timer.h>
#include <linux/workqueue.h>
#include <linux/net/intel/virtchnl2.h>
#include <net/psp.h>

#include "idpf_psp_virtchnl_def.h"

/* SA index widths supported by the driver, negotiated per adapter with
 * VIRTCHNL2_OP_CRYPTO_GET_CAPS, see idpf_psp_negotiate_caps().
 */
#define IDPF_PSP_SAIDX_WIDTH_21		21
#define IDPF_PSP_SAIDX_WIDTH_26		26

/* Largest SA index the driver supports. The SA indexes the CP returns are
 * checked against the width negotiated for the adapter before they are used,
 * see idpf_psp_saidx_ok().
 */
#define IDPF_PSP_IDX_MAX		(BIT(IDPF_PSP_SAIDX_WIDTH_26) - 1)
/* States of a TX key without a usable SA index, see struct idpf_psp_tx_key */
#define IDPF_PSP_IDX_NONE		(U32_MAX - 3)	/* no SA index */
#define IDPF_PSP_IDX_IN_PROG		(U32_MAX - 2)	/* insertion pending */
#define IDPF_PSP_IDX_ERROR		(U32_MAX - 1)	/* insertion failed */
#define IDPF_PSP_IDX_DELETED		U32_MAX		/* key deleted */

/**
 * struct idpf_psp_tx_key - State of a PSP TX key
 * @ref: reference count, held by the PSP association, see
 *	 idpf_psp_tx_key_add(), and by the lists and the insert request the
 *	 key is on
 * @lock: protects @idx and @hw_idx updates, and @tx_queue
 * @idx: SA index the TX path uses, or IDPF_PSP_IDX_IN_PROG,
 *	 IDPF_PSP_IDX_ERROR or IDPF_PSP_IDX_DELETED. Read without @lock.
 * @hw_idx: SA index of the key in the SADB, IDPF_PSP_IDX_NONE if it has none
 * @spi: SPI of the key
 * @key: the key, wiped once copied into the insert request
 * @ins_node: entry in the insert queue, see idpf_psp_queue_insert()
 * @del_node: entry in the delete queue, see idpf_psp_queue_delete()
 * @del_single: delete @hw_idx in a request of its own, after a request that
 *		failed
 * @rcu: for freeing the key after the RCU readers of the TX path
 */
struct idpf_psp_tx_key {
	struct kref ref;
	spinlock_t lock;		/* protects the SA indexes and tx_queue */
	u32 idx;
	u32 hw_idx;
	__be32 spi;
	u8 key[VIRTCHNL2_PSP_KEY_SIZE_V0];
	struct list_head ins_node;
	struct list_head del_node;
	bool del_single;
	struct rcu_head rcu;
};

/**
 * struct idpf_psp_insert_req - VIRTCHNL2_OP_PSP_INSERT_KEYS request
 * @adapter: adapter the request was sent for
 * @num_keys: number of keys in the request
 * @keys: keys of the request in request order, with a reference each
 *
 * The request is the context of the response callback: it binds the response
 * to the keys it was sent for, see idpf_psp_insert_keys_cb().
 */
struct idpf_psp_insert_req {
	struct idpf_adapter *adapter;
	u32 num_keys;
	struct idpf_psp_tx_key *keys[] __counted_by(num_keys);
};

/**
 * struct idpf_psp_rx_key - PSP RX key allocated by the CP
 * @spi: SPI of the key
 * @generation: generation of the master key of the CP that derives the key
 * @key: the key
 */
struct idpf_psp_rx_key {
	__be32 spi;
	u32 generation;
	u8 key[VIRTCHNL2_PSP_KEY_SIZE_V0];
};

/**
 * struct idpf_adapter_psp - PSP offload state of an adapter
 * @enabled: PSP was negotiated with the CP in the last core init, see
 *	     idpf_is_psp_ena()
 * @sadb_entries: SADB size granted by VIRTCHNL2_OP_CRYPTO_GET_CAPS
 * @saidx_width: SA index width granted by VIRTCHNL2_OP_CRYPTO_GET_CAPS
 * @psp_caps: PSP capabilities granted by VIRTCHNL2_OP_PSP_GET_CAPS, see
 *	      enum virtchnl2_psp_caps
 * @vport_id: ID of adapter->vports[0] for the PSP requests. A copy, as the
 *	      requests are sent without vport_ctrl_lock, while a soft reset
 *	      rewrites the vport and a hard reset frees it. Set in
 *	      idpf_vport_alloc().
 * @generation: PSP device generation. A copy, as the PSP core overwrites the
 *		one of the PSP device before a key rotation.
 * @cp_gen: master key generation of the CP that @generation stands for, see
 *	    idpf_psp_gen_sync()
 * @cp_gen_valid: @cp_gen is set. The three are protected by the PSP device
 *		  lock.
 * @stats: last PSP device statistics read with
 *	   VIRTCHNL2_OP_GET_PSP_STATS, protected by the PSP device
 *	   lock, see idpf_psp_get_stats()
 * @initialized: the locks and lists below were initialized, the first time
 *		 PSP was negotiated
 * @del_lock: protects @del_list, @del_in_flight, @del_late and @del_stopped
 * @del_list: TX keys whose SA index is queued for deletion
 * @del_in_flight: a deletion request is in flight, see
 *		   idpf_send_delete_psp_keys()
 * @del_late: SA indexes reported deleted by late replies received while
 *	      @del_in_flight, beyond the ones counted as lost, see
 *	      idpf_psp_recv_late_reply()
 * @del_stopped: no deletion is queued, from idpf_psp_quiesce() until the next
 *		 core init
 * @wq: workqueue of @work
 * @work: sends the insertion and deletion requests
 * @insert_lock: protects @insert_req, @ins_list and @ins_queued
 * @insert_req: the VIRTCHNL2_OP_PSP_INSERT_KEYS request in flight, if any
 * @insert_timer: makes the mailbox task time out a lost insert request,
 *		  see idpf_psp_insert_timeout()
 * @ins_list: TX keys queued for insertion
 * @ins_queued: number of keys in @ins_list
 * @sadb_used: SADB entries used, or reserved by keys queued for insertion
 * @keys_allocated: RX keys allocated
 * @keys_inserted: TX keys inserted into the SADB
 * @insert_errors: TX keys whose insertion failed
 * @insert_late: SA indexes of late insertion replies, queued for deletion
 * @keys_removed: SA indexes deleted
 * @keys_lost: SA indexes that couldn't be deleted
 * @del_retries: SA indexes retried after a failed deletion request
 * @keys_refused: TX keys refused, SADB or insertion queue full
 * @psp_dev: the PSP device, see idpf_psp_register()
 * @caps: capabilities of @psp_dev
 */
struct idpf_adapter_psp {
	bool enabled;
	u32 sadb_entries;
	u8 saidx_width;
	u32 psp_caps;
	u32 vport_id;
	u8 generation;
	u32 cp_gen;
	bool cp_gen_valid;
	struct idpf_psp_dev_stats {
		u64 rx_packets;
		u64 rx_bytes;
		u64 rx_auth_fail;
		u64 rx_error;
		u64 rx_bad;
		u64 tx_packets;
		u64 tx_bytes;
		u64 tx_error;
		u64 tx_inv_sa;
	} stats;
	bool initialized;
	spinlock_t del_lock;		/* protects the deletions */
	struct list_head del_list;
	bool del_in_flight;
	u32 del_late;
	bool del_stopped;
	struct workqueue_struct *wq;
	struct delayed_work work;
	spinlock_t insert_lock;		/* protects the insertions */
	struct idpf_psp_insert_req *insert_req;
	struct timer_list insert_timer;
	struct list_head ins_list;
	u32 ins_queued;
	atomic_t sadb_used;
	atomic_t keys_allocated;
	atomic_t keys_inserted;
	atomic_t insert_errors;
	atomic_t insert_late;
	atomic_t keys_removed;
	atomic_t keys_lost;
	atomic_t del_retries;
	atomic_t keys_refused;
	struct psp_dev *psp_dev;
	struct psp_dev_caps caps;
};

#endif /* !_IDPF_PSP_DEF_H_ */
