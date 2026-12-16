/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2018 MediaTek Inc.
 */

#ifndef __MTK_AIE_H__
#define __MTK_AIE_H__

#include <linux/completion.h>
#include <linux/io.h>
#include <linux/platform_device.h>
#include <linux/types.h>
#include <linux/videodev2.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/videobuf2-v4l2.h>

/* AIE 3.X specific features */

/* AIE 3.X DVFS and clock management */
#define MTK_AIE_OPP_SET 1
#define MTK_AIE_CLK_LEVEL_CNT 4

#define FD_VERSION 1946050
#define ATTR_VERSION 1929401

/* The resizer step is a 15-bit fraction, so the ratio is shifted by this. */
#define SRZ_STEP_FRAC_BITS 15

#define Y2R_SRC_DST_FORMAT 0
#define Y2R_IN_W_H 1
#define Y2R_OUT_W_H 2
#define Y2R_RA0_RA1_EN 3
#define Y2R_IN_X_Y_SIZE0 4
#define Y2R_IN_STRIDE0_BUS_SIZE0 5
#define Y2R_IN_X_Y_SIZE1 6
#define Y2R_IN_STRIDE1_BUS_SIZE1 7
#define Y2R_OUT_X_Y_SIZE0 8
#define Y2R_OUT_STRIDE0_BUS_SIZE0 9
#define Y2R_OUT_X_Y_SIZE1 10
#define Y2R_OUT_STRIDE1_BUS_SIZE1 11
#define Y2R_OUT_X_Y_SIZE2 12
#define Y2R_OUT_STRIDE2_BUS_SIZE2 13
#define Y2R_IN_0 14
#define Y2R_IN_1 15
#define Y2R_OUT_0 16
#define Y2R_OUT_1 17
#define Y2R_OUT_2 18
#define Y2R_RS_SEL_SRZ_EN 19
#define Y2R_X_Y_MAG 20
#define Y2R_SRZ_HORI_STEP 22
#define Y2R_SRZ_VERT_STEP 23
#define Y2R_PADDING_EN_UP_DOWN 26
#define Y2R_PADDING_RIGHT_LEFT 27
#define Y2R_CO2_FMT_MODE_EN 28 /* AIE3.0 new */
#define Y2R_CO2_CROP_X 29 /* AIE3.0 new */
#define Y2R_CO2_CROP_Y 30 /* AIE3.0 new */
#define Y2R_CON_IN_BA_MSB 31
#define Y2R_CON_OUT_BA_MSB 32

#define RS_IN_0 22
#define RS_IN_1 23
#define RS_IN_2 24
#define RS_OUT_0 25
#define RS_OUT_1 26
#define RS_OUT_2 27
#define RS_X_Y_MAG 1
#define RS_SRZ_HORI_STEP 3
#define RS_SRZ_VERT_STEP 4
#define RS_INPUT_W_H 7
#define RS_OUTPUT_W_H 8
#define RS_IN_X_Y_SIZE0 10
#define RS_IN_STRIDE0 11
#define RS_IN_X_Y_SIZE1 12
#define RS_IN_STRIDE1 13
#define RS_IN_X_Y_SIZE2 14
#define RS_IN_STRIDE2 15
#define RS_OUT_X_Y_SIZE0 16
#define RS_OUT_STRIDE0 17
#define RS_OUT_X_Y_SIZE1 18
#define RS_OUT_STRIDE1 19
#define RS_OUT_X_Y_SIZE2 20
#define RS_OUT_STRIDE2 21
/* AIE 3.X RS configuration for MSB addresses */
#define RS_CON_IN_BA_MSB 28
#define RS_CON_OUT_BA_MSB 29

#define FD_INPUT_ROTATE 1
#define FD_CONV_WIDTH_MOD6 2
#define FD_CONV_IMG_W_H 4

#define FD_IN_IMG_W_H 5
#define FD_OUT_IMG_W_H 6

#define FD_IN_X_Y_SIZE0 9
#define FD_IN_X_Y_SIZE1 11
#define FD_IN_X_Y_SIZE2 13
#define FD_IN_X_Y_SIZE3 15

#define FD_IN_STRIDE0_BUS_SIZE0 10
#define FD_IN_STRIDE1_BUS_SIZE1 12
#define FD_IN_STRIDE2_BUS_SIZE2 14
#define FD_IN_STRIDE3_BUS_SIZE3 16

