/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (C) 2026, Intel Corporation. */

#ifndef _ICE_ACL_MAIN_H_
#define _ICE_ACL_MAIN_H_
#include "ice.h"
#include <linux/ethtool.h>
int ice_acl_add_rule_ethtool(struct ice_vsi *vsi, struct ethtool_rxnfc *cmd);
bool ice_acl_fltr_overlaps_acl(struct ice_hw *hw,
			       struct ice_ntuple_fltr *input);
bool ice_acl_has_fwd_fltr_beyond(struct ice_hw *hw, u16 nq);
int ice_acl_replay_fltrs(struct ice_pf *pf);
#endif /* _ICE_ACL_MAIN_H_ */
