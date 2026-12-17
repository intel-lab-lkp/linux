// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * Copyright (c) 2020, Mellanox Technologies inc.  All rights reserved.
 */

#include <rdma/uverbs_std_types.h>
#include "rdma_core.h"
#include "uverbs.h"
#include "core_priv.h"

static int uverbs_free_qp(struct ib_uobject *uobject,
			  enum rdma_remove_reason why,
			  struct uverbs_attr_bundle *attrs)
{
	struct ib_qp *qp = uobject->object;
	struct ib_uqp_object *uqp =
		container_of(uobject, struct ib_uqp_object, uevent.uobject);
	int ret;

	/*
	 * If this is a user triggered destroy then do not allow destruction
	 * until the user cleans up all the mcast bindings. Unlike in other
	 * places we forcibly clean up the mcast attachments for !DESTROY
	 * because the mcast attaches are not ubojects and will not be
	 * destroyed by anything else during cleanup processing.
	 */
	if (why == RDMA_REMOVE_DESTROY) {
		if (!list_empty(&uqp->mcast_list))
			return -EBUSY;
	} else if (qp == qp->real_qp) {
		ib_uverbs_detach_umcast(qp, uqp);
	}

	ret = ib_destroy_qp_user(qp, &attrs->driver_udata);
	if (ret)
		return ret;

	if (uqp->uxrcd)
		atomic_dec(&uqp->uxrcd->refcnt);

	ib_uverbs_release_uevent(&uqp->uevent);
	return 0;
}

static int check_creation_flags(enum ib_qp_type qp_type,
				u32 create_flags)
{
	create_flags &= ~IB_UVERBS_QP_CREATE_SQ_SIG_ALL;

	if (!create_flags || qp_type == IB_QPT_DRIVER)
		return 0;

	if (qp_type != IB_QPT_RAW_PACKET && qp_type != IB_QPT_UD)
		return -EINVAL;

	if ((create_flags & IB_UVERBS_QP_CREATE_SCATTER_FCS ||
	     create_flags & IB_UVERBS_QP_CREATE_CVLAN_STRIPPING) &&
	     qp_type != IB_QPT_RAW_PACKET)
		return -EINVAL;

	return 0;
}

static void set_caps(struct ib_qp_init_attr *attr,
		     struct ib_uverbs_qp_cap *cap, bool req)
{
	if (req) {
		attr->cap.max_send_wr = cap->max_send_wr;
		attr->cap.max_recv_wr = cap->max_recv_wr;
		attr->cap.max_send_sge = cap->max_send_sge;
		attr->cap.max_recv_sge = cap->max_recv_sge;
		attr->cap.max_inline_data = cap->max_inline_data;
	} else {
		cap->max_send_wr = attr->cap.max_send_wr;
		cap->max_recv_wr = attr->cap.max_recv_wr;
		cap->max_send_sge = attr->cap.max_send_sge;
		cap->max_recv_sge = attr->cap.max_recv_sge;
		cap->max_inline_data = attr->cap.max_inline_data;
	}
}

/* A QP may relax what its type guarantees on this device, but not ask for
 * more than the device advertises for it.
 */
