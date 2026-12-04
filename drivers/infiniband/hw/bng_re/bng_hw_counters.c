// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 Broadcom.

#include <linux/types.h>
#include <linux/pci.h>
#include <rdma/ib_mad.h>
#include <rdma/ib_pma.h>
#include <rdma/bng_re-abi.h>

#include "bng_res.h"
#include "bng_sp.h"
#include "bng_fw.h"
#include "bnge.h"
#include "bnge_auxr.h"
#include "bng_fp.h"
#include "bng_re.h"
#include "bng_hw_counters.h"

static const struct rdma_stat_desc bng_re_stat_descs[] = {
	[BNG_RE_RX_PKTS].name		=  "rx_pkts",
	[BNG_RE_RX_BYTES].name		=  "rx_bytes",
	[BNG_RE_TX_PKTS].name		=  "tx_pkts",
	[BNG_RE_TX_BYTES].name		=  "tx_bytes",
	[BNG_RE_RECOVERABLE_ERRORS].name	=  "recoverable_errors",
	[BNG_RE_TX_ERRORS].name                =  "tx_roce_errors",
	[BNG_RE_TX_DISCARDS].name              =  "tx_roce_discards",
	[BNG_RE_RX_ERRORS].name		=  "rx_roce_errors",
	[BNG_RE_RX_DISCARDS].name		=  "rx_roce_discards",
	[BNG_RE_TO_RETRANSMITS].name           =  "local_ack_timeout_err",
	[BNG_RE_SEQ_ERR_NAKS_RCVD].name        =  "packet_seq_err",
	[BNG_RE_MAX_RETRY_EXCEEDED].name	=  "max_retry_exceeded",
	[BNG_RE_RNR_NAKS_RCVD].name            =  "rnr_nak_retry_err",
	[BNG_RE_MISSING_RESP].name             =  "implied_nak_seq_err",
	[BNG_RE_UNRECOVERABLE_ERR].name     = "unrecoverable_err",
	[BNG_RE_BAD_RESP_ERR].name          = "bad_resp_err",
	[BNG_RE_LOCAL_QP_OP_ERR].name       = "local_qp_op_err",
	[BNG_RE_LOCAL_PROTECTION_ERR].name  = "local_protection_err",
	[BNG_RE_MEM_MGMT_OP_ERR].name       = "mem_mgmt_op_err",
	[BNG_RE_REMOTE_INVALID_REQ_ERR].name   = "req_remote_invalid_request",
	[BNG_RE_REMOTE_ACCESS_ERR].name        = "req_remote_access_errors",
	[BNG_RE_REMOTE_OP_ERR].name         = "remote_op_err",
	[BNG_RE_DUP_REQ].name               = "duplicate_request",
	[BNG_RE_RES_EXCEED_MAX].name        = "res_exceed_max",
	[BNG_RE_RES_LENGTH_MISMATCH].name   = "resp_local_length_error",
	[BNG_RE_RES_EXCEEDS_WQE].name       = "res_exceeds_wqe",
	[BNG_RE_RES_OPCODE_ERR].name        = "res_opcode_err",
	[BNG_RE_RES_RX_INVALID_RKEY].name   = "res_rx_invalid_rkey",
	[BNG_RE_RES_RX_DOMAIN_ERR].name     = "res_rx_domain_err",
	[BNG_RE_RES_RX_NO_PERM].name        = "res_rx_no_perm",
	[BNG_RE_RES_RX_RANGE_ERR].name      = "res_rx_range_err",
	[BNG_RE_RES_TX_INVALID_RKEY].name   = "res_tx_invalid_rkey",
	[BNG_RE_RES_TX_DOMAIN_ERR].name     = "res_tx_domain_err",
	[BNG_RE_RES_TX_NO_PERM].name        = "res_tx_no_perm",
	[BNG_RE_RES_TX_RANGE_ERR].name      = "res_tx_range_err",
	[BNG_RE_RES_IRRQ_OFLOW].name        = "res_irrq_oflow",
	[BNG_RE_RES_UNSUP_OPCODE].name      = "res_unsup_opcode",
	[BNG_RE_RES_UNALIGNED_ATOMIC].name  = "res_unaligned_atomic",
	[BNG_RE_RES_REM_INV_ERR].name       = "res_rem_inv_err",
	[BNG_RE_RES_MEM_ERROR].name         = "res_mem_err",
	[BNG_RE_RES_SRQ_ERR].name           = "res_srq_err",
	[BNG_RE_RES_CMP_ERR].name           = "res_cmp_err",
	[BNG_RE_RES_INVALID_DUP_RKEY].name  = "res_invalid_dup_rkey",
	[BNG_RE_RES_WQE_FORMAT_ERR].name    = "res_wqe_format_err",
	[BNG_RE_RES_CQ_LOAD_ERR].name       = "res_cq_load_err",
	[BNG_RE_RES_SRQ_LOAD_ERR].name      = "res_srq_load_err",
	[BNG_RE_RES_TX_PCI_ERR].name        = "res_tx_pci_err",
	[BNG_RE_RES_RX_PCI_ERR].name        = "res_rx_pci_err",
	[BNG_RE_OUT_OF_SEQ_ERR].name        = "out_of_sequence",
	[BNG_RE_TX_ATOMIC_REQ].name	     = "tx_atomic_req",
	[BNG_RE_TX_READ_REQ].name	     = "tx_read_req",
	[BNG_RE_TX_READ_RES].name	     = "tx_read_resp",
	[BNG_RE_TX_WRITE_REQ].name	     = "tx_write_req",
	[BNG_RE_TX_SEND_REQ].name	     = "tx_send_req",
	[BNG_RE_TX_ROCE_PKTS].name          = "tx_roce_only_pkts",
	[BNG_RE_TX_ROCE_BYTES].name         = "tx_roce_only_bytes",
	[BNG_RE_RX_ATOMIC_REQ].name	     = "rx_atomic_requests",
	[BNG_RE_RX_READ_REQ].name	     = "rx_read_requests",
	[BNG_RE_RX_READ_RESP].name	     = "rx_read_resp",
	[BNG_RE_RX_WRITE_REQ].name	     = "rx_write_requests",
	[BNG_RE_RX_SEND_REQ].name	     = "rx_send_req",
	[BNG_RE_RX_ROCE_PKTS].name          = "rx_roce_only_pkts",
	[BNG_RE_RX_ROCE_BYTES].name         = "rx_roce_only_bytes",
	[BNG_RE_RX_ROCE_GOOD_PKTS].name     = "rx_roce_good_pkts",
	[BNG_RE_RX_ROCE_GOOD_BYTES].name    = "rx_roce_good_bytes",
	[BNG_RE_OOB].name		     = "out_of_buffer",
	[BNG_RE_TX_CNP].name                = "np_cnp_pkts",
	[BNG_RE_RX_CNP].name                = "rp_cnp_handled",
	[BNG_RE_RX_ECN].name                = "np_ecn_marked_roce_packets",
	[BNG_RE_REQ_CQE_ERROR].name            = "req_cqe_error",
	[BNG_RE_RESP_CQE_ERROR].name           = "resp_cqe_error",
	[BNG_RE_RESP_REMOTE_ACCESS_ERRS].name  = "resp_remote_access_errors",
};

