/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Copyright (C) 2026 Wenjie Qiao <wenjie.qiao@amlogic.com>
 *
 * All registers and magic values are taken from Amlogic's GPL kernel sources:
 *   Copyright (C) 2026 Amlogic, Inc.
 */

#ifndef __MESON_IVCS_HDMI_H
#define __MESON_IVCS_HDMI_H

#include <linux/bitfield.h>
#include <linux/bits.h>

#define LEN_TPI_DDC_FIFO_SIZE         16
/*
 * Refer to the HDMI 2.1b specification, sections 10.3.2 and 10.4:
 * 0xA8/0xA9: SCDC address, bit 0 set for read, clear for write
 * 0x20: TMDS configuration, used to send div40
 */
#define DDC_SCDC_ADDR                 0xA8
#define DDC_SCDCDIV_ADDR              0x20

enum hpd_state {
	HDMITX_IVCS_DISCONNECT = 0,
	HDMITX_IVCS_MEASURING = 1,
	HDMITX_IVCS_CONNECT = 2,
};

/* HDMI TX soft reset */
#define RESET_18OR10TO20              BIT(0)
#define RESET_SOFTWARE_LOGIC          BIT(1)
#define RESET_CIPHER_ENGINE           BIT(2)
#define RESET_HW_TPI                  BIT(3)
#define RESET_HDCP2X_LOGIC            BIT(4)
#define RESET_PFIFO                   BIT(5)

/*
 * Bit 15-10: RW Reserved. Default 1
 * Bit 9 RW sw_reset_i2c
 * Bit 8 RW sw_reset_axiarb
 * Bit 7 RW Reserved. Default 1, sw_reset_emp
 * Bit 6 RW Reserved. Default 1, sw_reset_flt
 * Bit 5 RW Reserved. Default 1, sw_reset_hdcp22
 * Bit 4 RW sw_reset_phyif: PHY interface. 1=Apply reset; 0=Release from reset.
 *     Default 1.
 * Bit 3 RW sw_reset_intr: interrupt module. 1=Apply reset;
 *     0=Release from reset.
 *     Default 1.
 * Bit 2 RW sw_reset_mem: KSV/REVOC mem. 1=Apply reset; 0=Release from reset.
 *     Default 1.
 * Bit 1 RW sw_reset_rnd: random number interface to HDCP. 1=Apply reset;
 *     0=Release from reset. Default 1.
 * Bit 0 RW sw_reset_core: connects to IP's ~irstz. 1=Apply reset;
 *     0=Release from reset. Default 1.
 */
#define HDMITX_TOP_SW_RESET           (0x000 << 2)

/*
 * Enable internal pixclk, tmds_clk, spdif_clk, i2s_clk, cecclk
 * [31] free_clk_en
 * [13] aud_mclk_sel: 0=Use i2s_mclk; 1=Use spdif_clk. For ACR.
 * [12] i2s_ws_inv
 * [11] i2s_clk_inv
 * [ 9] tmds_clk_inv
 * [ 8] pixel_clk_inv
 * [ 3] i2s_clk_enable
 * [ 2] spdif_clk_enable
 * [ 1] tmds_clk_enable
 * [ 0] pixel_clk_enable
 */
#define HDMITX_TOP_CLK_CNTL           (0x001 << 2)

#define HDMITX_TOP_PIX_CLK_EN          BIT(0)
#define HDMITX_TOP_TMDS_CLK_EN         BIT(1)
#define HDMITX_TOP_SPDIF_CLK_EN        BIT(2)
#define HDMITX_TOP_I2S_CLK_EN          BIT(3)
#define HDMITX_TOP_AUD_MCLK_SEL        BIT(13)

/*
 * Glitch-filter HPD and RxSense
 * [31:28] rxsense_glitch_width: Filter out glitch width <= hpd_glitch_width
 * [27:16] rxsense_valid_width: Filter out signal stable width <= hpd_valid_width*1024
 * [15:12] hpd_glitch_width: Filter out glitch width <= hpd_glitch_width
 * [11: 0] hpd_valid_width: Filter out signal stable width <= hpd_valid_width*1024
 */
#define HDMITX_TOP_HPD_FILTER         (0x002 << 2)

/*
 * [8] hdcp_topology_err
 * [7] rxsense_fall
 * [6] rxsense_rise
 * [5] err_i2c_timeout_pls
 * [4] hs_intr
 * [3] core_aon_intr_rise
 * [2] hpd_fall_intr
 * [1] hpd_rise_intr
 * [0] core_pwd_intr_rise
 */
#define HDMITX_TOP_INTR_MASKN         (0x003 << 2)

/*
 * [31] R  IP interrupt status
 * [30] RW intr_stat: For each bit, write 1 to manually set the interrupt
 *         bit, read back the interrupt status.
 * [ 7] RW rxsense_fall
 * [ 6] RW rxsense_rise
 * [ 5] RW err_i2c_timeout
 * [ 2] RW hpd_fall
 * [ 1] RW hpd_rise
 * [ 0] RW IP interrupt
 */
#define HDMITX_TOP_INTR_STAT          (0x004 << 2)

/*
 * [8]      hdcp_topology_err
 * [7]      rxsense_fall
 * [6]      rxsense_rise
 * [5]      err_i2c_timeout_pls
 * [4]      hs_intr
 * [3]      core_aon_intr_rise
 * [2]      hpd_fall
 * [1]      hpd_rise
 * [0]      core_pwd_intr_rise
 */
#define HDMITX_TOP_INTR_STAT_CLR      (0x005 << 2)

#define HDMITX_TOP_INTR_CORE          BIT(0)
#define HDMITX_TOP_INTR_HPD_RISE      BIT(1)
#define HDMITX_TOP_INTR_HPD_FALL      BIT(2)
#define HDMITX_TOP_INTR_RXSENSE_RISE  BIT(6)
#define HDMITX_TOP_INTR_RXSENSE_FALL  BIT(7)