static int create_qp_semantics_check(struct ib_device *device,
				     enum ib_qp_type qp_type,
				     const struct ib_qp_semantics *req)
{
	struct ib_qp_semantics adv = {}, eff;
	u32 m = req->comp_mask;
	int ret;

	if (!device->ops.query_qp_semantics)
		return -EOPNOTSUPP;

	ret = device->ops.query_qp_semantics(device, qp_type, &adv);
	if (ret)
		return ret;

	/* check against what the query reports */
	qp_semantics_reported(&adv);

	if (m & ~adv.comp_mask)
		return -EINVAL;

	if (((m & IB_UVERBS_QP_SEMANTICS_MASK_MSG_ORDER) &&
	     (req->msg_order & ~adv.msg_order)) ||
	    ((m & IB_UVERBS_QP_SEMANTICS_MASK_RAW) &&
	     req->max_rdma_raw_size > adv.max_rdma_raw_size) ||
	    ((m & IB_UVERBS_QP_SEMANTICS_MASK_WAR) &&
	     req->max_rdma_war_size > adv.max_rdma_war_size) ||
	    ((m & IB_UVERBS_QP_SEMANTICS_MASK_WAW) &&
	     req->max_rdma_waw_size > adv.max_rdma_waw_size) ||
	    ((m & IB_UVERBS_QP_SEMANTICS_MASK_PDU) &&
	     req->max_pdu > adv.max_pdu) ||
	    ((m & IB_UVERBS_QP_SEMANTICS_MASK_IMM) &&
	     req->imm_data_size > adv.imm_data_size) ||
	    ((m & IB_UVERBS_QP_SEMANTICS_MASK_USAGE) &&
	     (req->usage_flags & ~adv.usage_flags)))
		return -EINVAL;

	/* Selecting neither immediate data mode asks for the one consuming a
	 * posted receive, which the device has to report. A create that
	 * doesn't select usage_flags gets that mode if the device reports it,
	 * else the one it reports.
	 */
	if ((m & IB_UVERBS_QP_SEMANTICS_MASK_USAGE) && !req->usage_flags &&
	    !(adv.usage_flags & IB_UVERBS_QP_USAGE_IMM_DATA_RQ))
		return -EINVAL;

	/* The driver keeps its advertised value for an ordering field not
	 * selected, so check the ordering the QP ends up with: none whose
	 * data-ordering size is 0.
	 */
	eff = adv;
	if (m & IB_UVERBS_QP_SEMANTICS_MASK_MSG_ORDER)
		eff.msg_order = req->msg_order;
	if (m & IB_UVERBS_QP_SEMANTICS_MASK_RAW)
		eff.max_rdma_raw_size = req->max_rdma_raw_size;
	if (m & IB_UVERBS_QP_SEMANTICS_MASK_WAR)
		eff.max_rdma_war_size = req->max_rdma_war_size;
	if (m & IB_UVERBS_QP_SEMANTICS_MASK_WAW)
		eff.max_rdma_waw_size = req->max_rdma_waw_size;

	if ((!eff.max_rdma_raw_size && (eff.msg_order & QP_ORDER_RAW_SIZED)) ||
	    (!eff.max_rdma_war_size && (eff.msg_order & QP_ORDER_WAR_SIZED)) ||
	    (!eff.max_rdma_waw_size && (eff.msg_order & QP_ORDER_WAW_SIZED)))
		return -EINVAL;

	return 0;
}

/* Process the optional creation attributes. A job to act within, a source
 * identity, a set of ordering guarantees to ask for. They belong to a
 * reliable unconnected QP. A requested QP number is validated by the
 * driver.
 */
static int create_qp_opt_attrs(struct uverbs_attr_bundle *attrs,
			       struct ib_device *device, struct ib_pd *pd,
			       struct ib_qp_init_attr *attr,
			       struct ib_qp_semantics *sem)
{
	struct ib_uverbs_qp_semantics usem = {};
	struct ib_jkey *jkey;
	bool has_semantics;
	u32 m;
	int ret;

	has_semantics = uverbs_attr_is_valid(attrs,
					     UVERBS_ATTR_CREATE_QP_SEMANTICS);

	if (attr->qp_type != IB_QPT_RU) {
		if (has_semantics ||
		    uverbs_attr_is_valid(attrs, UVERBS_ATTR_CREATE_QP_SRC_ID) ||
		    uverbs_attr_is_valid(attrs, UVERBS_ATTR_CREATE_QP_JOB_KEY))
			return -EOPNOTSUPP;

		return 0;
	}

	if (uverbs_attr_is_valid(attrs, UVERBS_ATTR_CREATE_QP_SRC_ID)) {
		ret = uverbs_copy_from(&attr->src_id, attrs,
				       UVERBS_ATTR_CREATE_QP_SRC_ID);
		if (ret)
			return ret;
	}

	if (uverbs_attr_is_valid(attrs, UVERBS_ATTR_CREATE_QP_JOB_KEY)) {
		jkey = uverbs_attr_get_obj(attrs,
					   UVERBS_ATTR_CREATE_QP_JOB_KEY);
		if (IS_ERR(jkey))
			return PTR_ERR(jkey);

		/* a key acts within the PD it was made on */
		if (jkey->pd != pd)
			return -EINVAL;

		attr->jkey = jkey;
	}