#define FD_OUT_X_Y_SIZE0 17
#define FD_OUT_X_Y_SIZE1 19
#define FD_OUT_X_Y_SIZE2 21
#define FD_OUT_X_Y_SIZE3 23

#define FD_OUT_STRIDE0_BUS_SIZE0 18
#define FD_OUT_STRIDE1_BUS_SIZE1 20
#define FD_OUT_STRIDE2_BUS_SIZE2 22
#define FD_OUT_STRIDE3_BUS_SIZE3 24

#define FD_IN_0 27
#define FD_IN_1 28
#define FD_IN_2 29
#define FD_IN_3 30

#define FD_OUT_0 31
#define FD_OUT_1 32
#define FD_OUT_2 33
#define FD_OUT_3 34

#define FD_KERNEL_0 35
#define FD_KERNEL_1 36

#define FD_RPN_SET 37
#define FD_IMAGE_COORD 38
#define FD_IMAGE_COORD_XY_OFST 39 /* AIE3.0 new */
#define FD_BIAS_ACCU 47 /* AIE3.0 new */
#define FD_SRZ_FDRZ_RS 48 /* AIE3.0 new */
#define FD_SRZ_HORI_STEP 49 /* AIE3.0 new */
#define FD_SRZ_VERT_STEP 50 /* AIE3.0 new */
#define FD_SRZ_HORI_SUB_INT_OFST 51 /* AIE3.0 new */
#define FD_SRZ_VERT_SUB_INT_OFST 52 /* AIE3.0 new */
/* AIE 3.X FD configuration for MSB addresses */
#define FD_CON_IN_BA_MSB 53
#define FD_CON_OUT_BA_MSB 54
#define FD_CON_KERNEL_BA_MSB 55

#define SRZ_BIT (BIT_MASK(16) | BIT_MASK(12) | BIT_MASK(8) | BIT_MASK(0))

#define FD_LOOP_NUM 87
#define RPN0_LOOP_NUM 86
#define RPN1_LOOP_NUM 57
#define RPN2_LOOP_NUM 28

#define PYM0_START_LOOP 58
#define PYM1_START_LOOP 29
#define PYM2_START_LOOP 0

#define ATTR_LOOP_NUM 26
#define AGE_OUT_RGS 17
#define GENDER_OUT_RGS 20
#define INDIAN_OUT_RGS 22
#define RACE_OUT_RGS 25

#define INPUT_WDMA_WRA_NUM 4
#define OUTPUT_WDMA_WRA_NUM 4
#define KERNEL_RDMA_RA_NUM 2

#define MAX_ENQUE_FRAME_NUM 10
#define PYM_NUM 3
#define COLOR_NUM 3

#define ATTR_MODE_PYRAMID_WIDTH 128
#define ATTR_OUT_SIZE 32

/* AIE 2.0 3.X register offset */
#define AIE_START_REG 0x000
#define AIE_ENABLE_REG 0x004
#define AIE_LOOP_REG 0x008
#define AIE_YUV2RGB_CON_BASE_ADR_REG 0x00c
#define AIE_RS_CON_BASE_ADR_REG 0x010
#define AIE_FD_CON_BASE_ADR_REG 0x014
#define AIE_INT_EN_REG 0x018
#define AIE_INT_REG 0x01c
#define AIE_RESULT_0_REG 0x08c
#define AIE_RESULT_1_REG 0x090
#define AIE_DMA_CTL_REG 0x094

/* AIE 3.0 register offset */
#define AIE_YUV2RGB_CON_BASE_ADR_MSB 0x14C
#define AIE_RS_CON_BASE_ADR_MSB 0x150
#define AIE_FD_CON_BASE_ADR_MSB 0x154

#define MTK_FD_OUTPUT_MIN_WIDTH 16U
#define MTK_FD_OUTPUT_MIN_HEIGHT 16U
/*
 * The image and pyramid size fields in the configuration tables are 11 bits
 * wide, so the driver cannot describe anything larger.
 */
#define MTK_FD_OUTPUT_MAX_WIDTH 2047U
#define MTK_FD_OUTPUT_MAX_HEIGHT 2047U

#define MTK_FD_HW_TIMEOUT_IN_MSEC 2000
#define MAX_FACE_NUM 1024
#define RLT_NUM 48
#define GENDER_OUT 32