/*
 * [31:16] Reserved (R)
 * [15]    Reserved
 * [14:12] tmds_sel: 3'b000=output zero, 3'b001=normal TMDS data,
 *                   3'b010=PRBS data, 3'b100=shift pattern
 * [11: 9] shift_pttn_repeat: 0=new pattern every 1 clk cycle,
 *                            ... 7=new pattern every 8 clk cycles
 * [    8] shift_pttn_en: 1=enable shift pattern generator, 0=disable
 * [ 7: 5] Reserved
 * [ 4: 3] prbs_pttn_mode: 0=PRBS11, 1=PRBS15, 2=PRBS7, 3=PRBS31
 * [ 2: 1] prbs_pttn_width: 0=idle, 1=8-bit, 2=1-bit, 3=10-bit
 * [    0] prbs_pttn_en: 1=enable PRBS generator, 0=disable
 */
#define HDMITX_TOP_BIST_CNTL          (0x006 << 2)

#define HDMITX_BIST_CNTL_TMDS_SEL_NORMAL BIT(12)

/*
 * [31:26] Reserved (R)
 * [25:16] tmds_clk_pttn[19:10] (RW)
 * [15:10] Reserved (R)
 * [9:0]   tmds_clk_pttn[9:0]   (RW)
 */
#define HDMITX_TOP_TMDS_CLK_PTTN_01   (0x00A << 2)

#define HDMITX_TMDS_CLK_PTTN_01_HIGH_MASK  GENMASK(25, 16)
#define HDMITX_TMDS_CLK_PTTN_01_HIGH(x)    FIELD_PREP(HDMITX_TMDS_CLK_PTTN_01_HIGH_MASK, x)
#define HDMITX_TMDS_CLK_PTTN_01_LOW_MASK   GENMASK(9, 0)
#define HDMITX_TMDS_CLK_PTTN_01_LOW(x)     FIELD_PREP(HDMITX_TMDS_CLK_PTTN_01_LOW_MASK, x)

/*
 * [31:26] Reserved (R)
 * [25:16] tmds_clk_pttn[39:30] (RW)
 * [15:10] Reserved (R)
 * [ 9: 0] tmds_clk_pttn[29:20] (RW)
 */
#define HDMITX_TOP_TMDS_CLK_PTTN_23   (0x00B << 2)

#define HDMITX_TMDS_CLK_PTTN_23_HIGH_MASK  GENMASK(25, 16)
#define HDMITX_TMDS_CLK_PTTN_23_HIGH(x)    FIELD_PREP(HDMITX_TMDS_CLK_PTTN_23_HIGH_MASK, x)
#define HDMITX_TMDS_CLK_PTTN_23_LOW_MASK   GENMASK(9, 0)
#define HDMITX_TMDS_CLK_PTTN_23_LOW(x)     FIELD_PREP(HDMITX_TMDS_CLK_PTTN_23_LOW_MASK, x)
#define HDMITX_TMDS_CLK_PTTN_10BIT_MASK    0x3ff
#define HDMITX_TMDS_CLK_PTTN_5BIT_PATTERN  0x1f

/*
 * [31:2] Reserved (R)
 * [   1] shift_tmds_clk_pttn: 1=enable shifting clk pattern
 *                             (used when TMDS CLK rate = char rate / 4) (RW)
 * [   0] load_tmds_clk_pttn: write 1 to load tmds_clk_pttn to HW,
 *                            always read back 0 (W)
 */
#define HDMITX_TOP_TMDS_CLK_PTTN_CNTL (0x00C << 2)

#define HDMITX_TMDS_CLK_PTTN_CNTL_SHIFT  BIT(1)
#define HDMITX_TMDS_CLK_PTTN_CNTL_LOAD   BIT(0)


/*
 * [26:24] infilter_ddc_intern_clk_divide
 * [23:16] infilter_ddc_sample_clk_divide
 */
#define HDMITX_TOP_INFILTER           (0x01D << 2)

#define HDMITX_TOP_INFILTER_DDC_CLK_DIV_MASK   GENMASK(26, 24)

#define HDMITX_TOP_SEC_SCRATCH        (0x01F << 2)

/*
 * [   17] HS_polarity
 * [   16] VS_polarity
 * [15: 0] HS_latency: assert an HS_INTR after seeing VS pulse,
 *         and after seeing HS_latency number of HS pulses.
 */
#define HDMITX_TOP_HS_INTR_CNTL       (0x021 << 2)

#define HDMITX_TOP_HS_INTR_CNTL_HS_LATENCY_MASK  GENMASK(15, 0)
#define HDMITX_TOP_HS_INTR_CNTL_VS_POLARITY      BIT(16)
#define HDMITX_TOP_HS_INTR_CNTL_HS_POLARITY      BIT(17)

/*
 * [30:16] cntl_vactive
 * [14: 0] cntl_hactive
 */
#define HDMITX_TOP_HV_ACTIVE          (0x023 << 2)

#define HV_ACTIVE(v, h)	(FIELD_PREP(GENMASK(30, 16), (v)) | \
				 FIELD_PREP(GENMASK(14, 0), (h)))

/*
 * After I2C Start bit,
 * if I2C bus is static for more than i2c_busy_cnt_max number of cycles,
 * an error interrupt will happen.
 */
#define HDMITX_TOP_I2C_BUSY_CNT_MAX   (0x028 << 2)

#define HDMITX_TOP_I2C_BUSY_CNT_MAX_VAL	  (0x1E)

/*
 * [29:20] Video data for tmds channel 2, when override
 * [19:10] Video data for tmds channel 1, when override
 * [ 9: 0] Video data for tmds channel 0, when override
 */
#define HDMITX_TOP_SEC_VIDEO_OVR      (0x033 << 2)

