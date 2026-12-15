/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (C) 2018-2026, Intel Corporation. */

#ifndef _ICE_ACL_H_
#define _ICE_ACL_H_

#include "ice_common.h"

/* Marks a PF scenario slot as unused in the ACL profile extraction table */
#define ICE_ACL_INVALID_SCEN		0x3f

#define ICE_ACL_TBL_PARAMS_DEP_TBLS_MAX	15
struct ice_acl_tbl_params {
	u16 width;	/* Select/match bytes */
	u16 depth;	/* Number of entries */
	u16 dep_tbls[ICE_ACL_TBL_PARAMS_DEP_TBLS_MAX];
	u8 num_dep_tbls;	/* Number of valid entries in dep_tbls */
	u8 entry_act_pairs;	/* Action pairs per entry */
	u8 concurr;		/* Concurrent table lookup enable */
};

#define ICE_ACL_ACT_MEM_ACT_MEM_INVAL	0xff
struct ice_acl_act_mem {
	u8 act_mem;
	u8 member_of_tcam;
};

struct ice_acl_tbl {
	/* TCAM configuration */
	u8 first_tcam;
	u8 last_tcam;
	/* Row window [first_entry, last_entry] allocated in each TCAM from
	 * first_tcam to last_tcam
	 */
	u16 first_entry;
	u16 last_entry;
	u16 id;

	/* List of active scenarios */
	struct list_head scens;

	struct ice_acl_tbl_params info;
	struct ice_acl_act_mem act_mems[ICE_AQC_MAX_ACTION_MEMORIES];

	/* Keep track of available 64-entry chunks in TCAMs */
	DECLARE_BITMAP(avail, ICE_AQC_ACL_ALLOC_UNITS);
};

#define ICE_MAX_ACL_TCAM_ENTRY (ICE_AQC_ACL_TCAM_DEPTH * ICE_AQC_ACL_SLICES)
enum ice_acl_entry_prio {
	ICE_ACL_PRIO_LOW = 0,
	ICE_ACL_PRIO_NORMAL,
	ICE_ACL_PRIO_HIGH,
	ICE_ACL_MAX_PRIO
};

/* Size of fields always present in a scenario */
#define ICE_ACL_SCEN_MIN_WIDTH			0x2
/* Max scenario width the Byte Selection Base can encode: entry 0 is unused
 * and the last two entries hold the profile ID and range checker, so at most
 * 6 cascaded TCAMs (28 data bytes + PID + range checker) fit.
 */
#define ICE_ACL_SCEN_MAX_WIDTH			30

#define ICE_ACL_SCEN_PID_IDX_IN_TCAM		0x3
#define ICE_ACL_SCEN_RNG_CHK_IDX_IN_TCAM	0x4
/* Scenario structure
 * A scenario is a logical partition within an ACL table. It can span more
 * than one TCAM in cascade mode to support select/mask key widths larger
 * than the width of a TCAM. It can also span more than one TCAM in stacked
 * mode to support larger number of entries than what a TCAM can hold. It is
 * used to select values from selection bases (field vectors holding extract
 * protocol header fields) to form lookup keys, and to associate action memory
 * banks to the TCAMs used.
 */
struct ice_acl_scen {
	struct list_head list_entry;
	/* If nth bit of act_mem_bitmap is set, then nth action memory will
	 * participate in this scenario
	 */
	DECLARE_BITMAP(act_mem_bitmap, ICE_AQC_MAX_ACTION_MEMORIES);

	/* If nth bit of entry_bitmap is set, then nth entry is
	 * currently allocated/in-use in this scenario
	 */
	DECLARE_BITMAP(entry_bitmap, ICE_MAX_ACL_TCAM_ENTRY);
	u16 first_idx[ICE_ACL_MAX_PRIO];
	u16 last_idx[ICE_ACL_MAX_PRIO];