	if (has_semantics) {
		ret = uverbs_copy_from_or_zero(&usem, attrs,
					       UVERBS_ATTR_CREATE_QP_SEMANTICS);
		if (ret)
			return ret;

		m = usem.comp_mask;
		if ((m & ~QP_SEMANTICS_MASK_ALL) ||
		    ((m & IB_UVERBS_QP_SEMANTICS_MASK_MSG_ORDER) &&
		     (usem.msg_order & ~QP_ORDER_ALL)) ||
		    ((m & IB_UVERBS_QP_SEMANTICS_MASK_USAGE) &&
		     ((usem.usage_flags & ~QP_USAGE_ALL) ||
		      /* at most one immediate data mode */
		      (usem.usage_flags & QP_USAGE_IMM_MODES) ==
		      QP_USAGE_IMM_MODES)) ||
		    memchr_inv(usem.reserved, 0, sizeof(usem.reserved)))
			return -EINVAL;

		/* only the fields comp_mask selects reach the driver */
		sem->comp_mask = m;
		if (m & IB_UVERBS_QP_SEMANTICS_MASK_MSG_ORDER)
			sem->msg_order = qp_order_expand(usem.msg_order);
		if (m & IB_UVERBS_QP_SEMANTICS_MASK_RAW)
			sem->max_rdma_raw_size = usem.max_rdma_raw_size;
		if (m & IB_UVERBS_QP_SEMANTICS_MASK_WAR)
			sem->max_rdma_war_size = usem.max_rdma_war_size;
		if (m & IB_UVERBS_QP_SEMANTICS_MASK_WAW)
			sem->max_rdma_waw_size = usem.max_rdma_waw_size;
		if (m & IB_UVERBS_QP_SEMANTICS_MASK_PDU)
			sem->max_pdu = usem.max_pdu;
		if (m & IB_UVERBS_QP_SEMANTICS_MASK_USAGE)
			sem->usage_flags = usem.usage_flags;
		if (m & IB_UVERBS_QP_SEMANTICS_MASK_IMM)
			sem->imm_data_size = usem.imm_data_size;

		ret = create_qp_semantics_check(device, attr->qp_type, sem);
		if (ret)
			return ret;

		/* the posted receive mode reaches the driver as its flag */
		if ((m & IB_UVERBS_QP_SEMANTICS_MASK_USAGE) &&
		    !(sem->usage_flags & QP_USAGE_IMM_MODES))
			sem->usage_flags |= IB_UVERBS_QP_USAGE_IMM_DATA_RQ;

		attr->qp_semantics = sem;
	}

	return 0;
}

/* The attributes the QP would be modified with via modify_qp calls. Used for
 * implementations that support having QPs be in RTS immediately after QP
 * creation. These attributes arrive in the same format the modify command
 * uses so that converter serves both, and they are applied as that modify
 * to RTS, once the QP exists.
 */
static int create_qp_attr_set(struct uverbs_attr_bundle *attrs,
			      struct ib_device *device,
			      struct ib_qp_init_attr *attr,
			      struct ib_qp_attr *qp_attr, u32 *mask)
{
	struct ib_uverbs_ex_modify_qp uqpa = {};
	int ret;

	*mask = 0;

	if (!uverbs_attr_is_valid(attrs, UVERBS_ATTR_CREATE_QP_ATTR))
		return 0;

	ret = uverbs_copy_from_or_zero(&uqpa, attrs,
				       UVERBS_ATTR_CREATE_QP_ATTR);
	if (ret)
		return ret;

	/* the create is what makes the handle, can't be one specified */
	if (uqpa.base.qp_handle)
		return -EINVAL;

	if (uqpa.reserved || uqpa.base.reserved[0] || uqpa.base.reserved[1])
		return -EINVAL;

	/* a QP being created has no current state to name */
	if ((uqpa.base.attr_mask & IB_QP_CUR_STATE) ||
	    (attr->qp_type == IB_QPT_RU &&
	     (uqpa.base.attr_mask & ~QP_ATTR_RU_MASK)) ||
	    ((uqpa.base.attr_mask & IB_QP_STATE) &&
	     uqpa.base.qp_state != IB_QPS_RTS))
		return -EINVAL;

	/* as on a modify, an address vector is on the port the QP is set to */
	if ((uqpa.base.attr_mask & IB_QP_AV) &&
	    (!(uqpa.base.attr_mask & IB_QP_PORT) ||
	     uqpa.base.dest.port_num != uqpa.base.port_num))
		return -EINVAL;

	ret = ib_uverbs_copy_qp_attr(attrs, device, qp_attr, &uqpa,
				     uqpa.base.attr_mask);
	if (ret)
		return ret;

	/* drop what a modify ignores for the type */
	*mask = modify_qp_mask(attr->qp_type, uqpa.base.attr_mask);

	return 0;
}

static int UVERBS_HANDLER(UVERBS_METHOD_QP_CREATE)(
	struct uverbs_attr_bundle *attrs)
{
	struct ib_uqp_object *obj = container_of(
		uverbs_attr_get_uobject(attrs, UVERBS_ATTR_CREATE_QP_HANDLE),
		typeof(*obj), uevent.uobject);
	struct ib_qp_init_attr attr = {};
	struct ib_qp_attr qp_attr = {};
	u32 qp_attr_mask;
	struct ib_qp_semantics qp_semantics = {};
	struct ib_uverbs_qp_cap cap = {};
	struct ib_rwq_ind_table *rwq_ind_tbl = NULL;
	struct ib_qp *qp;
	struct ib_pd *pd = NULL;
	struct ib_srq *srq = NULL;
	struct ib_cq *recv_cq = NULL;
	struct ib_cq *send_cq = NULL;
	struct ib_xrcd *xrcd = NULL;
	struct ib_uobject *xrcd_uobj = NULL;
	struct ib_device *device;
	u64 user_handle;
	int ret;