struct rdma_hw_stats *bng_re_alloc_hw_port_stats(struct ib_device *ibdev, u32 port_num)
{
	int num_counters = 0;

	num_counters = BNG_RE_NUM_EXT_COUNTERS;

	return rdma_alloc_hw_stats_struct(bng_re_stat_descs, num_counters,
					  RDMA_HW_STATS_DEFAULT_LIFESPAN);
}

static void bng_re_copy_err_stats(struct bng_re_dev *rdev,
				  struct rdma_hw_stats *stats,
				  struct bng_roce_stats *err_s)
{
	stats->value[BNG_RE_TO_RETRANSMITS] =
				err_s->to_retransmits;
	stats->value[BNG_RE_SEQ_ERR_NAKS_RCVD] =
				err_s->seq_err_naks_rcvd;
	stats->value[BNG_RE_MAX_RETRY_EXCEEDED] =
				err_s->max_retry_exceeded;
	stats->value[BNG_RE_RNR_NAKS_RCVD] =
				err_s->rnr_naks_rcvd;
	stats->value[BNG_RE_MISSING_RESP] =
				err_s->missing_resp;
	stats->value[BNG_RE_UNRECOVERABLE_ERR] =
				err_s->unrecoverable_err;
	stats->value[BNG_RE_BAD_RESP_ERR] =
				err_s->bad_resp_err;
	stats->value[BNG_RE_LOCAL_QP_OP_ERR]	=
			err_s->local_qp_op_err;
	stats->value[BNG_RE_LOCAL_PROTECTION_ERR] =
			err_s->local_protection_err;
	stats->value[BNG_RE_MEM_MGMT_OP_ERR] =
			err_s->mem_mgmt_op_err;
	stats->value[BNG_RE_REMOTE_INVALID_REQ_ERR] =
			err_s->remote_invalid_req_err;
	stats->value[BNG_RE_REMOTE_ACCESS_ERR] =
			err_s->remote_access_err;
	stats->value[BNG_RE_REMOTE_OP_ERR] =
			err_s->remote_op_err;
	stats->value[BNG_RE_DUP_REQ] =
			err_s->dup_req;
	stats->value[BNG_RE_RES_EXCEED_MAX] =
			err_s->res_exceed_max;
	stats->value[BNG_RE_RES_LENGTH_MISMATCH] =
			err_s->res_length_mismatch;
	stats->value[BNG_RE_RES_EXCEEDS_WQE] =
			err_s->res_exceeds_wqe;
	stats->value[BNG_RE_RES_OPCODE_ERR] =
			err_s->res_opcode_err;
	stats->value[BNG_RE_RES_RX_INVALID_RKEY] =
			err_s->res_rx_invalid_rkey;
	stats->value[BNG_RE_RES_RX_DOMAIN_ERR] =
			err_s->res_rx_domain_err;
	stats->value[BNG_RE_RES_RX_NO_PERM] =
			err_s->res_rx_no_perm;
	stats->value[BNG_RE_RES_RX_RANGE_ERR]  =
			err_s->res_rx_range_err;
	stats->value[BNG_RE_RES_TX_INVALID_RKEY] =
			err_s->res_tx_invalid_rkey;
	stats->value[BNG_RE_RES_TX_DOMAIN_ERR] =
			err_s->res_tx_domain_err;
	stats->value[BNG_RE_RES_TX_NO_PERM] =
			err_s->res_tx_no_perm;
	stats->value[BNG_RE_RES_TX_RANGE_ERR]  =
			err_s->res_tx_range_err;
	stats->value[BNG_RE_RES_IRRQ_OFLOW] =
			err_s->res_irrq_oflow;
	stats->value[BNG_RE_RES_UNSUP_OPCODE]  =
			err_s->res_unsup_opcode;
	stats->value[BNG_RE_RES_UNALIGNED_ATOMIC] =
			err_s->res_unaligned_atomic;
	stats->value[BNG_RE_RES_REM_INV_ERR]   =
			err_s->res_rem_inv_err;
	stats->value[BNG_RE_RES_MEM_ERROR] =
			err_s->res_mem_error;
	stats->value[BNG_RE_RES_SRQ_ERR] =
			err_s->res_srq_err;
	stats->value[BNG_RE_RES_CMP_ERR] =
			err_s->res_cmp_err;
	stats->value[BNG_RE_RES_INVALID_DUP_RKEY] =
			err_s->res_invalid_dup_rkey;
	stats->value[BNG_RE_RES_WQE_FORMAT_ERR] =
			err_s->res_wqe_format_err;
	stats->value[BNG_RE_RES_CQ_LOAD_ERR]   =
			err_s->res_cq_load_err;
	stats->value[BNG_RE_RES_SRQ_LOAD_ERR]  =
			err_s->res_srq_load_err;
	stats->value[BNG_RE_RES_TX_PCI_ERR]    =
			err_s->res_tx_pci_err;
	stats->value[BNG_RE_RES_RX_PCI_ERR]    =
			err_s->res_rx_pci_err;
	stats->value[BNG_RE_OUT_OF_SEQ_ERR]    =
			err_s->res_oos_drop_count;
	stats->value[BNG_RE_REQ_CQE_ERROR]     =
			err_s->bad_resp_err +
			err_s->local_qp_op_err +
			err_s->local_protection_err +
			err_s->mem_mgmt_op_err +
			err_s->remote_invalid_req_err +
			err_s->remote_access_err +
			err_s->remote_op_err;
	stats->value[BNG_RE_RESP_CQE_ERROR] =
			err_s->res_cmp_err +
			err_s->res_cq_load_err;
	stats->value[BNG_RE_RESP_REMOTE_ACCESS_ERRS] =
			err_s->res_rx_no_perm +
			err_s->res_tx_no_perm;
}