	u16 id;
	/* Device-wide linear TCAM entry index of the first entry
	 * (tcam_idx * ICE_AQC_ACL_TCAM_DEPTH + row), not table-relative
	 */
	u16 start;
	u16 width;	/* Number of select/mask bytes */
	u16 num_entry;	/* Number of scenario entry */
	/* Device-wide linear TCAM entry index of the last entry */
	u16 end;
	u8 eff_width;	/* Available width in bytes to match */
	u8 pid_idx;	/* Byte index used to match profile ID */
};

/* Input fields needed to allocate ACL table */
struct ice_acl_alloc_tbl {
	/* Table's width in number of bytes matched */
	u16 width;
	/* Table's depth in number of entries. */
	u16 depth;
	u8 num_dependent_alloc_ids;
	/* true for concurrent table type */
	u8 concurr;

	/* Amount of action pairs per table entry. Minimal valid
	 * value for this field is 1 (e.g. single pair of actions)
	 */
	u8 act_pairs_per_entry;
	union {
		struct ice_aqc_acl_alloc_table_data data_buf;
		struct ice_aqc_acl_generic resp_buf;
	} buf;
};

int ice_acl_create_tbl(struct ice_hw *hw, struct ice_acl_tbl_params *params);
void ice_acl_destroy_tbl(struct ice_hw *hw);
void ice_acl_free_tbl_sw(struct ice_hw *hw);
int ice_acl_create_scen(struct ice_hw *hw, u16 match_width, u16 num_entries,
			u16 *scen_id);
int ice_aq_alloc_acl_tbl(struct ice_hw *hw, struct ice_acl_alloc_tbl *tbl,
			 struct ice_sq_cd *cd);
int ice_aq_dealloc_acl_tbl(struct ice_hw *hw, u16 alloc_id,
			   struct ice_aqc_acl_generic *buf,
			   struct ice_sq_cd *cd);
int ice_aq_program_acl_entry(struct ice_hw *hw, u8 tcam_idx, u16 entry_idx,
			     struct ice_aqc_acl_data *buf,
			     struct ice_sq_cd *cd);
int ice_aq_program_actpair(struct ice_hw *hw, u8 act_mem_idx, u16 act_entry_idx,
			   struct ice_aqc_actpair *buf, struct ice_sq_cd *cd);
int ice_aq_program_acl_prof_xtrct(struct ice_hw *hw, u8 prof_id,
				  struct ice_aqc_acl_prof_generic_frmt *buf,
				  struct ice_sq_cd *cd);
int ice_aq_query_acl_prof(struct ice_hw *hw, u8 prof_id,
			  struct ice_aqc_acl_prof_generic_frmt *buf,
			  struct ice_sq_cd *cd);
int ice_aq_alloc_acl_scen(struct ice_hw *hw, u16 *scen_id,
			  struct ice_aqc_acl_scen *buf, struct ice_sq_cd *cd);
int ice_aq_dealloc_acl_scen(struct ice_hw *hw, u16 scen_id,
			    struct ice_sq_cd *cd);
int ice_aq_update_acl_scen(struct ice_hw *hw, u16 scen_id,
			   struct ice_aqc_acl_scen *buf, struct ice_sq_cd *cd);
int ice_aq_query_acl_scen(struct ice_hw *hw, u16 scen_id,
			  struct ice_aqc_acl_scen *buf, struct ice_sq_cd *cd);
int ice_acl_add_entry(struct ice_hw *hw, struct ice_acl_scen *scen,
		      enum ice_acl_entry_prio prio, u8 *keys, u8 *inverts,
		      struct ice_acl_act_entry *acts, u8 acts_cnt,
		      u16 *entry_idx);
int ice_acl_prog_act(struct ice_hw *hw, struct ice_acl_scen *scen,
		     struct ice_acl_act_entry *acts, u8 acts_cnt,
		     u16 entry_idx);
int ice_acl_rem_entry(struct ice_hw *hw, struct ice_acl_scen *scen,
		      u16 entry_idx);

#endif /* _ICE_ACL_H_ */