#define RACE_RST_X_NUM 4
#define RACE_RST_Y_NUM 64
#define GENDER_RST_X_NUM 2
#define GENDER_RST_Y_NUM 64
#define MRACE_RST_NUM 4
#define MGENDER_RST_NUM 2
#define MAGE_RST_NUM 2
#define MINDIAN_RST_NUM 2

#define RESULT_SIZE (RLT_NUM * MAX_FACE_NUM)

#include <linux/mtk_aie_v4l2_controls.h>

struct aie_static_info_element {
	unsigned int fd_wdma_size[OUTPUT_WDMA_WRA_NUM];
	unsigned int out_xsize_plus_1;
	unsigned int out_height;
	unsigned int out_ysize_plus_1_stride2;
	unsigned int out_stride;
	unsigned int out_stride_stride2;
	unsigned int out_width;
	unsigned int img_width;
	unsigned int img_height;
	unsigned int stride2_out_width;
	unsigned int stride2_out_height;
	unsigned int out_xsize_plus_1_stride2;
	unsigned int input_xsize_plus_1;
};

enum aie_state { STATE_NA = 0x0, STATE_INIT = 0x1, STATE_OPEN = 0x2 };

/* AIE 3.1 operation modes, shared with user space */
enum aie_mode {
	FDMODE = V4L2_MTK_AIE_MODE_FD,
	ATTRIBUTEMODE = V4L2_MTK_AIE_MODE_ATTR,
};

enum aie_format {
	FMT_NA = 0,
	FMT_YUV_2P = 1,
	FMT_YVU_2P = 2,
	FMT_YUYV = 3,
	FMT_YVYU = 4,
	FMT_UYVY = 5,
	FMT_VYUY = 6,
	FMT_MONO = 7,
	/* AIE 3.X additional formats */
	FMT_YUV420_2P = 8,
	FMT_YUV420_1P = 9
};

/* One request, as seen by the driver: control values plus the image buffers. */
struct aie_enq_info {
	u32 sel_mode;
	u32 src_img_fmt;
	u32 src_img_width;
	u32 src_img_height;
	u32 src_img_stride;
	u32 pyramid_base_width;
	u32 pyramid_base_height;
	u32 number_of_pyramid;
	u32 rotate_degree;
	int en_roi;
	struct v4l2_mtk_aie_roi src_roi;
	int en_padding;
	struct v4l2_mtk_aie_padding src_padding;
	u32 freq_level;
	u32 src_img_addr;
	u32 src_img_addr_uv;
};

/*
 * Layout of the RS configuration table. Field positions are given as the bit
 * offset inside the 32-bit word. The two words past the described ones carry
 * the MSB of the base addresses and are kept unnamed.
 */
/*
 * Layout of the YUV2RGB configuration table. Field positions are given as
 * the bit offset inside the 32-bit word.
 */
/*
 * Layout of the FD configuration table, one block of 56 words per loop. Fields
 * the driver does not program are kept as unnamed members so the words stay
 * aligned.
 */