	ret = uverbs_copy_from_or_zero(&cap, attrs,
			       UVERBS_ATTR_CREATE_QP_CAP);
	if (!ret)
		ret = uverbs_copy_from(&user_handle, attrs,
				       UVERBS_ATTR_CREATE_QP_USER_HANDLE);
	if (!ret)
		ret = uverbs_get_const(&attr.qp_type, attrs,
				       UVERBS_ATTR_CREATE_QP_TYPE);
	if (ret)
		return ret;

	switch (attr.qp_type) {
	case IB_QPT_XRC_TGT:
		if (uverbs_attr_is_valid(attrs,
				UVERBS_ATTR_CREATE_QP_RECV_CQ_HANDLE) ||
		    uverbs_attr_is_valid(attrs,
				UVERBS_ATTR_CREATE_QP_SEND_CQ_HANDLE) ||
		    uverbs_attr_is_valid(attrs,
				UVERBS_ATTR_CREATE_QP_PD_HANDLE) ||
		    uverbs_attr_is_valid(attrs,
				UVERBS_ATTR_CREATE_QP_IND_TABLE_HANDLE))
			return -EINVAL;

		xrcd_uobj = uverbs_attr_get_uobject(attrs,
					UVERBS_ATTR_CREATE_QP_XRCD_HANDLE);
		if (IS_ERR(xrcd_uobj))
			return PTR_ERR(xrcd_uobj);

		xrcd = (struct ib_xrcd *)xrcd_uobj->object;
		if (!xrcd)
			return -EINVAL;
		device = xrcd->device;
		break;
	case IB_UVERBS_QPT_RAW_PACKET:
		if (!rdma_uattrs_has_raw_cap(attrs))
			return -EPERM;
		fallthrough;
	case IB_UVERBS_QPT_RC:
	case IB_UVERBS_QPT_UC:
	case IB_UVERBS_QPT_UD:
	case IB_UVERBS_QPT_XRC_INI:
	case IB_UVERBS_QPT_RU:
	case IB_UVERBS_QPT_DRIVER:
		if (uverbs_attr_is_valid(attrs,
					 UVERBS_ATTR_CREATE_QP_XRCD_HANDLE) ||
		   (uverbs_attr_is_valid(attrs,
					 UVERBS_ATTR_CREATE_QP_SRQ_HANDLE) &&
			attr.qp_type == IB_QPT_XRC_INI))
			return -EINVAL;

		pd = uverbs_attr_get_obj(attrs,
					 UVERBS_ATTR_CREATE_QP_PD_HANDLE);
		if (IS_ERR(pd))
			return PTR_ERR(pd);

		rwq_ind_tbl = uverbs_attr_get_obj(attrs,
			UVERBS_ATTR_CREATE_QP_IND_TABLE_HANDLE);
		if (!IS_ERR(rwq_ind_tbl)) {
			if (cap.max_recv_wr || cap.max_recv_sge ||
			    uverbs_attr_is_valid(attrs,
				UVERBS_ATTR_CREATE_QP_RECV_CQ_HANDLE) ||
			    uverbs_attr_is_valid(attrs,
					UVERBS_ATTR_CREATE_QP_SRQ_HANDLE))
				return -EINVAL;

			/* send_cq is optional */
			if (cap.max_send_wr) {
				send_cq = uverbs_attr_get_obj(attrs,
					UVERBS_ATTR_CREATE_QP_SEND_CQ_HANDLE);
				if (IS_ERR(send_cq))
					return PTR_ERR(send_cq);
			}
			attr.rwq_ind_tbl = rwq_ind_tbl;
		} else {
			send_cq = uverbs_attr_get_obj(attrs,
					UVERBS_ATTR_CREATE_QP_SEND_CQ_HANDLE);
			if (IS_ERR(send_cq))
				return PTR_ERR(send_cq);

			if (attr.qp_type != IB_QPT_XRC_INI) {
				recv_cq = uverbs_attr_get_obj(attrs,
					UVERBS_ATTR_CREATE_QP_RECV_CQ_HANDLE);
				if (IS_ERR(recv_cq))
					return PTR_ERR(recv_cq);
			}
		}

		device = pd->device;
		break;
	default:
		return -EINVAL;
	}

	/* only a device that implements the transport takes an RU QP */
	if (attr.qp_type == IB_QPT_RU &&
	    !(device->attrs.device_cap_flags & IB_DEVICE_RU))
		return -EOPNOTSUPP;

	ret = uverbs_get_flags32(&attr.create_flags, attrs,
			 UVERBS_ATTR_CREATE_QP_FLAGS,
			 IB_UVERBS_QP_CREATE_BLOCK_MULTICAST_LOOPBACK |
			 IB_UVERBS_QP_CREATE_SCATTER_FCS |
			 IB_UVERBS_QP_CREATE_CVLAN_STRIPPING |
			 IB_UVERBS_QP_CREATE_PCI_WRITE_END_PADDING |
			 IB_UVERBS_QP_CREATE_SQ_SIG_ALL);
	if (ret)
		return ret;