#define SEC_VIDEO_OVR_TMDS2(x)        (((x) << 20) & GENMASK(29, 20))
#define SEC_VIDEO_OVR_TMDS1(x)        (((x) << 10) & GENMASK(19, 10))
#define SEC_VIDEO_OVR_TMDS0(x)        (((x) << 0) & GENMASK(9, 0))

/*
 * [   31] cntl_hdcp14_min_size_v_en
 * [28:16] cntl_hdcp14_min_size_v
 * [   15] cntl_hdcp14_min_size_h_en
 * [13: 0] cntl_hdcp14_min_size_h
 */
#define HDMITX_TOP_HDCP14_MIN_SIZE    (0x034 << 2)

/*
 * [   31] cntl_hdcp22_min_size_v_en
 * [28:16] cntl_hdcp22_min_size_v
 * [   15] cntl_hdcp22_min_size_h_en
 * [13: 0] cntl_hdcp22_min_size_h
 */
#define HDMITX_TOP_HDCP22_MIN_SIZE    (0x035 << 2)

#define INTR3_IVCTX                   0x0000
#define INTR3_MASK_IVCTX              0x0001
#define DDC_MANUAL_IVCTX              0x0002

/* [7:1]       reg_ddc_addr */
#define DDC_ADDR_IVCTX                0x0003
#define DDC_ADDR_REG                  0xFE

/* [7:0]       reg_ddc_segment */
#define DDC_SEGM_IVCTX                0x0004

/* [7:0]       reg_ddc_offset */
#define DDC_OFFSET_IVCTX              0x0005

/* [7:0]       reg_ddc_din_cnt[7:0] */
#define DDC_DIN_CNT1_IVCTX            0x0006

/* [1:0]       reg_ddc_din_cnt[9:8] */
#define DDC_DIN_CNT2_IVCTX            0x0007

/*
 * [7]      rsvd
 * [6]      reg_ddc_bus_low
 * [5]      reg_ddc_no_ack
 * [4]      ddc_i2c_in_prog
 * [3]      ddc_fifo_full
 * [2]      ddc_fifo_empty
 * [1]      ddc_fifo_read_in_sue
 * [0]      ddc_fifo_write_in_use
 */
#define DDC_STATUS_IVCTX              0x0008

#define DDC_STATUS_BUSLOW             BIT(6)
#define DDC_STATUS_NACK               BIT(5)
#define DDC_STATUS_INPROG             BIT(4)
#define DDC_STATUS_FIFOFULL           BIT(3)
#define DDC_STATUS_FIFOEMPTY          BIT(2)
#define DDC_STATUS_FIFOREADINUSE      BIT(1)
#define DDC_STATUS_FIFOWRITEINUSE     BIT(0)

/*
 * [  6]      reg_hdcp_ddc_en
 * [  5]      reg_sda_del_en
 * [  4]      reg_ddc_flt_en
 * [3:0]      reg_ddc_cmd
 */
#define DDC_CMD_IVCTX                 0x0009

#define DDC_CMD_HDCP_DDC_EN           BIT(6)
#define DDC_CMD_SDA_DEL_EN            BIT(5)
#define DDC_CMD_DDC_FLT_EN            BIT(4)
#define DDC_CMD_ENHANCED_DDC_READ     0x04
#define DDC_CMD_SEQUENTIAL_READ       0x02
#define DDC_CMD_DDC_CMD               0x0F
#define DDC_CMD_ABORT_TRANSACTION     0x0F
#define DDC_CMD_CLK_RESET             0x0A
#define DDC_CMD_CLR_FIFO              0x09
#define DDC_CMD_SEQ_RW_REQUIRE_ACK    0x07
#define DDC_CMD_SEQ_RW_IGNORE_ACK     0x06
#define DDC_CMD_SEQ_RD_NO_ACK         0x02
#define DDC_CMD_SEQ_RD_ACK            0x01

/* [7:0]       ddc_data_out */
#define DDC_DATA_AON_IVCTX            0x000A

/* [4:0]       ddc_data_out_cnt */
#define DDC_DOUT_CNT_IVCTX            0x000B

#define DDC_DOUT_CNT_DATA_OUT_CNT     0x1F

/*
 * [  4]      reg_sw_rst
 * [  3]      reg_hw_tpi_sm_rst
 * [  2]      reg_clk_prif_sel
 * [1:0]      reg_oclkdiv: 00:by4; 01:by8(default); 10:by 16; 11:by 32
 */
#define AON_CYP_CTL_IVCTX             0x0018

#define AON_CYP_CTL_IVCTX_OCLKDIV_MASK     GENMASK(1, 0)

/*
 * [7]      reg_tclk_frm_8b10b
 * [6]      reg_osc_en
 * [5]      reg_hdmi2p1_en
 * [4]      reg_tclk_frm_io
 * [3]      reg_cod_tdm_en
 * [2]      reg_mhl3_priv
 * [1]      reg_mhl3_en
 * [0]      reg_hdmi_en
 */
#define SOC_FUNC_SEL_IVCTX            0x010B

#define SOC_FUNC_SEL_IVCTX_HDMI_EN    BIT(0)

/*
 * [7:4]      reg_clk_en
 * [  3]      reg_p1_PDIdck_n
 * [  2]      reg_PDIdck_n
 * [  1]      reg_pd_mhl_clk_n
 * [  0]      reg_pd_dipt_clk_n
 * System Clock PWD Register
 */
#define CLKPWD_IVCTX                  0x010D

/*
 * [3]      reg_tclk_soft_rst: Soft reset for the logic working in tclk domain
 *            0=Reset inactive
 *            1=Reset active
 * [2]      reg_fifo18or10to20_sw_rst: 18or10to20 fifos Software reset
 *            0=Reset inactive
 *            1=Reset active
 * [1]      reg_pfifo_rst: PCLK to TCLK Video FIFO Software reset
 *            0=Reset inactive
 *            1=Reset active
 * [0]      reg_sw_rst: Software Reset. Reset all internal logic;
 *            except register interface; hdcp; and EEPROM interface.
 *            Note: asserting Software Reset will not reset writable register contents:
 *            1 - Reset
 *            0 - Normal operation (default).
 */