struct aie_fd_config {
	/* word 0 */
	u32 reserved_00;
	/* word 1 */
	u32:12;
	u32 input_rotate:2;
	u32:18;
	/* word 2 */
	u32:20;
	u32 conv_width_mod6:3;
	u32:9;
	/* word 3 */
	u32 reserved_03;
	/* word 4: aie_cmb_u16(conv_height, conv_width) */
	u32 conv_img_ht:16;
	u32 conv_img_wd:16;
	/* word 5: aie_cmb_u16(input_height, img_width) */
	u32 input_img_ht:16;
	u32 input_img_wd:16;
	/* word 6: aie_cmb_u16(out_height, out_width) */
	u32 output_img_ht:16;
	u32 output_img_wd:16;
	/* word 7 */
	u32 reserved_07;
	/* word 8: bus enables, one bit every four */
	u32 ra_0_en:1;
	u32:3;
	u32 ra_1_en:1;
	u32:3;
	u32 rb_0_en:1;
	u32:3;
	u32 rb_1_en:1;
	u32:3;
	u32 wra_0_en:1;
	u32:3;
	u32 wra_1_en:1;
	u32:3;
	u32 wrb_0_en:1;
	u32:3;
	u32 wrb_1_en:1;
	u32:3;
	/* words 9..16: four inputs, size and stride interleaved */
	struct {
		struct {
			u32 xsize:16;
			u32 ysize:16;
		} size;
		struct {
			u32 bus_size:4;
			u32:12;
			u32 stride:16;
		} stride;
	} in[4];
	/* words 17..24: four outputs, size and stride interleaved */
	struct {
		struct {
			u32 xsize:16;
			u32 ysize:16;
		} size;
		struct {
			u32 bus_size:4;
			u32:12;
			u32 stride:16;
		} stride;
	} out[4];
	/* words 25, 26 */
	u32 reserved_25[2];
	/* words 27..30: input frame buffers */
	u32 in_fm_base_adr[4];
	/* words 31..34: output frame buffers */
	u32 out_fm_base_adr[4];
	/* words 35, 36: kernel base addresses */
	u32 kernel_base_adr[2];
	/* word 37: rpn_anchor_thrd sits in the upper half */
	u32:16;
	u32 rpn_anchor_thrd:16;
	/* word 38: image_coord_scale occupies bits 4..18 */
	u32:4;
	u32 image_coord_scale:15;
	u32:13;
	/* word 39 */
	u32 image_coord_x_ofst:16;
	u32 image_coord_y_ofst:16;
	/* words 40..47 */
	u32 reserved_40[8];
	/* word 48: resizer control */
	u32 rs_sel:1;
	u32:3;
	u32 fdrz_scaling_coeff:3;
	u32:1;
	u32 srz_hori_en:1;
	u32:3;
	u32 srz_vert_en:1;
	u32:3;
	u32 srz_output_wait_en:1;
	u32:3;
	u32 srz_vert_first:1;
	u32:11;
	/* word 49 */
	u32 srz_hori_step;
	/* word 50 */
	u32 srz_vert_step;
	/* words 51, 52 */
	u32 srz_hori_sub_int_ofst;
	u32 srz_vert_sub_int_ofst;
	/* words 53..55: base address MSBs */
	u32 con_in_ba_msb;
	u32 con_out_ba_msb;
	u32 con_kernel_ba_msb;
};

struct aie_yuv2rgb_config {
	/* word 0: source/destination pixel format */
	u32 src_format:3;
	u32:3;
	u32 dst_format:3;
	u32:23;
	/* word 1: input image size */
	u32 input_img_ht:11;
	u32:5;
	u32 input_img_wd:11;
	u32:5;
	/* word 2: output image size */
	u32 output_img_ht:11;
	u32:5;
	u32 output_img_wd:11;
	u32:5;
	/* word 3: output bus enables */
	u32 ra_0_en:1;
	u32:3;
	u32 ra_1_en:1;
	u32:3;
	u32 rb_0_en:1;
	u32:3;
	u32 rb_1_en:1;
	u32:3;
	u32 wra_0_en:1;
	u32:3;
	u32 wra_1_en:1;
	u32:3;
	u32 wrb_0_en:1;
	u32:3;
	u32 wrb_1_en:1;
	u32:3;
	/* word 4: input 0 size */
	u32 in0_xsize:16;
	u32 in0_ysize:16;
	/* word 5: input 0 bus size and stride */
	u32 in0_bus_size:4;
	u32:12;
	u32 in0_stride:16;
	/* word 6: input 1 size */
	u32 in1_xsize:16;
	u32 in1_ysize:16;
	/* word 7: input 1 bus size and stride */
	u32 in1_bus_size:4;
	u32:12;
	u32 in1_stride:16;
	/* word 8: output 0 size */
	u32 out0_xsize:16;
	u32 out0_ysize:16;
	/* word 9: output 0 bus size and stride */
	u32 out0_bus_size:4;
	u32:12;
	u32 out0_stride:16;
	/* word 10: output 1 size */
	u32 out1_xsize:16;
	u32 out1_ysize:16;
	/* word 11: output 1 bus size and stride */
	u32 out1_bus_size:4;
	u32:12;
	u32 out1_stride:16;
	/* word 12: output 2 size */
	u32 out2_xsize:16;
	u32 out2_ysize:16;
	/* word 13: output 2 bus size and stride */
	u32 out2_bus_size:4;
	u32:12;
	u32 out2_stride:16;
	/* word 14..15: input frame buffer addresses */
	u32 in_fm_base_adr[2];
	/* word 16..18: output frame buffer addresses */
	u32 out_fm_base_adr[3];
	/* word 19: resizer control */
	u32 rs_sel:1;
	u32:3;
	u32 fdrz_scaling_coeff:3;
	u32:1;
	u32 srz_hori_en:1;
	u32:3;
	u32 srz_vert_en:1;
	u32:3;
	u32 srz_output_wait_en:1;
	u32:3;
	u32 srz_vert_first:1;
	u32:11;
	/* word 20: scaling ratio */
	u32 fdrz_x_mag:14;
	u32:2;
	u32 fdrz_y_mag:14;
	u32:2;
	/* word 21: scaling offset */
	u32 fdrz_xoffset:9;
	u32:7;
	u32 fdrz_yoffset:9;
	u32:7;
	/* word 22: horizontal step */
	u32 srz_hori_step:32;
	/* word 23: vertical step */
	u32 srz_vert_step:32;
	/* word 24: horizontal offset */
	u32 srz_hori_sub_ofst:15;
	u32:1;
	u32 srz_hori_int_ofst:16;
	/* word 25: vertical offset */
	u32 srz_vert_sub_ofst:15;
	u32:1;
	u32 srz_vert_int_ofst:16;
	/* word 26: padding enable, up and down */
	u32 padding_en:1;
	u32:3;
	u32 padding_up:9;
	u32:3;
	u32 padding_down:9;
	u32:7;
	/* word 27: padding left and right */
	u32 padding_right:9;
	u32:7;
	u32 padding_left:9;
	u32:7;
	/* word 28: colour conversion control */
	u32 c02_en:1;
	u32:3;
	u32 c02_interp_mode:5;
	u32:3;
	u32 c02_fmt:7;
	u32:1;
	u32 c02_tpipe_edge:12;
	/* word 29: colour conversion crop, horizontal */
	u32 c02_crop_xstart:16;
	u32 c02_crop_xend:16;
	/* word 30: colour conversion crop, vertical */
	u32 c02_crop_ystart:16;
	u32 c02_crop_yend:16;
	/* words 31..33 */
	u32 reserved[3];
};

