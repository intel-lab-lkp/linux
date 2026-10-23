/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (c) 2021, Intel Corporation. */

#ifndef _ICE_IDC_INT_H_
#define _ICE_IDC_INT_H_

#include <linux/net/intel/iidc_rdma.h>
#include <linux/net/intel/iidc_rdma_ice.h>

struct ice_pf;

bool ice_aux_dev_trylock(struct ice_pf *pf);
void ice_aux_dev_unlock(struct ice_pf *pf);
void ice_send_event_to_aux(struct ice_pf *pf, struct iidc_rdma_event *event);

#endif /* !_ICE_IDC_INT_H_ */
