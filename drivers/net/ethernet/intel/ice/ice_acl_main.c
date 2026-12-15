// SPDX-License-Identifier: GPL-2.0
/* Copyright (C) 2018-2026, Intel Corporation. */

#include "ice.h"
#include "ice_lib.h"
#include "ice_acl_main.h"

/* Default ACL Action priority */
#define ICE_ACL_ACT_PRIO	3

/* Number of action */
#define ICE_ACL_NUM_ACT		1

/**
 * ice_acl_set_ip4_addr_seg - set flow segment IPv4 addresses masks
 * @seg: flow segment for programming
 */
static void ice_acl_set_ip4_addr_seg(struct ice_flow_seg_info *seg)
{
	u16 val_loc, mask_loc;

	/* IP source address */
	val_loc = offsetof(struct ice_ntuple_fltr, ip.v4.src_ip);
	mask_loc = offsetof(struct ice_ntuple_fltr, mask.v4.src_ip);

	ice_flow_set_fld(seg, ICE_FLOW_FIELD_IDX_IPV4_SA, val_loc,
			 mask_loc, ICE_FLOW_FLD_OFF_INVAL, false);

	/* IP destination address */
	val_loc = offsetof(struct ice_ntuple_fltr, ip.v4.dst_ip);
	mask_loc = offsetof(struct ice_ntuple_fltr, mask.v4.dst_ip);

	ice_flow_set_fld(seg, ICE_FLOW_FIELD_IDX_IPV4_DA, val_loc,
			 mask_loc, ICE_FLOW_FLD_OFF_INVAL, false);
}

/**
 * ice_acl_set_ip4_port_seg - set flow segment port masks based on L4 port
 * @seg: flow segment for programming
 * @l4_proto: Layer 4 protocol to program
 *
 * Return: 0 on success, negative on error
 */
static int ice_acl_set_ip4_port_seg(struct ice_flow_seg_info *seg,
				    enum ice_flow_seg_hdr l4_proto)
{
	enum ice_flow_field src_port, dst_port;
	u16 val_loc, mask_loc;
	int err;

	err = ice_ntuple_l4_proto_to_port(l4_proto, &src_port, &dst_port);
	if (err)
		return err;

	/* Layer 4 source port */
	val_loc = offsetof(struct ice_ntuple_fltr, ip.v4.src_port);
	mask_loc = offsetof(struct ice_ntuple_fltr, mask.v4.src_port);

	ice_flow_set_fld(seg, src_port, val_loc, mask_loc,
			 ICE_FLOW_FLD_OFF_INVAL, false);

	/* Layer 4 destination port */
	val_loc = offsetof(struct ice_ntuple_fltr, ip.v4.dst_port);
	mask_loc = offsetof(struct ice_ntuple_fltr, mask.v4.dst_port);

	ice_flow_set_fld(seg, dst_port, val_loc, mask_loc,
			 ICE_FLOW_FLD_OFF_INVAL, false);

	return 0;
}

/**
 * ice_acl_set_ip4_seg - set flow segment IPv4 and L4 masks
 * @seg: flow segment for programming
 * @tcp_ip4_spec: mask data from ethtool
 * @l4_proto: Layer 4 protocol to program
 *
 * Set the mask data into the flow segment to be used to program HW
 * table based on provided L4 protocol for IPv4
 *
 * Return: 0 on success, negative on error
 */
static int ice_acl_set_ip4_seg(struct ice_flow_seg_info *seg,
			       struct ethtool_tcpip4_spec *tcp_ip4_spec,
			       enum ice_flow_seg_hdr l4_proto)
{
	int err;

	err = ice_ntuple_check_ip4_seg(tcp_ip4_spec);
	if (err)
		return err;

	ICE_FLOW_SET_HDRS(seg, ICE_FLOW_SEG_HDR_IPV4 | l4_proto);
	ice_acl_set_ip4_addr_seg(seg);

	return ice_acl_set_ip4_port_seg(seg, l4_proto);
}

/**
 * ice_acl_set_ip4_usr_seg - set flow segment IPv4 masks
 * @seg: flow segment for programming
 * @usr_ip4_spec: ethtool userdef packet offset
 *
 * Set the offset data into the flow segment to be used to program HW
 * table for IPv4
 *
 * Return: 0 on success, negative on error
 */
static int ice_acl_set_ip4_usr_seg(struct ice_flow_seg_info *seg,
				   struct ethtool_usrip4_spec *usr_ip4_spec)
{
	int err;