struct aie_rs_config {
	/* word 0 */
	u32 srz_vert_first:1;
	u32 srz_output_wait_en:1;
	u32 srz_vert_en:1;
	u32 srz_hori_en:1;
	u32 fdrz_scaling_coeff:2;
	u32 rs_sel:1;
	u32:25;
	/* word 1 */
	u32 fdrz_x_mag:14;
	u32:2;
	u32 fdrz_y_mag:14;
	u32:2;
	/* word 2 */
	u32 fdrz_xoffset:9;
	u32:7;
	u32 fdrz_yoffset:9;
	u32:7;
	/* word 3 */
	u32 srz_hori_step;
	/* word 4 */
	u32 srz_vert_step;
	/*
	 * words 5 and 6: the resizer offsets keep the values the firmware
	 * loads; the driver leaves them untouched.
	 */
	/* word 5 */
	u32 srz_hori_sub_ofst:15;
	u32:1;
	u32 srz_hori_int_ofst:16;
	/* word 6 */
	u32 srz_vert_sub_ofst:15;
	u32:1;
	u32 srz_vert_int_ofst:16;
	/* word 7 */
	u32 input_img_ht:11;
	u32:5;
	u32 input_img_wd:11;
	u32:5;
	/* word 8 */
	u32 output_img_ht:11;
	u32:5;
	u32 output_img_wd:11;
	u32:5;
	/* word 9: output enable, one bit per bus */
	u32 ra_0_en:1;
	u32:3;
	u32 ra_1_en:1;
	u32:3;
	u32 rb_0_en:1;
	u32:3;
	u32 rb_1_en:1;
	u32:3;
	u32 wra_0_en:1;
	u32:3;
	u32 wra_1_en:1;
	u32:3;
	u32 wrb_0_en:1;
	u32:3;
	u32 wrb_1_en:1;
	u32:3;
	/* words 10..15: size and stride of the three inputs, interleaved */
	struct {
		struct {
			u32 xsize:16;
			u32 ysize:16;
		} size;
		struct {
			u32 bus_size:4;
			u32:12;
			u32 stride:16;
		} stride;
	} in[3];
	/* words 16..21: size and stride of the three outputs, interleaved */
	struct {
		struct {
			u32 xsize:16;
			u32 ysize:16;
		} size;
		struct {
			u32 bus_size:4;
			u32:12;
			u32 stride:16;
		} stride;
	} out[3];
	/* words 22..27: framebuffer base addresses */
	u32 in_fm_base_adr[3];
	u32 out_fm_base_adr[3];
	/* words 28, 29 */
	u32 reserved[2];
};