#define PWD_SRST_IVCTX                0x0110

/*
 * [  7]      reg_tmds_sel_hs_gen_logic
 * [  6]      reg_tmds_sel_de_gen_logic
 * [5:4]      reg_tmds_en_new_vs_logic
 * [3:2]      reg_tmds_en_new_hs_logic
 * [1:0]      reg_tmds_en_new_de_logic
 */
#define PCLK2TMDS_MISC0_IVCTX         0x012A

#define PCLK2TMDS_MISC0_TMDS_EN_DE_LOG_MASK         GENMASK(1, 0)

#define PCLK2TMDS_MISC1_IVCTX         0x012B
#define HDCP2X_CONTROL_IVCTX          0x012C
#define VIDGEN_CONTROL_IVCTX          0x012D
#define VP_BUF_ALIGN_STATUS_IVCTX     0x012E

/*
 * [7:4]      reserved
 * [3:2]      reg_clk_cypress_pclknx_div
 * [1:0]      reg_clk_cypress_pclk_div
 */
#define CLK_DIV_CNTRL_IVCTX           0x012F

/*
 * [7:4]       reg_forcerdy_sel
 * [  3]       reg_forcerdy_en
 * [  2]       rsen
 * [  1]       hpdPin
 * [  0]       p_stable
 */
#define SYS_STAT_IVCTX                0x0201

#define SYS_STAT_P_STABLE             BIT(0)

/*
 * [6]      hdcp_enc_on
 * [5]      hdcp_bksv_err
 * [4]      reg_rx_rptr
 * [3]      reg_an_stop
 * [2]      reg_cp_resetn
 * [1]      hdcp_ri_rdy
 * [0]      reg_enc_en
 */
#define HDCP_CTRL_IVCTX               0x020F

/*
 * [  7]       reg_clkratio_sw_en
 * [6:4]       reserved
 * [3:2]       reg_pclknx2pclk_ratio
 * [1:0]       reg_idck2pclk_ratio
 */
#define CLKRATIO_IVCTX                0x0235

#define CLKRATIO_IVCTX_IDCK2PCLK_RATIO(x)      ((x) << 0)
#define CLKRATIO_IVCTX_PCLKNX2PCLK_RATIO(x)    ((x) << 2)
#define CLKRATIO_IVCTX_CLKRATIO_SW_EN          BIT(7)

/*
 * [  7]       reg_dc_pkt_en
 * [  6]       reg_null_pkt_en
 * [  5]       reg_null_pkt_en_vs_hi
 * [  4]       reg_in_dualpp_en
 * [  3]       reg_dualpp_en
 * [  2]       reg_force_idle
 * [1:0]       reg_pack_mode
 */
#define P2T_CTRL_IVCTX                0x0236

#define REG_PACK_MODE_MASK            GENMASK(1, 0)
#define P2T_CTRL_IVCTX_DC_PKT_EN      BIT(7)
#define P2T_CTRL_IVCTX_NULL_PKT_EN    BIT(6)

/*
 * [7:3]       reg_ctrl_en
 * [  2]       reg_vrr_en
 * [1:0]       reg_rekey_cnt_ctrl
 */
#define HBLANK_REKEY_CONTROL_IVCTX    0x023C

#define HBLANK_REKEY_REG_CTRL_EN_MASK GENMASK(7, 3)
/* TODO: confirm */
#define HBLANK_REKEY_REG_CTRL_EN      BIT(3)

/* [  0]       reg_legacy_dev_support */
#define HDPLL_FIX0_IVCTX              0x023D

#define HDPLL_FIX0_LEGACY_DEV_SUP     BIT(0)

#define HDPLL_FIX1_IVCTX              0x023E
#define POL_DETECT_IVCTX              0x023F
#define HDPLL_FIX2_IVCTX              0x0240
#define HDPLL_FIX3_IVCTX              0x0241

/*
 * [  7]       reserved
 * [  6]       reg_intr2_stat6
 * [  5]       reg_intr2_stat5
 * [4:3]       reserved
 * [  2]       reg_intr2_stat2
 * [  1]       reg_intr2_stat1
 * [  0]       reg_intr2_stat0
 */
#define INTR2_SW_TPI_IVCTX             0x0265

#define BIT_INTR2_SW_HASH_DONE         BIT(6)
#define BIT_INTR2_SW_TCLK_STABLE       BIT(1)

/*
 * [7:3]       reserved
 * [  2]       hcnt config mux (1=hcnt reg config value)
 * [  1]       reg_dis_null (1 = null packet replace, 0 = normal path)
 * [  0]       reg_tx_en_by_scdt
 */
#define TMDS_CTRL4_IVCTX               0x0278

#define TMDS_CTRL4_IVCTX_DIS_NULL      BIT(1)

/*
 * [7:2]       reserved
 * [  1]       reg_hdmi_mode
 * [  0]       reg_tst_pllck
 */
#define TEST_TXCTRL_IVCTX              0x02CA

#define TEST_TXCTRL_IVCTX_HDMI_MODE_EN BIT(1)

/*
 * [  7]       reg_dualpp_mode
 * [6:5]       reserved
 * [  4]       reg_tx_cch_inv
 * [  3]       reserved
 * [  2]       reg_mhl3cts_rst
 * [1:0]       reserved
 */
#define SW_RST_IVCTX                   0x0319

/*
 * [7]       reg_tpi_update_flg
 * [6]       reg_tpi_reauth_ctl
 * [5]       reg_tpi_output_mode[1]
 * [4]       reg_gcp_rpt_dis
 * [3]       reg_tpi_av_mute
 * [2]       reg_ddc_gpu_request
 * [1]       reg_ddc_tpi_sw
 * [0]       reg_tpi_output_mode[0]
 */
#define TPI_SC_IVCTX                   0x061A