	err = ice_ntuple_check_ip4_usr_seg(usr_ip4_spec);
	if (err)
		return err;

	ICE_FLOW_SET_HDRS(seg, ICE_FLOW_SEG_HDR_IPV4);
	ice_acl_set_ip4_addr_seg(seg);

	return 0;
}

/**
 * ice_acl_prof_add_ethtool - Check ethtool input set and add ACL profile
 * @pf: ice PF structure
 * @fsp: pointer to ethtool Rx flow specification
 *
 * Caller must hold hw->fdir_fltr_lock.
 *
 * Return: 0 on success and negative values for failure
 */
static int ice_acl_prof_add_ethtool(struct ice_pf *pf,
				    struct ethtool_rx_flow_spec *fsp)
{
	struct ice_flow_prof *prof = NULL;
	struct ice_acl_hw_prof *hw_prof;
	struct ice_flow_seg_info *seg;
	enum ice_fltr_ptype fltr_type;
	struct ice_hw *hw = &pf->hw;
	int err;

	lockdep_assert_held(&hw->fdir_fltr_lock);

	if (!hw->acl_prof)
		return -EOPNOTSUPP;

	seg = kzalloc_obj(*seg);
	if (!seg)
		return -ENOMEM;

	switch (fsp->flow_type & ~FLOW_EXT) {
	case TCP_V4_FLOW:
		err = ice_acl_set_ip4_seg(seg, &fsp->m_u.tcp_ip4_spec,
					  ICE_FLOW_SEG_HDR_TCP);
		break;
	case UDP_V4_FLOW:
		err = ice_acl_set_ip4_seg(seg, &fsp->m_u.tcp_ip4_spec,
					  ICE_FLOW_SEG_HDR_UDP);
		break;
	case SCTP_V4_FLOW:
		err = ice_acl_set_ip4_seg(seg, &fsp->m_u.tcp_ip4_spec,
					  ICE_FLOW_SEG_HDR_SCTP);
		break;
	case IPV4_USER_FLOW:
		err = ice_acl_set_ip4_usr_seg(seg, &fsp->m_u.usr_ip4_spec);
		break;
	default:
		err = -EOPNOTSUPP;
	}
	if (err)
		goto free_seg;

	fltr_type = ice_ethtool_flow_to_fltr(fsp->flow_type & ~FLOW_EXT);

	hw_prof = hw->acl_prof[fltr_type];
	if (!hw_prof) {
		hw_prof = kzalloc_obj(**hw->acl_prof);
		if (!hw_prof) {
			err = -ENOMEM;
			goto free_seg;
		}
	}

	if (hw_prof->seg) {
		/* This flow_type already has an input set.
		 * If it matches the requested input set then we are
		 * done. If it's different then it's an error.
		 */
		if (!memcmp(hw_prof->seg, seg, sizeof(*seg))) {
			kfree(seg);
			return 0;
		}

		err = -EINVAL;
		goto free_seg;
	}

	/* Add a profile for the given flow segment; ACL profiles do not
	 * use symmetric hashing.
	 */
	err = ice_flow_add_prof(hw, ICE_BLK_ACL, ICE_FLOW_RX, seg, 1, false,
				&prof);
	if (err)
		goto free_acl_prof;

	hw_prof->seg = seg;
	hw_prof->prof_id = prof->id;
	hw->acl_prof[fltr_type] = hw_prof;
	return 0;

free_acl_prof:
	if (hw_prof != hw->acl_prof[fltr_type])
		kfree(hw_prof);
free_seg:
	kfree(seg);

	return err;
}

/**
 * ice_acl_set_act_drop - setup drop action
 * @action: pointer to action
 */
static void ice_acl_set_act_drop(struct ice_flow_action *action)
{
	action->type = ICE_FLOW_ACT_DROP;
	action->data.acl_act.mdid = ICE_RX_MDID_PKT_DROP;
	action->data.acl_act.prio = ICE_ACL_ACT_PRIO;
	action->data.acl_act.value = cpu_to_le16(ICE_RX_PKT_DROP_DROP);
}

/**
 * ice_acl_set_act_fwd_queue - setup forward to queue action
 * @action: pointer to action
 * @queue_index: queue index
 */
static void ice_acl_set_act_fwd_queue(struct ice_flow_action *action,
				      s16 queue_index)
{
	action->type = ICE_FLOW_ACT_FWD_QUEUE;
	action->data.acl_act.mdid = ICE_RX_MDID_DST_Q;
	action->data.acl_act.prio = ICE_ACL_ACT_PRIO;
	action->data.acl_act.value = cpu_to_le16(queue_index);
}

