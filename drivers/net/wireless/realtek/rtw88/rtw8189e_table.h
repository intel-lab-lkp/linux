/* SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause */
/* Copyright(c) 2026 Alex Novak <neur-alx@agentmail.to>
 */

#ifndef __RTW8189E_TABLE_H__
#define __RTW8189E_TABLE_H__

extern const struct rtw_table rtw8189e_mac_tbl;
extern const struct rtw_table rtw8189e_agc_tbl;
extern const struct rtw_table rtw8189e_bb_tbl;
extern const struct rtw_table rtw8189e_bb_pg_tbl;
extern const struct rtw_table rtw8189e_rf_a_tbl;
extern const struct rtw_table rtw8189e_txpwr_lmt_tbl;

enum s9082c_phy_op {
	S9082C_OP_BB_SET = 0,
	S9082C_OP_BB_ND  = 1,
	S9082C_OP_DIRECT = 2,
};

struct s9082c_rf_step {
	u32 val;
	u8 sleep_ms;
};

struct s9082c_mac_step {
	u16 reg;
	u32 val;
};

struct s9082c_phy_step {
	u8 op;
	u16 reg;
	u32 mask;
	u32 val;
};

struct s9082c_agc_step {
	u16 reg;
	u32 val;
};

extern const struct s9082c_rf_step s9082c_rf_init_seq[];
extern const size_t s9082c_rf_init_seq_len;
extern const struct s9082c_mac_step s9082c_mac_init_seq[];
extern const size_t s9082c_mac_init_seq_len;
extern const struct s9082c_phy_step s9082c_phy_init_seq[];
extern const size_t s9082c_phy_init_seq_len;
extern const struct s9082c_agc_step s9082c_agc_init_seq[];
extern const size_t s9082c_agc_init_seq_len;

#endif