#define TPI_SC_IVCTX_OUTPUT_MODE       BIT(0)

/*
 * [  7]       rsvd
 * [6:5]       rsen_state
 * [  4]       rx sense
 * [  3]       rsvd
 * [2:1]       hpd_state
 * [  0]       hpd
 */
#define TPI_HPD_RSEN_SW_TPI_IVCTX     0x063B

#define TPI_HPD_RSEN_SW_TPI_IVCTX_HPD_STATE         GENMASK(2, 1)

/*
 * InfoFrame Packet Buffer Selection.
 *   Buffer 0 (31 bytes) i.e. AVI
 *   Buffer 1 (31 bytes) i.e. GAMUT
 *   Buffer 2 (31 bytes) i.e. Audio
 *   Buffer 3 (31 bytes) i.e. SPD
 *   Buffer 4 (31 bytes) i.e. MPEG
 *   Buffer 5 (31 bytes) i.e. VSIF
 *   Buffer 6 (31 bytes) i.e. GEN1
 *   Buffer 7 (31 bytes) i.e. GEN2
 *   Buffer 8 (31 bytes) i.e. GEN3
 *   Buffer 9 (31 bytes) i.e. GEN4
 *   Buffer 10 (31 bytes) i.e. GEN5
 *   Buffer 11 (31 bytes) i.e. VSIF1 for compression/decompression
 *   Buffer 12 (31 bytes) i.e. VSIF2 for compression/decompression
 *   Buffer 13 (31 bytes) i.e. VSIF3 for compression/decompression
 *   Buffer 14 (31 bytes) i.e. VSIF4 for compression/decompression
 *   Buffer 15 (31 bytes) i.e. VSIF5 for Vx1 CTL16 data
 *   Buffer 16 (31 bytes) i.e. EMP packet for VT
 * Buffers are in priority order of how they will be sent 0; then 1; etc.
 */
#define TPI_INFO_FSEL_IVCTX   0x06BF

#define TPI_INFO_B0_IVCTX     0x06C0
#define TPI_INFO_B1_IVCTX     0x06C1
#define TPI_INFO_B2_IVCTX     0x06C2
#define TPI_INFO_B3_IVCTX     0x06C3
#define TPI_INFO_B4_IVCTX     0x06C4
#define TPI_INFO_B5_IVCTX     0x06C5
#define TPI_INFO_B6_IVCTX     0x06C6
#define TPI_INFO_B7_IVCTX     0x06C7
#define TPI_INFO_B8_IVCTX     0x06C8
#define TPI_INFO_B9_IVCTX     0x06C9
#define TPI_INFO_B10_IVCTX    0x06CA
#define TPI_INFO_B11_IVCTX    0x06CB
#define TPI_INFO_B12_IVCTX    0x06CC
#define TPI_INFO_B13_IVCTX    0x06CD
#define TPI_INFO_B14_IVCTX    0x06CE
#define TPI_INFO_B15_IVCTX    0x06CF
#define TPI_INFO_B16_IVCTX    0x06D0
#define TPI_INFO_B17_IVCTX    0x06D1
#define TPI_INFO_B18_IVCTX    0x06D2
#define TPI_INFO_B19_IVCTX    0x06D3
#define TPI_INFO_B20_IVCTX    0x06D4
#define TPI_INFO_B21_IVCTX    0x06D5
#define TPI_INFO_B22_IVCTX    0x06D6
#define TPI_INFO_B23_IVCTX    0x06D7
#define TPI_INFO_B24_IVCTX    0x06D8
#define TPI_INFO_B25_IVCTX    0x06D9
#define TPI_INFO_B26_IVCTX    0x06DA
#define TPI_INFO_B27_IVCTX    0x06DB
#define TPI_INFO_B28_IVCTX    0x06DC
#define TPI_INFO_B29_IVCTX    0x06DD
#define TPI_INFO_B30_IVCTX    0x06DE
#define TPI_INFO_EN_IVCTX     0x06DF
#define VSIF_COMP_CNTL_IVCTX  0x06E0

#define TPI_INFO_EN_IVCTX_EN  0x00E0

/*
 * [7:4]       reg_limitmute_cnt
 * [  2]       reg_cp_cnt_2p1_cntl
 * [  1]       reg_limitmute_en
 * [  0]       reg_gcp_merge_en
 */
#define GCP_CNTL_IVCTX                0x06E1

#define GCP_CNTL_GCP_MERGE_EN         BIT(0)

#define GCP_GEN_CNT_IVCTX             0x06E2

/*
 * [3]       reg_cp_av_mute_clear
 * [2]       reg_cp_av_mute_set
 * [1]       reg_cp_rpt_dis
 * [0]       reg_gcp_hw_ctl_en
 */
#define GCP_AUTO_GEN_IVCTX            0x06E3

#define GCP_AUTO_GEN_CP_AV_MUTE_CLEAR BIT(3)
#define GCP_AUTO_GEN_CP_AV_MUTE_SET   BIT(2)
#define GCP_AUTO_GEN_CP_RPT_DIS       BIT(1)
#define GCP_AUTO_GEN_GCP_HW_CTL_EN    BIT(0)

/*
 * [  7]       reserved
 * [6:5]       dc_phase_st
 * [4:2]       dc_pack_mode_st
 * [  1]       clear_avmute_st
 * [  0]       set_avmute_st
 */
#define GCP_CUR_STAT_IVCTX            0x06E5

#define GCP_CUR_STAT_DC_PHASE_ST      GENMASK(6, 5)
#define GCP_CUR_STAT_422_STABLE       0x0
#define GCP_CUR_STAT_12BIT_STABLE     0x2
#define GCP_CUR_STAT_10BIT_STABLE     0x0

/*
 * [7:2]       reg_vtem_ctrl
 * [  1]       reg_vtem_end
 * [  0]       reg_vtem_new
 */
#define VTEM_CTRL_IVCTX               0x06ED