static void bng_re_copy_ext_stats(struct bng_re_dev *rdev,
				  struct rdma_hw_stats *stats,
				  struct bng_re_ext_stat *s)
{
	stats->value[BNG_RE_TX_ATOMIC_REQ] = s->tx_atomic_req;
	stats->value[BNG_RE_TX_READ_REQ]   = s->tx_read_req;
	stats->value[BNG_RE_TX_READ_RES]   = s->tx_read_res;
	stats->value[BNG_RE_TX_WRITE_REQ]  = s->tx_write_req;
	stats->value[BNG_RE_TX_SEND_REQ]   = s->tx_send_req;
	stats->value[BNG_RE_TX_ROCE_PKTS]  = s->tx_roce_pkts;
	stats->value[BNG_RE_TX_ROCE_BYTES] = s->tx_roce_bytes;
	stats->value[BNG_RE_RX_ATOMIC_REQ] = s->rx_atomic_req;
	stats->value[BNG_RE_RX_READ_REQ]   = s->rx_read_req;
	stats->value[BNG_RE_RX_READ_RESP]  = s->rx_read_res;
	stats->value[BNG_RE_RX_WRITE_REQ]  = s->rx_write_req;
	stats->value[BNG_RE_RX_SEND_REQ]   = s->rx_send_req;
	stats->value[BNG_RE_RX_ROCE_PKTS]  = s->rx_roce_pkts;
	stats->value[BNG_RE_RX_ROCE_BYTES] = s->rx_roce_bytes;
	stats->value[BNG_RE_RX_ROCE_GOOD_PKTS] = s->rx_roce_good_pkts;
	stats->value[BNG_RE_RX_ROCE_GOOD_BYTES] = s->rx_roce_good_bytes;
	stats->value[BNG_RE_OOB] = s->rx_out_of_buffer;
	stats->value[BNG_RE_TX_CNP] = s->tx_cnp;
	stats->value[BNG_RE_RX_CNP] = s->rx_cnp;
	stats->value[BNG_RE_RX_ECN] = s->rx_ecn_marked;
	stats->value[BNG_RE_OUT_OF_SEQ_ERR] = s->rx_out_of_sequence;
}