/**
 * ice_acl_has_fwd_fltr_beyond - check for ACL forward-to-queue rules
 * @hw: pointer to the hardware structure
 * @nq: number of queues owned by the main VSI's first traffic class
 *
 * Context: caller must hold hw->fdir_fltr_lock.
 * Return: true if an ACL filter directs to a queue index >= @nq
 */
bool ice_acl_has_fwd_fltr_beyond(struct ice_hw *hw, u16 nq)
{
	struct ice_ntuple_fltr *rule;

	lockdep_assert_held(&hw->fdir_fltr_lock);

	list_for_each_entry(rule, &hw->fdir_list_head, fltr_node) {
		if (!rule->acl_fltr)
			continue;

		if (rule->dest_ctl !=
		    ICE_FLTR_PRGM_DESC_DEST_DIRECT_PKT_QINDEX)
			continue;

		if (rule->orig_q_index >= nq)
			return true;
	}

	return false;
}

/**
 * ice_acl_replay_fltrs - replay ACL filters from the SW filter list
 * @pf: board private structure
 *
 * Reprograms ACL TCAM entries after a reset using data preserved in the
 * SW filter list. Relies on ice_acl_replay_flows() having been called first
 * to restore the flow profiles.
 *
 * Caller must hold hw->fdir_fltr_lock.
 *
 * Return: 0 on success, negative on the first filter that failed to replay
 * (all filters are still attempted)
 */
int ice_acl_replay_fltrs(struct ice_pf *pf)
{
	struct ice_vsi *vsi = ice_get_main_vsi(pf);
	struct ice_hw *hw = &pf->hw;
	struct ice_ntuple_fltr *f_rule;
	int status = 0;

	lockdep_assert_held(&hw->fdir_fltr_lock);

	if (!vsi)
		return 0;

	list_for_each_entry(f_rule, &hw->fdir_list_head, fltr_node) {
		struct ice_flow_action acts[ICE_ACL_NUM_ACT];
		struct ice_acl_hw_prof *hw_prof;
		u64 entry_h = 0;
		int err;

		if (!f_rule->acl_fltr)
			continue;

		if (!hw->acl_prof || !hw->acl_prof[f_rule->flow_type] ||
		    !hw->acl_prof[f_rule->flow_type]->seg)
			continue;

		hw_prof = hw->acl_prof[f_rule->flow_type];

		memset(&acts, 0, sizeof(acts));
		if (f_rule->dest_ctl == ICE_FLTR_PRGM_DESC_DEST_DROP_PKT)
			ice_acl_set_act_drop(&acts[0]);
		else
			ice_acl_set_act_fwd_queue(&acts[0],
						  f_rule->orig_q_index);

		err = ice_flow_add_entry(hw, ICE_BLK_ACL, hw_prof->prof_id,
					 f_rule->fltr_id, vsi->idx,
					 ICE_FLOW_PRIO_NORMAL, f_rule, acts,
					 ICE_ACL_NUM_ACT, &entry_h);
		if (err) {
			dev_warn(ice_pf_to_dev(pf), "Could not reprogram filter %u, status %d\n",
				 f_rule->fltr_id, err);
			if (!status)
				status = err;
		}
	}

	return status;
}

/**
 * ice_acl_comp_rules - compare two ACL filters
 * @a: first ACL filter
 * @b: second ACL filter
 *
 * Values are compared only under their masks, since bits cleared in the mask
 * are don't-care in the HW entry.
 *
 * Return: true if a and b have identical masks and masked values, false
 * otherwise
 */