#define VTEM_CTRL_IVCTX_CTRL_MASK  GENMASK(7, 2)
#define VTEM_CTRL_IVCTX_END        BIT(1)
#define VTEM_CTRL_IVCTX_NEW        BIT(0)

/*
 * Dedicated GEN5 packet control, used to send a single EMP packet
 * such as SBTM EMP. Similar to the VTEM_CTRL_IVCTX register.
 */
#define GEN5_CTRL_IVCTX               0x06F7

#define GEN5_CTRL_IVCTX_CTRL_MASK     GENMASK(7, 2)
#define GEN5_CTRL_IVCTX_END           BIT(1)
#define GEN5_CTRL_IVCTX_NEW           BIT(0)

/* [7]       reg_hw_ddc_master */
#define TPI_DDC_MASTER_EN_IVCTX       0x06F8

#define TPI_DDC_MASTER_EN_HW_EN       BIT(7)

/*
 * [7]       reg_hdcp2x_oclk2mrst
 * [6]       reg_hdcp2x_orst
 * [5]       reg_hdcp2x_sw_rst
 * [4]       reg_hdcp2x_au_crst
 * [3]       reg_hdcp2x_srst
 * [2]       reg_hdcp2x_erst
 * [1]       reg_hdcp2x_prst
 * [0]       reg_hdcp2x_crst
 */
#define HDCP2X_TX_SRST_IVCTX          0x08B5

/*
 * [  7]       reg_hdcp2x_encrypt_en
 * [  6]       reg_hdcp2x_polint_sel
 * [  5]       reg_hdcp2x_polint_ovr
 * [4:1]       reserved
 * [  0]       reg_hdcp2x_en
 */
#define HDCP2X_CTL_0_IVCTX            0x08BD

#define HDCP2X_CTL_0_ENCRYPT_EN       BIT(7)
#define HDCP2X_CTL_0_POLINT_SEL       BIT(6)
#define HDCP2X_CTL_0_POLINT_OVR       BIT(5)
#define HDCP2X_CTL_0_EN               BIT(0)

/*
 * [7:3]       reserved
 * [  2]       reg_hdcp2x_hpd_sw
 * [  1]       reg_hdcp2x_hpd_ovr
 * [  0]       reg_hdcp2x_reauth_sw
 */
#define HDCP2X_CTL_1_IVCTX            0x08BE

#define HDCP2X_CTL_1_HPD_SW           BIT(2)
#define HDCP2X_CTL_1_HPD_OVR          BIT(1)
#define HDCP2X_CTL_1_REAUTH_SW        BIT(0)

/*
 * [7:6]       reserved
 * [  5]       reg_hdmi2_on
 * [  4]       reg_hdmi2_byp
 * [  3]       reg_hdmimd_val
 * [  2]       reg_hdmimd_ovr
 * [  1]       reg_scr_md
 * [  0]       reg_scr_on
 */
#define SCRCTL_IVCTX                  0x0900

#define HSCRCTL_IVCTX_HDMI2_ON        BIT(5)
#define HSCRCTL_IVCTX_SCRAMBLER_ON    BIT(0)

/*
 * [6]       reg_scdc_hdcp_det_en
 * [5]       reg_ddc_stall_req
 * [4]       reg_scdc_auto_poll_sel
 * [3]       reg_scdc_auto_reply_stop
 * [2]       reg_scdc_auto_poll
 * [1]       reg_scdc_auto_reply
 * [0]       reg_scdc_access
 */
#define SCDC_CTL_IVCTX                0x0920

#define SCDC_CTL_REG_DDC_STALL_REQ                   BIT(5)
#define TX_VIDEO_DTV_OPTION_L_COLOR_FORMAT_RGB444    0x0
#define TX_VIDEO_DTV_OPTION_L_COLOR_FORMAT_YCBCR444  0x1
#define TX_VIDEO_DTV_OPTION_L_COLOR_FORMAT_YCBCR422  0x3
#define TX_VIDEO_DTV_OPTION_L_OUTPUT_COLOR_FORMAT    GENMASK(7, 6)
#define TX_VIDEO_DTV_OPTION_L_INPUT_COLOR_FORMAT     GENMASK(5, 4)
#define TX_VIDEO_DTV_OPTION_L_COLOR_DEPTH_24_BIT     0x0
#define TX_VIDEO_DTV_OPTION_L_COLOR_DEPTH_30_BIT     0x1
#define TX_VIDEO_DTV_OPTION_L_COLOR_DEPTH_36_BIT     0x2
#define TX_VIDEO_DTV_OPTION_L_COLOR_DEPTH_48_BIT     0x3
#define TX_VIDEO_DTV_OPTION_L_OUTPUT_COLOR_DEPTH     GENMASK(3, 2)
#define TX_VIDEO_DTV_OPTION_L_INPUT_COLOR_DEPTH      GENMASK(1, 0)
#define TX_VIDEO_DTV_OPTION_H_COLOR_RANGE_16_235     0x0
#define TX_VIDEO_DTV_OPTION_H_COLOR_RANGE_16_240     0x1
#define TX_VIDEO_DTV_OPTION_H_COLOR_RANGE_1_254      0x2
#define TX_VIDEO_DTV_OPTION_H_COLOR_RANGE_0_255      0x3
#define TX_VIDEO_DTV_OPTION_H_OUTPUT_COLOR_RANGE     GENMASK(3, 2)
#define TX_VIDEO_DTV_OPTION_H_INPUT_COLOR_RANGE      GENMASK(1, 0)

/*
 * [   1] reg_acr_en: enable ACR (CTS auto generation), the vendor audio
 *        flow programs 0x02
 */
#define ACR_CTRL_IVCTX                   0x0A01

#define ACR_CTRL_IVCTX_ACR_EN            BIT(1)

/*
 * [1:0] reg_freq: MCLK multiplier
 *   00: mclk = 128 * Fs
 *   01: mclk = 256 * Fs
 *   10: mclk = 384 * Fs
 *   11: mclk = 512 * Fs
 */