struct aie_reg_cfg {
	dma_addr_t rs_adr;
	dma_addr_t yuv2rgb_adr;
	dma_addr_t fd_adr;
	u32 fd_mode;
	u32 hw_result;
	u32 hw_result1;
};

struct aie_para {
	struct aie_fd_config *fd_fd_cfg_va;
	struct aie_rs_config *fd_rs_cfg_va;
	struct aie_yuv2rgb_config *fd_yuv2rgb_cfg_va;

	void *attr_fd_cfg_va[MAX_ENQUE_FRAME_NUM];
	struct aie_yuv2rgb_config *attr_yuv2rgb_cfg_va[MAX_ENQUE_FRAME_NUM];

	void *rs_pym_rst_va[PYM_NUM][COLOR_NUM];

	dma_addr_t fd_fd_cfg_pa;
	dma_addr_t fd_rs_cfg_pa;
	dma_addr_t fd_yuv2rgb_cfg_pa;

	dma_addr_t attr_fd_cfg_pa[MAX_ENQUE_FRAME_NUM];
	dma_addr_t attr_yuv2rgb_cfg_pa[MAX_ENQUE_FRAME_NUM];

	dma_addr_t rs_pym_rst_pa[PYM_NUM][COLOR_NUM];

	u32 sel_mode;
	u32 max_img_width;
	u32 max_img_height;
	u32 img_width;
	u32 img_height;
	u32 crop_width;
	u32 crop_height;
	u32 src_img_fmt;
	u32 rotate_degree;
	s16 rpn_anchor_thrd;
	u16 pyramid_width;
	u16 pyramid_height;
	u16 max_pyramid_width;
	u16 max_pyramid_height;
	u16 number_of_pyramid;
	u32 src_img_addr;
	u32 src_img_addr_uv;
};

struct aie_attr_para {
	u32 sel_mode;
	u32 img_width;
	u32 img_height;
	u32 crop_width;
	u32 crop_height;
	u32 src_img_fmt;
	u32 rotate_degree;
	u32 src_img_addr;
	u32 src_img_addr_uv;
};

struct aie_fd_dma_para {
	void *fd_out_hw_va[FD_LOOP_NUM][OUTPUT_WDMA_WRA_NUM];
	void *fd_kernel_va[FD_LOOP_NUM][KERNEL_RDMA_RA_NUM];
	void *attr_out_hw_va[ATTR_LOOP_NUM][OUTPUT_WDMA_WRA_NUM];
	void *attr_kernel_va[ATTR_LOOP_NUM][KERNEL_RDMA_RA_NUM];

	void *age_out_hw_va[MAX_ENQUE_FRAME_NUM];
	void *gender_out_hw_va[MAX_ENQUE_FRAME_NUM];
	void *is_indian_out_hw_va[MAX_ENQUE_FRAME_NUM];
	void *race_out_hw_va[MAX_ENQUE_FRAME_NUM];

	dma_addr_t fd_out_hw_pa[FD_LOOP_NUM][OUTPUT_WDMA_WRA_NUM];
	dma_addr_t fd_kernel_pa[FD_LOOP_NUM][KERNEL_RDMA_RA_NUM];
	dma_addr_t attr_out_hw_pa[ATTR_LOOP_NUM][OUTPUT_WDMA_WRA_NUM];
	dma_addr_t attr_kernel_pa[ATTR_LOOP_NUM][KERNEL_RDMA_RA_NUM];

	dma_addr_t age_out_hw_pa[MAX_ENQUE_FRAME_NUM];
	dma_addr_t gender_out_hw_pa[MAX_ENQUE_FRAME_NUM];
	dma_addr_t is_indian_out_hw_pa[MAX_ENQUE_FRAME_NUM];
	dma_addr_t race_out_hw_pa[MAX_ENQUE_FRAME_NUM];
};

struct imem_buf_info {
	void *va;
	dma_addr_t pa;
	unsigned int size;
};

struct aie_clocks {
	struct clk_bulk_data *clks;
	unsigned int clk_num;
};

struct mtk_aie_req_work {
	struct work_struct work;
	struct mtk_aie_dev *fd_dev;
};

