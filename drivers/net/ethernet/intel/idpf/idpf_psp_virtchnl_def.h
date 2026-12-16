/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _IDPF_PSP_VIRTCHNL_DEF_H_
#define _IDPF_PSP_VIRTCHNL_DEF_H_

#include <linux/net/intel/libie/controlq.h>
#include <linux/net/intel/virtchnl2.h>

/* Timeout of the asynchronous VIRTCHNL2_OP_PSP_INSERT_KEYS requests */
#define IDPF_VC_XN_PSP_RESPONSE_TIMEOUT_MSEC	(60 * 1000)

/* PSP key insertion and deletion requests must fit in one mailbox buffer,
 * which limits the number of TX keys and SA indexes per request.
 */
#define IDPF_PSP_INSERT_KEYS_MAX					\
	((LIBIE_CTLQ_MAX_BUF_LEN -					\
	  sizeof(struct virtchnl2_psp_insert_keys_request)) /		\
	 sizeof(struct virtchnl2_insert_psp_key))
#define IDPF_PSP_DELETE_KEYS_MAX					\
	((LIBIE_CTLQ_MAX_BUF_LEN -					\
	  sizeof(struct virtchnl2_psp_delete_keys_request)) /		\
	 sizeof(__le32))

#endif /* !_IDPF_PSP_VIRTCHNL_DEF_H_ */