#define FREQ_SVAL_IVCTX                  0x0A02

#define FREQ_SVAL_IVCTX_MCLK_128FS       0x0

/* [23:0] reg_aud_n: audio N value, programmed as 3 bytes, little endian */
#define N_SVAL1_IVCTX                    0x0A03
#define N_SVAL2_IVCTX                    0x0A04
#define N_SVAL3_IVCTX                    0x0A05

/*
 * [   4] reg_acr_cts_clk_div: select the clock divider used for CTS
 *        generation, 1 = FRL rate, 0 = TMDS clock
 */
#define ACR_CTS_CLK_DIV_IVCTX            0x0A0E

#define ACR_CTS_CLK_DIV_IVCTX_FRL_SEL    BIT(4)

/*
 * [   5] reg_spdif_mode2: cleared by the vendor audio setup flow
 */
#define SPDIF_SSMPL2_IVCTX               0x0A19

#define SPDIF_SSMPL2_IVCTX_SPDIF_MODE2   BIT(5)

/*
 * [   6] reg_i2s2dsd_en
 * [5:0] reg_aud_err_thresh
 */
#define SPDIF_ERTH_IVCTX                 0x0A1B

#define SPDIF_ERTH_IVCTX_I2S2DSD_EN      BIT(6)
#define SPDIF_ERTH_IVCTX_ERR_THRESH_MASK GENMASK(5, 0)

/*
 * [7:6] slot 3 I2S input select ... [1:0] slot 0 I2S input select
 *   0 = SD0; 1 = SD1; 2 = SD2; 3 = SD3
 */
#define I2S_IN_MAP_IVCTX                 0x0A1C

#define I2S_IN_MAP_IVCTX_SLOT3_MASK      GENMASK(7, 6)
#define I2S_IN_MAP_IVCTX_SLOT2_MASK      GENMASK(5, 4)
#define I2S_IN_MAP_IVCTX_SLOT1_MASK      GENMASK(3, 2)
#define I2S_IN_MAP_IVCTX_SLOT0_MASK      GENMASK(1, 0)
#define I2S_IN_MAP_IVCTX_SEL_SD0         0x0
#define I2S_IN_MAP_IVCTX_SEL_SD1         0x1
#define I2S_IN_MAP_IVCTX_SEL_SD2         0x2
#define I2S_IN_MAP_IVCTX_SEL_SD3         0x3
#define I2S_IN_MAP_IVCTX_I2S_MAP_DEFAULT		\
	(FIELD_PREP(I2S_IN_MAP_IVCTX_SLOT3_MASK,	\
		    I2S_IN_MAP_IVCTX_SEL_SD3) |	\
	 FIELD_PREP(I2S_IN_MAP_IVCTX_SLOT2_MASK,	\
		    I2S_IN_MAP_IVCTX_SEL_SD2) |	\
	 FIELD_PREP(I2S_IN_MAP_IVCTX_SLOT1_MASK,	\
		    I2S_IN_MAP_IVCTX_SEL_SD1) |	\
	 FIELD_PREP(I2S_IN_MAP_IVCTX_SLOT0_MASK,	\
		    I2S_IN_MAP_IVCTX_SEL_SD0))

/*
 * [   5] reg_i2s_in_en: the vendor audio flow programs 0x20 (bit 5)
 */
#define I2S_IN_CTRL_IVCTX                0x0A1D

#define I2S_IN_CTRL_IVCTX_I2S_IN_EN      BIT(5)

/* [7:0] reg_i2s_chst: IEC60958 channel status, byte n */
#define I2S_CHST0_IVCTX                  0x0A1E
#define I2S_CHST1_IVCTX                  0x0A1F
#define I2S_CHST2_IVCTX                  0x0A20
#define I2S_CHST3_IVCTX                  0x0A21
#define I2S_CHST4_IVCTX                  0x0A22

#define ASRC_IVCTX                       0x0A25

/*
 * [7:0] reg_i2s_in_size: the vendor audio flow programs a fixed 0x0b
 */
#define I2S_IN_SIZE_IVCTX                0x0A26

#define I2S_IN_SIZE_IVCTX_I2S_IN_SIZE    0x0B

/*
 * [   0] reg_aip_soft_rst: audio input path software reset
 *   1 = Reset; 0 = Normal operation
 */
#define AIP_RST_IVCTX                    0x0A2C

#define AIP_RST_IVCTX_AIP_SOFT_RST       BIT(0)

#define AIP_HDMI2MHL_IVCTX               0x0A2D

/*
 * [   7] reg_aud_mute_en
 * [   1] reg_aud_layout: audio packet layout, see HDMI 1.4 spec table 5-28
 */
#define AUDP_TXCTRL_IVCTX                0x0A2F

#define AUDP_TXCTRL_IVCTX_AUD_MUTE_EN    BIT(7)
#define AUDP_TXCTRL_IVCTX_LAYOUT         BIT(1)

/*
 * [7:0] reg_pkt_filter_0: the vendor audio flow programs 0x02 as part
 * of the audio packet filter configuration
 */
#define PKT_FILTER_0_IVCTX               0x0245

#define PKT_FILTER_0_IVCTX_AUD_VAL       0x02

/*
 * [7:6] reg_tpi_spdif_sample_size:
 *   0 = Refer to stream header
 *   1 = 16-bit
 *   2 = 20-bit
 *   3 = 24-bit
 * [   4] reg_tpi_aud_mute
 */
#define TPI_AUD_CONFIG_IVCTX             0x0A62

#define TPI_AUD_CONFIG_IVCTX_SPDIF_SAMPLE_SIZE_MASK      GENMASK(7, 6)
#define TPI_AUD_CONFIG_IVCTX_SPDIF_SAMPLE_SIZE_16BIT     0x1
#define TPI_AUD_CONFIG_IVCTX_SPDIF_SAMPLE_SIZE_20BIT     0x2
#define TPI_AUD_CONFIG_IVCTX_SPDIF_SAMPLE_SIZE_24BIT     0x3
#define TPI_AUD_CONFIG_IVCTX_AUD_MUTE    BIT(4)