	ret = check_creation_flags(attr.qp_type, attr.create_flags);
	if (ret)
		return ret;

	if (uverbs_attr_is_valid(attrs,
			UVERBS_ATTR_CREATE_QP_SOURCE_QPN)) {
		ret = uverbs_copy_from(&attr.source_qpn, attrs,
				       UVERBS_ATTR_CREATE_QP_SOURCE_QPN);
		if (ret)
			return ret;
		attr.create_flags |= IB_QP_CREATE_SOURCE_QPN;
	}

	ret = create_qp_opt_attrs(attrs, device, pd, &attr, &qp_semantics);
	if (ret)
		return ret;

	ret = create_qp_attr_set(attrs, device, &attr, &qp_attr,
				 &qp_attr_mask);
	if (ret)
		return ret;

	srq = uverbs_attr_get_obj(attrs,
				  UVERBS_ATTR_CREATE_QP_SRQ_HANDLE);
	if (!IS_ERR(srq)) {
		if ((srq->srq_type == IB_SRQT_XRC &&
			attr.qp_type != IB_QPT_XRC_TGT) ||
		    (srq->srq_type != IB_SRQT_XRC &&
			attr.qp_type == IB_QPT_XRC_TGT))
			return -EINVAL;
		attr.srq = srq;
	}

	obj->uevent.event_file = ib_uverbs_get_async_event(attrs,
					UVERBS_ATTR_CREATE_QP_EVENT_FD);
	INIT_LIST_HEAD(&obj->uevent.event_list);
	INIT_LIST_HEAD(&obj->mcast_list);
	obj->uevent.uobject.user_handle = user_handle;
	attr.event_handler = ib_uverbs_qp_event_handler;
	attr.send_cq = send_cq;
	attr.recv_cq = recv_cq;
	attr.xrcd = xrcd;
	if (attr.create_flags & IB_UVERBS_QP_CREATE_SQ_SIG_ALL) {
		/* This creation bit is uverbs one, need to mask before
		 * calling drivers. It was added to prevent an extra user attr
		 * only for that when using ioctl.
		 */
		attr.create_flags &= ~IB_UVERBS_QP_CREATE_SQ_SIG_ALL;
		attr.sq_sig_type = IB_SIGNAL_ALL_WR;
	} else {
		attr.sq_sig_type = IB_SIGNAL_REQ_WR;
	}

	set_caps(&attr, &cap, true);
	mutex_init(&obj->mcast_lock);

	qp = ib_create_qp_user(device, pd, &attr, attrs, obj, KBUILD_MODNAME);
	if (IS_ERR(qp)) {
		ret = PTR_ERR(qp);
		goto err_put;
	}
	ib_qp_usecnt_inc(qp);

	if (attr.qp_type == IB_QPT_XRC_TGT) {
		obj->uxrcd = container_of(xrcd_uobj, struct ib_uxrcd_object,
					  uobject);
		atomic_inc(&obj->uxrcd->refcnt);
	}

	obj->uevent.uobject.object = qp;
	uverbs_finalize_uobj_create(attrs, UVERBS_ATTR_CREATE_QP_HANDLE);

	/* Given the attributes, the QP is ready to send once created. They
	 * are applied as the modify to RTS they stand in for, so the modify's
	 * checks run, and the driver refuses it for a QP type it can't do
	 * this for. A failure here destroys the QP.
	 */
	if (uverbs_attr_is_valid(attrs, UVERBS_ATTR_CREATE_QP_ATTR)) {
		qp_attr.qp_state = IB_QPS_RTS;
		/* the driver's data was for create, there is none for this */
		ret = ib_modify_qp_with_udata(qp, &qp_attr,
					      qp_attr_mask | IB_QP_STATE,
					      uverbs_get_cleared_udata(attrs));
		if (ret)
			return ret;
	}

	set_caps(&attr, &cap, false);
	ret = uverbs_copy_to_struct_or_zero(attrs,
					UVERBS_ATTR_CREATE_QP_RESP_CAP, &cap,
					sizeof(cap));
	if (ret)
		return ret;

	ret = uverbs_copy_to(attrs, UVERBS_ATTR_CREATE_QP_RESP_QP_NUM,
			     &qp->qp_num,
			     sizeof(qp->qp_num));

	return ret;
err_put:
	if (obj->uevent.event_file)
		uverbs_uobject_put(&obj->uevent.event_file->uobj);
	return ret;
};