static int bng_re_get_ext_stat(struct bng_re_dev *rdev,
			       struct rdma_hw_stats *stats)
{
	struct bng_re_ext_stat *estat = &rdev->stats.rstat.ext_stat;
	u32 fid;
	int rc;

	fid = PCI_FUNC(rdev->aux_dev->pdev->devfn);
	rc = bng_re_qext_stat(&rdev->rcfw, fid, estat);
	if (rc)
		goto done;
	bng_re_copy_ext_stats(rdev, stats, estat);

done:
	return rc;
}

int bng_re_ib_get_hw_stats(struct ib_device *ibdev,
			   struct rdma_hw_stats *stats,
			   u32 port, int index)
{
	struct bng_re_dev *rdev = to_bng_re_dev(ibdev, ibdev);
	struct bng_roce_stats *err_s = NULL;
	struct ctx_hw_stats *hw_stats = NULL;
	int rc  = 0;

	hw_stats = rdev->stats_ctx.dma;
	if (!port || !stats)
		return -EINVAL;

	if (hw_stats) {
		stats->value[BNG_RE_RECOVERABLE_ERRORS] =
			le64_to_cpu(hw_stats->tx_bcast_pkts);
		stats->value[BNG_RE_TX_DISCARDS] =
			le64_to_cpu(hw_stats->tx_discard_pkts);
		stats->value[BNG_RE_TX_ERRORS] =
			le64_to_cpu(hw_stats->tx_error_pkts);
		stats->value[BNG_RE_RX_ERRORS] =
			le64_to_cpu(hw_stats->rx_error_pkts);
		stats->value[BNG_RE_RX_DISCARDS] =
			le64_to_cpu(hw_stats->rx_discard_pkts);
		stats->value[BNG_RE_RX_PKTS] =
			le64_to_cpu(hw_stats->rx_ucast_pkts);
		stats->value[BNG_RE_RX_BYTES] =
			le64_to_cpu(hw_stats->rx_ucast_bytes);
		stats->value[BNG_RE_TX_PKTS] =
			le64_to_cpu(hw_stats->tx_ucast_pkts);
		stats->value[BNG_RE_TX_BYTES] =
			le64_to_cpu(hw_stats->tx_ucast_bytes);
	}
	err_s = &rdev->stats.rstat.errs;
	if (test_bit(BNG_RE_FLAG_ISSUE_ROCE_STATS, &rdev->flags)) {
		rc = bng_re_get_roce_stats(&rdev->rcfw, err_s);
		if (rc)
			goto done;
		bng_re_copy_err_stats(rdev, stats, err_s);
		if (bng_ext_stats_supported(rdev->chip_ctx, rdev->dev_attr->dev_cap_flags)) {
			rc = bng_re_get_ext_stat(rdev, stats);
			if (rc)
				goto done;
		}
	}

done:
	return BNG_RE_NUM_EXT_COUNTERS;
}