/*
 * [7:4] I2S_EN SD0~SD3
 * [   3] DSD_EN
 * [   2] HBRA_EN
 * [   1] SPDIF_EN, enable after the path is configured, otherwise
 *        initial junk data will be sent
 * [   0] PKT_EN
 */
#define AUD_MODE_IVCTX                   0x0A14

#define AUD_MODE_IVCTX_I2S_EN_SD0        BIT(4)
#define AUD_MODE_IVCTX_I2S_EN_SD1        BIT(5)
#define AUD_MODE_IVCTX_I2S_EN_SD2        BIT(6)
#define AUD_MODE_IVCTX_I2S_EN_SD3        BIT(7)
#define AUD_MODE_IVCTX_I2S_EN_MASK       GENMASK(7, 4)
#define AUD_MODE_IVCTX_DSD_EN            BIT(3)
#define AUD_MODE_IVCTX_HBRA_EN           BIT(2)
#define AUD_MODE_IVCTX_SPDIF_EN          BIT(1)
#define AUD_MODE_IVCTX_PKT_EN            BIT(0)

/*
 * [   1] AUD_IN_EN
 * [   0] AUD_PKT_EN: the vendor audio flow programs 0x03
 */
#define AUD_EN_IVCTX                     0x0A13
#define AUD_EN_IVCTX_AUD_IN_EN           BIT(1)
#define AUD_EN_IVCTX_AUD_PKT_EN          BIT(0)

/* Number of IEC60958 channel status bytes programmed in the AIP */
#define I2S_CHST_NUM                            5

/*
 * [7:0] reg_sync_adjust: the vendor audio flow programs 0x01
 */
#define VP_INPUT_SYNC_ADJUST_CONFIG_IVCTX                 0x0B1C

#define VP_INPUT_SYNC_ADJUST_CONFIG_IVCTX_SYNC_ADJUST_VAL 0x01

/*
 * [11:9] select_cr: 0=y; 1=cb; 2=Cr; 3={cr[11:4],cb[7:4]};
 *					  4={cr[3:0],y[3:0],cb[3:0]};
 *					  5={y[3:0],cr[3:0],cb[3:0]};
 *					  6={cb[3:0],y[3:0],cr[3:0]};
 *					  7={y[3:0],cb[3:0],cr[3:0]}.
 * [ 8:6] select_cb: 0=y; 1=cb; 2=Cr; 3={cr[11:4],cb[7:4]};
 *					  4={cr[3:0],y[3:0],cb[3:0]};
 *					  5={y[3:0],cr[3:0],cb[3:0]};
 *					  6={cb[3:0],y[3:0],cr[3:0]};
 *					  7={y[3:0],cb[3:0],cr[3:0]}.
 * [ 5:3] select_y : 0=y; 1=cb; 2=Cr; 3={y[11:4],cb[7:4]};
 *					  4={cb[3:0],cr[3:0],y[3:0]};
 *					  5={cr[3:0],cb[3:0],y[3:0]};
 *					  6={y[3:0],cb[3:0],cr[3:0]};
 *					  7={y[3:0],cr[3:0],cb[3:0]}.
 * [   2] reverse_cr
 * [   1] reverse_cb
 * [   0] reverse_y
 */
#define VP_OUTPUT_MAPPING_IVCTX       0x0B44

#define VP_OUTPUT_MAPPING_IVCTX_SELECT_CR_MASK    GENMASK(11, 9)
#define VP_OUTPUT_MAPPING_IVCTX_SELECT_CB_MASK    GENMASK(8, 6)
#define VP_OUTPUT_MAPPING_IVCTX_SELECT_Y_MASK     GENMASK(5, 3)
#define VP_OUTPUT_MAPPING_IVCTX_REVERSE_CR        BIT(2)
#define VP_OUTPUT_MAPPING_IVCTX_REVERSE_CB        BIT(1)
#define VP_OUTPUT_MAPPING_IVCTX_REVERSE_Y         BIT(0)
#define VP_OUTPUT_MAPPING_SEL_Y                   0
#define VP_OUTPUT_MAPPING_SEL_CB                  1
#define VP_OUTPUT_MAPPING_SEL_CR                  2
#define VP_OUTPUT_MAPPING_SEL_CR_HI_CB_HI         3
#define VP_OUTPUT_MAPPING_SEL_CR_LO_Y_LO_CB_LO    4
#define VP_OUTPUT_MAPPING_SEL_Y_LO_CR_LO_CB_LO    5
#define VP_OUTPUT_MAPPING_SEL_CB_LO_Y_LO_CR_LO    6
#define VP_OUTPUT_MAPPING_SEL_Y_LO_CB_LO_CR_LO    7

/*
 * [5:4]       disable_lsbs_cr
 * [3:2]       disable_lsbs_cb
 * [1:0]       disable_lsbs_y
 */
#define VP_OUTPUT_MASK_IVCTX          0x0B46

#define VP_OUTPUT_MASK_IVCTX_DISABLE_LSBS_CR_MASK GENMASK(5, 4)
#define VP_OUTPUT_MASK_IVCTX_DISABLE_LSBS_CB_MASK GENMASK(3, 2)
#define VP_OUTPUT_MASK_IVCTX_DISABLE_LSBS_Y_MASK  GENMASK(1, 0)
#define VP_OUTPUT_MASK_LSBS_12BIT                 0
#define VP_OUTPUT_MASK_LSBS_10BIT                 1
#define VP_OUTPUT_MASK_LSBS_8BIT                  2
#define VP_OUTPUT_MASK_LSBS_6BIT                  3

#endif /* __MESON_IVCS_HDMI_H */