#ifdef CONFIG_DEBUG_FS
struct aie_trace_info {
	/* Protects dump_buffer/dump_offset against a concurrent read. */
	struct mutex lock;
	char *dump_buffer;
	unsigned int dump_size;
	unsigned int dump_offset;
	char trigger_dump[3];
	char *srcdata_buf;
	unsigned int srcdata_size;
	char *dstdata_buf;
	unsigned int dstdata_size;
};
#endif

struct mtk_aie_variant {
	unsigned int hw_version;
	unsigned int y2r_cfg_size;
	unsigned int rs_cfg_size;
	unsigned int fd_cfg_size;
};

struct mtk_aie_dev {
	struct device *dev;
	struct mtk_aie_ctx *ctx;
	struct v4l2_m2m_dev *m2m_dev;
	struct aie_para *base_para;
	struct aie_attr_para *attr_para;
	struct aie_fd_dma_para *dma_para;

	struct aie_enq_info cfg;
	struct aie_enq_info *aie_cfg;
	struct v4l2_mtk_aie_result *result;
	struct workqueue_struct *frame_done_wq;
	void __iomem *fd_base;
	const struct mtk_aie_variant *variant;

	/* Input Buffer Pointer */
	struct imem_buf_info rs_cfg_data;
	struct imem_buf_info fd_cfg_data;
	struct imem_buf_info yuv2rgb_cfg_data;
	/* HW Output Buffer Pointer */
	struct imem_buf_info rs_output_hw;
	struct imem_buf_info fd_dma_hw;
	struct imem_buf_info fd_dma_result_hw;
	struct imem_buf_info fd_kernel_hw;
	struct imem_buf_info fd_attr_dma_hw;
	struct aie_static_info_element st_info[FD_LOOP_NUM];

	struct aie_reg_cfg reg_cfg;

	struct media_device mdev;
	struct video_device vfd;
	struct aie_clocks aie_clk;
	struct v4l2_device v4l2_dev;

	/* Serializes V4L2 ioctls and vb2 queue operations */
	struct mutex vfd_lock;
	/* Protects fd_state and the open/release of the single context */
	struct mutex dev_lock;
	/* Protects the per-request configuration and the result buffers */
	struct mutex fd_lock;

	int irq;
	struct completion fd_job_finished;
	struct delayed_work job_timeout_work;

	/* DRAM Buffer Size */
	unsigned int fd_rs_cfg_size;
	unsigned int fd_fd_cfg_size;
	unsigned int fd_yuv2rgb_cfg_size;
	unsigned int attr_fd_cfg_size;
	unsigned int attr_yuv2rgb_cfg_size;

	/* HW Output Buffer Size */
	unsigned int rs_pym_out_size[PYM_NUM];
	unsigned int fd_dma_max_size;
	unsigned int fd_dma_rst_max_size;
	unsigned int fd_fd_kernel_size;
	unsigned int fd_attr_kernel_size;
	unsigned int fd_attr_dma_max_size;
	unsigned int fd_attr_dma_rst_max_size;

	wait_queue_head_t flushing_waitq;
	atomic_t num_composing;
	struct mtk_aie_req_work req_work;
	unsigned int fd_state;
	unsigned int fd_mem_size;
	u32 fd_stream_count;

#ifdef CONFIG_DEBUG_FS
	struct aie_trace_info tr_info;
#endif
};

struct mtk_aie_ctx {
	struct mtk_aie_dev *fd_dev;
	struct device *dev;
	struct v4l2_fh fh;
	struct v4l2_ctrl_handler hdl;
	struct v4l2_pix_format_mplane src_fmt;
	struct v4l2_meta_format dst_fmt;
};

/**************************************************************************/
/*                   C L A S S    D E C L A R A T I O N                   */
/**************************************************************************/

void aie_reset(struct mtk_aie_dev *fd);
int aie_init(struct mtk_aie_dev *fd, struct v4l2_mtk_aie_init *user_init);
void aie_uninit(struct mtk_aie_dev *fd);
int aie_prepare(struct mtk_aie_dev *fd, struct aie_enq_info *aie_cfg);
void aie_execute(struct mtk_aie_dev *fd, struct aie_enq_info *aie_cfg);
void aie_irqhandle(struct mtk_aie_dev *fd);
void aie_get_fd_result(struct mtk_aie_dev *fd, struct aie_enq_info *aie_cfg,
		       struct v4l2_mtk_aie_result *res);
void aie_get_attr_result(struct mtk_aie_dev *fd,
			 struct v4l2_mtk_aie_result *res);
#endif /*__MTK_AIE_H__*/