DECLARE_UVERBS_NAMED_METHOD(
	UVERBS_METHOD_QP_CREATE,
	UVERBS_ATTR_IDR(UVERBS_ATTR_CREATE_QP_HANDLE,
			UVERBS_OBJECT_QP,
			UVERBS_ACCESS_NEW,
			UA_MANDATORY),
	UVERBS_ATTR_IDR(UVERBS_ATTR_CREATE_QP_XRCD_HANDLE,
			UVERBS_OBJECT_XRCD,
			UVERBS_ACCESS_READ,
			UA_OPTIONAL),
	UVERBS_ATTR_IDR(UVERBS_ATTR_CREATE_QP_PD_HANDLE,
			UVERBS_OBJECT_PD,
			UVERBS_ACCESS_READ,
			UA_OPTIONAL),
	UVERBS_ATTR_IDR(UVERBS_ATTR_CREATE_QP_SRQ_HANDLE,
			UVERBS_OBJECT_SRQ,
			UVERBS_ACCESS_READ,
			UA_OPTIONAL),
	UVERBS_ATTR_IDR(UVERBS_ATTR_CREATE_QP_SEND_CQ_HANDLE,
			UVERBS_OBJECT_CQ,
			UVERBS_ACCESS_READ,
			UA_OPTIONAL),
	UVERBS_ATTR_IDR(UVERBS_ATTR_CREATE_QP_RECV_CQ_HANDLE,
			UVERBS_OBJECT_CQ,
			UVERBS_ACCESS_READ,
			UA_OPTIONAL),
	UVERBS_ATTR_IDR(UVERBS_ATTR_CREATE_QP_IND_TABLE_HANDLE,
			UVERBS_OBJECT_RWQ_IND_TBL,
			UVERBS_ACCESS_READ,
			UA_OPTIONAL),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_CREATE_QP_USER_HANDLE,
			   UVERBS_ATTR_TYPE(u64),
			   UA_MANDATORY),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_CREATE_QP_CAP,
			   UVERBS_ATTR_STRUCT(struct ib_uverbs_qp_cap,
					      max_inline_data),
			   UA_MANDATORY),
	UVERBS_ATTR_CONST_IN(UVERBS_ATTR_CREATE_QP_TYPE,
			     enum ib_uverbs_qp_type,
			     UA_MANDATORY),
	UVERBS_ATTR_FLAGS_IN(UVERBS_ATTR_CREATE_QP_FLAGS,
			     enum ib_uverbs_qp_create_flags,
			     UA_OPTIONAL),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_CREATE_QP_SRC_ID,
			   UVERBS_ATTR_TYPE(u32),
			   UA_OPTIONAL),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_CREATE_QP_SEMANTICS,
			   UVERBS_ATTR_STRUCT(struct ib_uverbs_qp_semantics,
					      imm_data_size),
			   UA_OPTIONAL),
	UVERBS_ATTR_IDR(UVERBS_ATTR_CREATE_QP_JOB_KEY,
			UVERBS_OBJECT_JKEY,
			UVERBS_ACCESS_READ,
			UA_OPTIONAL),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_CREATE_QP_ATTR,
			   UVERBS_ATTR_STRUCT(struct ib_uverbs_ex_modify_qp,
					      reserved),
			   UA_OPTIONAL),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_CREATE_QP_SOURCE_QPN,
			   UVERBS_ATTR_TYPE(u32),
			   UA_OPTIONAL),
	UVERBS_ATTR_FD(UVERBS_ATTR_CREATE_QP_EVENT_FD,
		       UVERBS_OBJECT_ASYNC_EVENT,
		       UVERBS_ACCESS_READ,
		       UA_OPTIONAL),
	UVERBS_ATTR_PTR_OUT(UVERBS_ATTR_CREATE_QP_RESP_CAP,
			    UVERBS_ATTR_STRUCT(struct ib_uverbs_qp_cap,
					       max_inline_data),
			   UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(UVERBS_ATTR_CREATE_QP_RESP_QP_NUM,
			   UVERBS_ATTR_TYPE(u32),
			   UA_MANDATORY),
	UVERBS_ATTR_UMEM(UVERBS_ATTR_CREATE_QP_BUF_UMEM,
			 UA_OPTIONAL),
	UVERBS_ATTR_UMEM(UVERBS_ATTR_CREATE_QP_RQ_BUF_UMEM,
			 UA_OPTIONAL),
	UVERBS_ATTR_UMEM(UVERBS_ATTR_CREATE_QP_SQ_BUF_UMEM,
			 UA_OPTIONAL),
	UVERBS_ATTR_UHW());

static int UVERBS_HANDLER(UVERBS_METHOD_QP_DESTROY)(
	struct uverbs_attr_bundle *attrs)
{
	struct ib_uobject *uobj =
		uverbs_attr_get_uobject(attrs, UVERBS_ATTR_DESTROY_QP_HANDLE);
	struct ib_uqp_object *obj =
		container_of(uobj, struct ib_uqp_object, uevent.uobject);
	struct ib_uverbs_destroy_qp_resp resp = {
		.events_reported = obj->uevent.events_reported
	};