static bool
ice_acl_comp_rules(struct ice_ntuple_fltr *a, struct ice_ntuple_fltr *b)
{
	bool base_equal;

	if (a->flow_type != b->flow_type)
		return false;

	base_equal = a->mask.v4.dst_ip == b->mask.v4.dst_ip &&
		     (a->ip.v4.dst_ip & a->mask.v4.dst_ip) ==
		     (b->ip.v4.dst_ip & b->mask.v4.dst_ip) &&
		     a->mask.v4.src_ip == b->mask.v4.src_ip &&
		     (a->ip.v4.src_ip & a->mask.v4.src_ip) ==
		     (b->ip.v4.src_ip & b->mask.v4.src_ip);

	switch (a->flow_type) {
	case ICE_FLTR_PTYPE_NONF_IPV4_TCP:
	case ICE_FLTR_PTYPE_NONF_IPV4_UDP:
	case ICE_FLTR_PTYPE_NONF_IPV4_SCTP:
		return base_equal &&
		       a->mask.v4.dst_port == b->mask.v4.dst_port &&
		       (a->ip.v4.dst_port & a->mask.v4.dst_port) ==
		       (b->ip.v4.dst_port & b->mask.v4.dst_port) &&
		       a->mask.v4.src_port == b->mask.v4.src_port &&
		       (a->ip.v4.src_port & a->mask.v4.src_port) ==
		       (b->ip.v4.src_port & b->mask.v4.src_port);
	case ICE_FLTR_PTYPE_NONF_IPV4_OTHER:
		return base_equal &&
		       a->mask.v4.l4_header == b->mask.v4.l4_header &&
		       (a->ip.v4.l4_header & a->mask.v4.l4_header) ==
		       (b->ip.v4.l4_header & b->mask.v4.l4_header) &&
		       a->mask.v4.proto == b->mask.v4.proto &&
		       (a->ip.v4.proto & a->mask.v4.proto) ==
		       (b->ip.v4.proto & b->mask.v4.proto) &&
		       a->mask.v4.ip_ver == b->mask.v4.ip_ver &&
		       (a->ip.v4.ip_ver & a->mask.v4.ip_ver) ==
		       (b->ip.v4.ip_ver & b->mask.v4.ip_ver) &&
		       a->mask.v4.tos == b->mask.v4.tos &&
		       (a->ip.v4.tos & a->mask.v4.tos) ==
		       (b->ip.v4.tos & b->mask.v4.tos);
	default:
		return false;
	}
}

/**
 * ice_acl_rules_overlap - test if two ACL filters of one flow type overlap
 * @a: first ACL filter
 * @b: second ACL filter
 *
 * Only the match fields of the ACL filters themselves are compared. Flow
 * Director filters of flow type ether, which also match IPv4 packets, are
 * not considered.
 *
 * Return: true if some packet exists that matches both a's and b's masked
 * values, false otherwise
 */
static bool
ice_acl_rules_overlap(struct ice_ntuple_fltr *a, struct ice_ntuple_fltr *b)
{
	bool base_overlap;

	if (a->flow_type != b->flow_type)
		return false;

	base_overlap = !((a->ip.v4.dst_ip ^ b->ip.v4.dst_ip) &
			 a->mask.v4.dst_ip & b->mask.v4.dst_ip) &&
		       !((a->ip.v4.src_ip ^ b->ip.v4.src_ip) &
			 a->mask.v4.src_ip & b->mask.v4.src_ip);

	switch (a->flow_type) {
	case ICE_FLTR_PTYPE_NONF_IPV4_TCP:
	case ICE_FLTR_PTYPE_NONF_IPV4_UDP:
	case ICE_FLTR_PTYPE_NONF_IPV4_SCTP:
		return base_overlap &&
		       !((a->ip.v4.dst_port ^ b->ip.v4.dst_port) &
			 a->mask.v4.dst_port & b->mask.v4.dst_port) &&
		       !((a->ip.v4.src_port ^ b->ip.v4.src_port) &
			 a->mask.v4.src_port & b->mask.v4.src_port);
	case ICE_FLTR_PTYPE_NONF_IPV4_OTHER:
		return base_overlap &&
		       !((a->ip.v4.l4_header ^ b->ip.v4.l4_header) &
			 a->mask.v4.l4_header & b->mask.v4.l4_header) &&
		       !((a->ip.v4.proto ^ b->ip.v4.proto) &
			 a->mask.v4.proto & b->mask.v4.proto) &&
		       !((a->ip.v4.ip_ver ^ b->ip.v4.ip_ver) &
			 a->mask.v4.ip_ver & b->mask.v4.ip_ver) &&
		       !((a->ip.v4.tos ^ b->ip.v4.tos) &
			 a->mask.v4.tos & b->mask.v4.tos);
	default:
		return false;
	}
}

/**
 * ice_acl_is_dup_fltr - test if an ACL filter is a duplicate or overlaps
 * @hw: hardware data structure
 * @input: ACL filter to check
 *
 * The HW ACL TCAM precedence does not follow the ethtool location-based
 * rule-ordering contract, so a rule that overlaps an existing ACL or Flow
 * Director rule of the same flow type cannot be ordered correctly and is
 * rejected, same as an exact duplicate.
 *
 * Return: true if a filter with identical or overlapping match criteria
 * (same flow type, values and masks) already exists, unless it is at the
 * same location (an update), false otherwise
 */
static bool
ice_acl_is_dup_fltr(struct ice_hw *hw, struct ice_ntuple_fltr *input)
{
	struct ice_ntuple_fltr *rule;

	list_for_each_entry(rule, &hw->fdir_list_head, fltr_node) {
		/* Replacing the rule at the same location is an update, not
		 * a duplicate or an overlap - skip it.
		 */
		if (rule->fltr_id == input->fltr_id)
			continue;

		if (ice_acl_comp_rules(rule, input) ||
		    ice_acl_rules_overlap(rule, input))
			return true;
	}

	return false;
}

/**
 * ice_acl_fltr_overlaps_acl - test if a filter overlaps an existing ACL rule
 * @hw: hardware data structure
 * @input: filter to check
 *
 * Caller holds hw->fdir_fltr_lock.
 *
 * Return: true if input overlaps an existing ACL rule of the same flow type,
 * false otherwise
 */
bool ice_acl_fltr_overlaps_acl(struct ice_hw *hw, struct ice_ntuple_fltr *input)
{
	struct ice_ntuple_fltr *rule;

	list_for_each_entry(rule, &hw->fdir_list_head, fltr_node) {
		if (!rule->acl_fltr || rule->fltr_id == input->fltr_id)
			continue;

		if (ice_acl_rules_overlap(rule, input))
			return true;
	}

	return false;
}

/**
 * ice_acl_add_rule_ethtool - add an ACL rule
 * @vsi: pointer to target VSI
 * @cmd: ethtool command describing the ACL rule to add
 *
 * Return: 0 on success and negative values for failure
 */