	return uverbs_copy_to(attrs, UVERBS_ATTR_DESTROY_QP_RESP, &resp,
			      sizeof(resp));
}

DECLARE_UVERBS_NAMED_METHOD(
	UVERBS_METHOD_QP_DESTROY,
	UVERBS_ATTR_IDR(UVERBS_ATTR_DESTROY_QP_HANDLE,
			UVERBS_OBJECT_QP,
			UVERBS_ACCESS_DESTROY,
			UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(UVERBS_ATTR_DESTROY_QP_RESP,
			    UVERBS_ATTR_TYPE(struct ib_uverbs_destroy_qp_resp),
			    UA_MANDATORY));

static int UVERBS_HANDLER(UVERBS_METHOD_QP_ATTACH_COMP_CNTR)(
	struct uverbs_attr_bundle *attrs)
{
	struct ib_uobject *qp_uobj = uverbs_attr_get_uobject(
		attrs, UVERBS_ATTR_QP_ATTACH_COMP_CNTR_HANDLE);
	struct ib_comp_cntr *cc = uverbs_attr_get_obj(
		attrs, UVERBS_ATTR_QP_ATTACH_COMP_CNTR_CNTR_HANDLE);
	struct ib_qp_attach_comp_cntr_attr attr = {};
	struct ib_qp *qp = qp_uobj->object;
	int ret;

	if (!cc->device->ops.qp_attach_comp_cntr)
		return -EOPNOTSUPP;

	if (qp->real_qp != qp)
		return -EINVAL;

	ret = uverbs_get_flags32(&attr.op_mask, attrs,
				 UVERBS_ATTR_QP_ATTACH_COMP_CNTR_OP_MASK,
				 IB_UVERBS_QP_ATTACH_COMP_CNTR_OP_SEND |
				 IB_UVERBS_QP_ATTACH_COMP_CNTR_OP_RECV |
				 IB_UVERBS_QP_ATTACH_COMP_CNTR_OP_RDMA_READ |
				 IB_UVERBS_QP_ATTACH_COMP_CNTR_OP_REMOTE_RDMA_READ |
				 IB_UVERBS_QP_ATTACH_COMP_CNTR_OP_RDMA_WRITE |
				 IB_UVERBS_QP_ATTACH_COMP_CNTR_OP_REMOTE_RDMA_WRITE);
	if (ret)
		return ret;

	if (!attr.op_mask)
		return -EINVAL;

	if (attr.op_mask & qp->comp_cntr_op_mask)
		return -EBUSY;

	ret = xa_err(xa_store(&qp->comp_cntrs, attr.op_mask, cc, GFP_KERNEL));
	if (ret)
		return ret;

	ret = qp->device->ops.qp_attach_comp_cntr(qp, cc, &attr);
	if (ret) {
		xa_erase(&qp->comp_cntrs, attr.op_mask);
		return ret;
	}

	atomic_inc(&cc->usecnt);
	qp->comp_cntr_op_mask |= attr.op_mask;

	return 0;
}

DECLARE_UVERBS_NAMED_METHOD(
	UVERBS_METHOD_QP_ATTACH_COMP_CNTR,
	UVERBS_ATTR_IDR(UVERBS_ATTR_QP_ATTACH_COMP_CNTR_HANDLE,
			UVERBS_OBJECT_QP,
			UVERBS_ACCESS_WRITE,
			UA_MANDATORY),
	UVERBS_ATTR_IDR(UVERBS_ATTR_QP_ATTACH_COMP_CNTR_CNTR_HANDLE,
			UVERBS_OBJECT_COMP_CNTR,
			UVERBS_ACCESS_READ,
			UA_MANDATORY),
	UVERBS_ATTR_FLAGS_IN(UVERBS_ATTR_QP_ATTACH_COMP_CNTR_OP_MASK,
			     enum ib_uverbs_qp_attach_comp_cntr_op,
			     UA_MANDATORY));

/* bind a region to the QP that will use it */
static int UVERBS_HANDLER(UVERBS_METHOD_QP_ATTACH_MR)(
	struct uverbs_attr_bundle *attrs)
{
	struct ib_qp *qp =
		uverbs_attr_get_obj(attrs, UVERBS_ATTR_QP_ATTACH_MR_QP_HANDLE);
	struct ib_mr *mr =
		uverbs_attr_get_obj(attrs, UVERBS_ATTR_QP_ATTACH_MR_MR_HANDLE);
	u64 caps = qp->device->attrs.device_cap_flags;
	u32 id;
	int ret;

	/* a region attached has to be detachable */
	if (!qp->device->ops.qp_attach_mr || !qp->device->ops.qp_detach_mr)
		return -EOPNOTSUPP;

	if (qp->real_qp != qp || qp->qp_type != IB_QPT_RU)
		return -EINVAL;

	if (mr->pd != qp->pd || mr->type != IB_MR_TYPE_USER)
		return -EINVAL;

	/* the device has to implement the access class the region asks for */
	if (!(caps & (mr->jkey ? IB_DEVICE_MR_QP_JOB_RESTRICTED :
				 IB_DEVICE_MR_QP_RESTRICTED)))
		return -EOPNOTSUPP;

	/* a region restricted to a job serves a QP in that job */
	if (mr->jkey && (!qp->jkey || qp->jkey->job != mr->jkey->job))
		return -EINVAL;

	/* One QP at a time. The attachment restricts this region's key, not
	 * its memory, so a region derived from it isn't attached with it. Its
	 * owner could as well register that memory again unrestricted.
	 */
	if (cmpxchg(&mr->attached_qp, NULL, qp))
		return -EBUSY;

	ret = xa_alloc(&qp->attached_mrs, &id, mr, xa_limit_32b, GFP_KERNEL);
	if (ret)
		goto err_claim;

	ret = qp->device->ops.qp_attach_mr(qp, mr);
	if (ret)
		goto err_xa;

	/* the QP holds the region until detach or its own destroy */
	mr->attach_id = id;
	atomic_inc(&mr->usecnt);
	/* the MR's read lock drops with a relaxed atomic, order the hold
	 * before it so a dereg that gets in next sees the region in use
	 */
	smp_mb__after_atomic();

	return 0;

err_xa:
	xa_erase(&qp->attached_mrs, id);
err_claim:
	WRITE_ONCE(mr->attached_qp, NULL);
	return ret;
}

static int UVERBS_HANDLER(UVERBS_METHOD_QP_DETACH_MR)(
	struct uverbs_attr_bundle *attrs)
{
	struct ib_qp *qp =
		uverbs_attr_get_obj(attrs, UVERBS_ATTR_QP_DETACH_MR_QP_HANDLE);
	struct ib_mr *mr =
		uverbs_attr_get_obj(attrs, UVERBS_ATTR_QP_DETACH_MR_MR_HANDLE);
	int ret;

	if (!qp->device->ops.qp_detach_mr)
		return -EOPNOTSUPP;

	if (qp->real_qp != qp)
		return -EINVAL;

	if (READ_ONCE(mr->attached_qp) != qp)
		return -EINVAL;

	ret = qp->device->ops.qp_detach_mr(qp, mr);
	if (ret)
		return ret;

	xa_erase(&qp->attached_mrs, mr->attach_id);
	WRITE_ONCE(mr->attached_qp, NULL);
	/* once usecnt reads zero the MR can be freed under us */
	smp_mb__before_atomic();
	atomic_dec(&mr->usecnt);

	return 0;
}

DECLARE_UVERBS_NAMED_METHOD(
	UVERBS_METHOD_QP_ATTACH_MR,
	UVERBS_ATTR_IDR(UVERBS_ATTR_QP_ATTACH_MR_QP_HANDLE,
			UVERBS_OBJECT_QP,
			UVERBS_ACCESS_WRITE,
			UA_MANDATORY),
	UVERBS_ATTR_IDR(UVERBS_ATTR_QP_ATTACH_MR_MR_HANDLE,
			UVERBS_OBJECT_MR,
			UVERBS_ACCESS_READ,
			UA_MANDATORY));

DECLARE_UVERBS_NAMED_METHOD(
	UVERBS_METHOD_QP_DETACH_MR,
	UVERBS_ATTR_IDR(UVERBS_ATTR_QP_DETACH_MR_QP_HANDLE,
			UVERBS_OBJECT_QP,
			UVERBS_ACCESS_WRITE,
			UA_MANDATORY),
	UVERBS_ATTR_IDR(UVERBS_ATTR_QP_DETACH_MR_MR_HANDLE,
			UVERBS_OBJECT_MR,
			UVERBS_ACCESS_READ,
			UA_MANDATORY));

DECLARE_UVERBS_NAMED_OBJECT(
	UVERBS_OBJECT_QP,
	UVERBS_TYPE_ALLOC_IDR_SZ(sizeof(struct ib_uqp_object), uverbs_free_qp),
	&UVERBS_METHOD(UVERBS_METHOD_QP_CREATE),
	&UVERBS_METHOD(UVERBS_METHOD_QP_DESTROY),
	&UVERBS_METHOD(UVERBS_METHOD_QP_ATTACH_COMP_CNTR),
	&UVERBS_METHOD(UVERBS_METHOD_QP_ATTACH_MR),
	&UVERBS_METHOD(UVERBS_METHOD_QP_DETACH_MR));

const struct uapi_definition uverbs_def_obj_qp[] = {
	UAPI_DEF_CHAIN_OBJ_TREE_NAMED(UVERBS_OBJECT_QP,
				      UAPI_DEF_OBJ_NEEDS_FN(destroy_qp)),
	{}
};