int ice_acl_add_rule_ethtool(struct ice_vsi *vsi, struct ethtool_rxnfc *cmd)
{
	enum ice_fltr_ptype old_flow = ICE_FLTR_PTYPE_NONF_NONE;
	struct ice_flow_action acts[ICE_ACL_NUM_ACT];
	struct ethtool_rx_flow_spec *fsp;
	struct ice_acl_hw_prof *hw_prof;
	struct ice_ntuple_fltr *input, *old_fltr;
	u64 entry_h = 0, old_entry_h;
	enum ice_fltr_ptype flow;
	struct device *dev;
	struct ice_pf *pf;
	struct ice_hw *hw;
	int err;

	pf = vsi->back;
	hw = &pf->hw;
	dev = ice_pf_to_dev(pf);

	fsp = (struct ethtool_rx_flow_spec *)&cmd->fs;
	flow = ice_ethtool_flow_to_fltr(fsp->flow_type & ~FLOW_EXT);

	/* ACL key does not include VLAN fields; refuse instead of silently
	 * offloading a broader rule than requested.
	 */
	if ((fsp->flow_type & FLOW_EXT) &&
	    (fsp->m_ext.vlan_etype || fsp->m_ext.vlan_tci)) {
		dev_info(dev, "Failed to add filter. VLAN match is not supported for ACL filters.\n");
		return -EOPNOTSUPP;
	}

	/* Add new rule */
	input = kzalloc_obj(*input);
	if (!input)
		return -ENOMEM;

	err = ice_ntuple_set_input_set(vsi, ICE_BLK_ACL, fsp, input);
	if (err)
		goto free_input;

	/* The ACL queue action is relative to the main VSI. Steering main VSI
	 * traffic into a ring owned by an ADQ channel VSI stalls that ring for
	 * the channel's own traffic.
	 */
	if (input->dest_ctl == ICE_FLTR_PRGM_DESC_DEST_DIRECT_PKT_QINDEX &&
	    input->dest_vsi != vsi->idx) {
		dev_err(dev, "Failed to add filter. ACL filters cannot direct to ADQ channel queue %u.\n",
			input->orig_q_index);
		err = -EOPNOTSUPP;
		goto free_input;
	}

	/* Hold fdir_fltr_lock across the whole prof-add/find/add/update/
	 * remove sequence so a reset cannot destroy/recreate hw->acl_tbl,
	 * its scenarios or acl_prof[]->seg out from under this path while
	 * it still holds their handles.
	 */
	mutex_lock(&hw->fdir_fltr_lock);

	if (!test_bit(ICE_FLAG_ACL_ENA, pf->flags) || !hw->acl_tbl ||
	    ice_is_reset_in_progress(pf->state)) {
		err = -EBUSY;
		goto unlock;
	}

	err = ice_acl_prof_add_ethtool(pf, fsp);
	if (err)
		goto unlock;

	if (ice_acl_is_dup_fltr(hw, input)) {
		dev_info(dev, "Failed to add filter. Rule overlaps an existing ACL or FDir rule of the same flow type.\n");
		err = -EINVAL;
		goto rem_prof;
	}

	memset(&acts, 0, sizeof(acts));
	if (fsp->ring_cookie == RX_CLS_FLOW_DISC)
		ice_acl_set_act_drop(&acts[0]);
	else
		/* DST_Q is relative to the switch-selected (main) VSI; use
		 * the non-ADQ-relative ring
		 */
		ice_acl_set_act_fwd_queue(&acts[0], input->orig_q_index);

	hw_prof = hw->acl_prof[flow];

	/* Look up existing HW entry before adding/replacing, so we can
	 * remove it if the new entry has different match data and a fresh
	 * TCAM slot was allocated instead of updating in place.
	 */
	old_entry_h = ice_flow_find_entry(hw, ICE_BLK_ACL, fsp->location);

	/* Cache the old filter's flow type now. For an ACL->ACL replacement
	 * __ice_ntuple_update_list_entry() frees old_fltr but does not
	 * release the old flow type's ACL profile. Release it ourselves
	 * below once the old entry has been removed, if no filter of that
	 * type is left.
	 */
	old_fltr = ice_fdir_find_fltr_by_idx(hw, fsp->location);
	if (old_fltr && old_fltr->acl_fltr && old_fltr->flow_type != flow)
		old_flow = old_fltr->flow_type;

	err = ice_flow_add_entry(hw, ICE_BLK_ACL, hw_prof->prof_id,
				 fsp->location, vsi->idx, ICE_FLOW_PRIO_NORMAL,
				 input, acts, ICE_ACL_NUM_ACT, &entry_h);
	if (err) {
		dev_err(dev, "Could not add flow entry %d\n", flow);
		goto rem_prof;
	}

	input->acl_fltr = true;

	/* input struct is added to the HW filter list. HW may already run
	 * the new action (in-place update), so don't bail out on a pending
	 * reset here: keep SW in sync with HW, the reset replays the list.
	 */
	err = __ice_ntuple_update_list_entry(pf, input, fsp->location);
	if (err)
		goto del_entry;

	/* Sweep every stale entry at this location (same ID), keeping only
	 * the one this call just added/updated. A previous replacement may
	 * have left a stale duplicate behind if its removal failed; this
	 * retries it alongside the one from this call. The SW filter list
	 * already points at the new entry, so do not unwind on failure.
	 * An AdminQ failure here leaves the stale entry tracked in the
	 * profile (same ID, TCAM slot still allocated) and possibly still
	 * matching with its old action. It is retried when the ACL rule at
	 * this location is next updated, deleted or replaced, or, once a
	 * Flow Director filter has taken the location over, only when an ACL
	 * rule is added at it again. Otherwise it is removed together with
	 * its profile (e.g. NTUPLE disabled) or freed on reset. Warn so the
	 * user knows.
	 */
	err = ice_flow_rem_entries_by_id(hw, ICE_BLK_ACL, fsp->location,
					 entry_h);
	if (err && err != -ENOENT)
		dev_warn(dev, "Failed to remove stale ACL entry for location %u\n",
			 fsp->location);
	err = 0;

	/* The old rule was the last one of its flow type; release that
	 * flow type's profile now that its stale entry has been removed.
	 */
	if (old_flow != ICE_FLTR_PTYPE_NONF_NONE && !hw->acl_fltr_cnt[old_flow])
		ice_acl_rem_flow(hw, old_flow);

	mutex_unlock(&hw->fdir_fltr_lock);

	return 0;

del_entry:
	/* On an in-place update entry_h is the pre-existing entry, still
	 * owned by the filter already in the list; only remove it here if
	 * it was freshly allocated for this request.
	 */
	if (entry_h != old_entry_h)
		ice_flow_rem_entry(hw, ICE_BLK_ACL, entry_h);

rem_prof:
	/* Remove the flow profile association just created by
	 * ice_acl_prof_add_ethtool() if this is the only (about to fail)
	 * filter of this flow type, so it doesn't leak a profile/scenario
	 * association for a flow type with no filters.
	 */
	if (!hw->acl_fltr_cnt[flow])
		ice_acl_rem_flow(hw, flow);

unlock:
	mutex_unlock(&hw->fdir_fltr_lock);

free_input:
	kfree(input);

	return err;
}
