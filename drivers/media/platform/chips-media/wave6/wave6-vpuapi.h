/* SPDX-License-Identifier: (GPL-2.0 OR BSD-3-Clause) */
/*
 * Wave6 series multi-standard codec IP - wave6 helper interface
 *
 * Copyright (C) 2026 CHIPS&MEDIA INC
 */

#ifndef __WAVE6_VPUAPI_H__
#define __WAVE6_VPUAPI_H__

#include <linux/bitfield.h>
#include <linux/kfifo.h>
#include <media/v4l2-device.h>
#include <media/v4l2-mem2mem.h>
#include <media/v4l2-ctrls.h>

#include "wave6-vpuerror.h"
#include "wave6-vpuconfig.h"
#include "wave6-vdi.h"
#include "wave6-vpu.h"

struct vpu_attr;

enum vpu_instance_type {
	VPU_INST_TYPE_DEC,
	VPU_INST_TYPE_ENC
};

/**
 * enum vpu_instance_state - VPU instance states
 * @VPU_INST_STATE_NONE:	Instance is not created or has been destroyed
 * @VPU_INST_STATE_OPEN:	Instance is created
 * @VPU_INST_STATE_INIT_SEQ:	For decoder, sequence header is parsed
 *				For encoder, parameter configuration is complete
 * @VPU_INST_STATE_PIC_RUN:	Instance is decoding or encoding
 * @VPU_INST_STATE_SEEK:	Ready to seek a decoding resume point
 *				Valid only for decoder
 * @VPU_INST_STATE_ERROR:	A command failed, no more jobs are run
 */
enum vpu_instance_state {
	VPU_INST_STATE_NONE,
	VPU_INST_STATE_OPEN,
	VPU_INST_STATE_INIT_SEQ,
	VPU_INST_STATE_PIC_RUN,
	VPU_INST_STATE_SEEK,
	VPU_INST_STATE_ERROR
};

#define WAVE6_MAX_FBS 31

#define WAVE6_DEC_HEVC_MVCOL_BUF_SIZE(_w, _h) \
	((ALIGN((_w), 256) / 16) * (ALIGN((_h), 64) / 16) * 1 * 16)
#define WAVE6_DEC_AVC_MVCOL_BUF_SIZE(_w, _h) \
	((ALIGN((_w), 64) / 16) * (ALIGN((_h), 16) / 16) * 5 * 16)
#define WAVE6_FBC_LUMA_TABLE_SIZE(_w, _h) \
	(ALIGN((_w), 256) * ALIGN((_h), 64) / 32)
#define WAVE6_FBC_CHROMA_TABLE_SIZE(_w, _h) \
	(ALIGN(((_w) / 2), 256) * ALIGN((_h), 64) / 32)

enum codec_std {
	W_HEVC_DEC	= 0x00,
	W_HEVC_ENC	= 0x01,
	W_AVC_DEC	= 0x02,
	W_AVC_ENC	= 0x03,
	STD_UNKNOWN	= 0xFF
};

#define HEVC_PROFILE_MAIN 1
#define HEVC_PROFILE_MAIN10 2
#define HEVC_PROFILE_STILLPICTURE 3
#define HEVC_PROFILE_MAIN10_STILLPICTURE 2

#define H264_PROFILE_BP 1
#define H264_PROFILE_MP 2
#define H264_PROFILE_EXTENDED 3
#define H264_PROFILE_HP 4
#define H264_PROFILE_HIGH10 5

#define H264_VUI_SAR_IDC_EXTENDED 255

#define SEQ_CHANGE_ENABLE_PROFILE BIT(5)
#define SEQ_CHANGE_ENABLE_SIZE BIT(16)
#define SEQ_CHANGE_ENABLE_BIT_DEPTH BIT(18)
#define SEQ_CHANGE_ENABLE_DPB_COUNT BIT(19)

#define SEQ_CHANGE_ENABLE_ALL_HEVC (SEQ_CHANGE_ENABLE_PROFILE | \
		SEQ_CHANGE_ENABLE_SIZE | \
		SEQ_CHANGE_ENABLE_BIT_DEPTH | \
		SEQ_CHANGE_ENABLE_DPB_COUNT)

#define SEQ_CHANGE_ENABLE_ALL_AVC (SEQ_CHANGE_ENABLE_SIZE | \
		SEQ_CHANGE_ENABLE_BIT_DEPTH | \
		SEQ_CHANGE_ENABLE_DPB_COUNT)

#define DEC_NOTI_FLAG_NO_FB		BIT(1)
#define DEC_NOTI_FLAG_SEQ_CHANGE	BIT(0)

#define FW_VERSION_MAJOR_MASK	0xFF000000
#define FW_VERSION_MINOR_MASK	0x00FF0000
#define FW_VERSION_REL_MASK	0x0000FFFF
#define FW_VERSION_MAJOR(x)	FIELD_GET(FW_VERSION_MAJOR_MASK, (x))
#define FW_VERSION_MINOR(x)	FIELD_GET(FW_VERSION_MINOR_MASK, (x))
#define FW_VERSION_REL(x)	FIELD_GET(FW_VERSION_REL_MASK, (x))

enum chroma_format_idc {
	C_FMT_IDC_YUV400,
	C_FMT_IDC_YUV420,
	C_FMT_IDC_YUV422,
	C_FMT_IDC_YUV444,
	C_FMT_IDC_RGB
};

enum frame_buffer_format {
	FORMAT_ERR = -1,

	FORMAT_420 = 0,
	FORMAT_422,
	FORMAT_224,
	FORMAT_444,
	FORMAT_400,

	FORMAT_420_P10_16BIT_MSB = 5,
	FORMAT_420_P10_16BIT_LSB,
	FORMAT_420_P10_32BIT_MSB,
	FORMAT_420_P10_32BIT_LSB,

	FORMAT_422_P10_16BIT_MSB,
	FORMAT_422_P10_16BIT_LSB,
	FORMAT_422_P10_32BIT_MSB,
	FORMAT_422_P10_32BIT_LSB,

	FORMAT_444_P10_16BIT_MSB,
	FORMAT_444_P10_16BIT_LSB,
	FORMAT_444_P10_32BIT_MSB,
	FORMAT_444_P10_32BIT_LSB,

	FORMAT_400_P10_16BIT_MSB,
	FORMAT_400_P10_16BIT_LSB,
	FORMAT_400_P10_32BIT_MSB,
	FORMAT_400_P10_32BIT_LSB,

	FORMAT_YUYV,
	FORMAT_YUYV_P10_16BIT_MSB,
	FORMAT_YUYV_P10_16BIT_LSB,
	FORMAT_YUYV_P10_32BIT_MSB,
	FORMAT_YUYV_P10_32BIT_LSB,

	FORMAT_YVYU,
	FORMAT_YVYU_P10_16BIT_MSB,
	FORMAT_YVYU_P10_16BIT_LSB,
	FORMAT_YVYU_P10_32BIT_MSB,
	FORMAT_YVYU_P10_32BIT_LSB,

	FORMAT_UYVY,
	FORMAT_UYVY_P10_16BIT_MSB,
	FORMAT_UYVY_P10_16BIT_LSB,
	FORMAT_UYVY_P10_32BIT_MSB,
	FORMAT_UYVY_P10_32BIT_LSB,

	FORMAT_VYUY,
	FORMAT_VYUY_P10_16BIT_MSB,
	FORMAT_VYUY_P10_16BIT_LSB,
	FORMAT_VYUY_P10_32BIT_MSB,
	FORMAT_VYUY_P10_32BIT_LSB,

	FORMAT_RGB_32BIT_PACKED = 90,
	FORMAT_YUV444_32BIT_PACKED,
	FORMAT_RGB_P10_32BIT_PACKED,
	FORMAT_YUV444_P10_32BIT_PACKED,

	FORMAT_RGB_24BIT_PACKED = 95,
	FORMAT_YUV444_24BIT_PACKED,
	FORMAT_YUV444_24BIT,

	FORMAT_MAX,
};

enum pic_type {
	PIC_TYPE_I = 0,
	PIC_TYPE_P = 1,
	PIC_TYPE_B = 2,
	PIC_TYPE_IDR = 5,
	PIC_TYPE_MAX
};

enum display_mode {
	DISP_MODE_DISP_ORDER,
	DISP_MODE_DEC_ORDER,
};

enum sw_reset_mode {
	SW_RESET_SAFETY,
	SW_RESET_FORCE,
	SW_RESET_ON_BOOT
};

enum tiled_map_type {
	LINEAR_FRAME_MAP = 0,
	COMPRESSED_FRAME_MAP = 17,
};

enum aux_buffer_type {
	AUX_BUF_FBC_Y_TBL,
	AUX_BUF_FBC_C_TBL,
	AUX_BUF_MV_COL,
	AUX_BUF_SUB_SAMPLE,
	AUX_BUF_TYPE_MAX,
};

struct vpu_attr {
	u32 product_id;
	u32 product_code;
	u32 product_version;
	u32 fw_version;
	u32 fw_revision;
	u32 hw_version;
	u32 support_decoders;
	u32 support_encoders;
	bool support_avc10bit_dec;
	bool support_hevc10bit_dec;
	bool support_avc10bit_enc;
	bool support_hevc10bit_enc;
	bool support_dual_core;
};

struct frame_buffer {
	dma_addr_t buf_y;
	dma_addr_t buf_cb;
	dma_addr_t buf_cr;
	enum tiled_map_type map_type;
	unsigned int stride;
	unsigned int stride_c;
	unsigned int height;
	u32 luma_bit_depth: 4;
	u32 chroma_bit_depth: 4;
	enum chroma_format_idc c_fmt_idc;
};

struct vpu_rect {
	u32 left;
	u32 top;
	u32 right;
	u32 bottom;
};

struct instance_buffer {
	dma_addr_t temp_base;
	u32 temp_size;
};

struct color_param {
	u32 color_range;
	u32 matrix_coefficients;
	u32 transfer_characteristics;
	u32 color_primaries;
	bool color_description_present;
	bool video_signal_type_present;
};

struct sec_axi_info {
	bool use_dec_ip;
	bool use_dec_lf_row;
};

struct aux_buffer_size_info {
	int width;
	int height;
	enum aux_buffer_type type;
};

struct dec_scaler_info {
	bool enable;
	int width;
	int height;
};

struct dec_open_param {
	enum display_mode disp_mode;
	u32 ext_addr_vcpu: 8;
	u32 is_secure_inst: 1;
	u32 inst_priority: 5;
	struct instance_buffer inst_buffer;
};

struct dec_seq_info {
	u32 pic_width;
	u32 pic_height;
	u32 f_rate_numerator;
	u32 f_rate_denominator;
	struct vpu_rect pic_crop_rect;
	u32 min_frame_buffer_count: 5;
	u32 req_mv_buffer_count: 5;
	u32 frame_buf_delay;
	u32 profile;
	u32 level;
	u32 tier;
	bool is_ext_sar;
	u32 aspect_rate_info;
	u32 bitrate;
	enum chroma_format_idc c_fmt_idc;
	u32 luma_bit_depth;
	u32 chroma_bit_depth;
	u32 err_reason;
	int warn_info;
	dma_addr_t rd_ptr;
	dma_addr_t wr_ptr;
	unsigned int sequence_no;
	struct color_param color;
};

struct dec_param {
	u64 timestamp;
};

struct dec_output_info {
	int nal_type;
	int pic_type;
	int disp_pic_width;
	int disp_pic_height;
	int dec_pic_width;
	int dec_pic_height;
	int decoded_poc;
	int display_poc;
	dma_addr_t rd_ptr;
	dma_addr_t wr_ptr;
	dma_addr_t byte_pos_frame_start;
	dma_addr_t byte_pos_frame_end;
	dma_addr_t frame_decoded_addr;
	dma_addr_t frame_display_addr;
	int error_reason;
	int warn_info;
	unsigned int sequence_no;
	dma_addr_t release_disp_frame_addr[WAVE6_MAX_FBS];
	dma_addr_t disp_frame_addr[WAVE6_MAX_FBS];
	u64 timestamp;
	u32 notification_flags;
	u32 release_disp_frame_num: 5;
	u32 disp_frame_num: 5;
	u32 ctu_size: 2;
	bool frame_display;
	bool frame_decoded;
	bool stream_end;
	bool last_frame_in_au;
	bool decoding_success;
};

struct dec_info {
	struct dec_open_param open_param;
	struct dec_seq_info seq_info;
	dma_addr_t stream_wr_ptr;
	dma_addr_t stream_rd_ptr;
	bool stream_end;
	struct frame_buffer disp_buf[WAVE6_MAX_FBS];
	bool seq_info_obtained;
	struct sec_axi_info sec_axi;
	struct dec_output_info dec_out_info[WAVE6_MAX_FBS];
	int seq_change_mask;
	enum frame_buffer_format out_fmt;
};

/**
 * struct vpu_irq - VPU interrupt information
 * @status:	Value of the VPU interrupt status
 * @inst_idc:	Bitmask of instance IDs for this interrupt
 */
struct vpu_irq {
	u32 status;
	u32 inst_idc;
};

/**
 * struct vpu_core_device - VPU core driver structure
 * @dev:		Platform device pointer
 * @vpu:		Parent VPU driver structure
 * @v4l2_dev:		V4L2 device
 * @m2m_dev:		V4L2 mem2mem device
 * @instances:		List of VPU instances
 * @inst_lock:		Spinlock protecting instance list
 * @video_dev_dec:	Video device node for decoder
 * @dev_lock:		Mutex protecting video_device, src, dst vb2_queue
 * @hw_lock:		Mutex protecting register access
 * @attr:		Hardware attributes retrieved after boot
 * @reg_base:		Base address of MMIO registers
 * @temp_vbuf:		TEMP buffer
 * @clks:		Array of clock handles
 * @num_clks:		Number of entries in @clks
 * @irq_fifo:		kfifo storing interrupt information
 * @irq_buffer:		Buffer used by @irq_fifo
 * @irq:		Interrupt number
 * @res:		Device compatible data
 * @active_count:	Number of decoder/encoder instances using the core
 * @vpu_held:		Core holds a reference taken by wave6_vpu_get()
 */
struct vpu_core_device {
	struct device *dev;
	struct wave6_vpu_device *vpu;
	struct v4l2_device v4l2_dev;
	struct v4l2_m2m_dev *m2m_dev;
	struct list_head instances;
	spinlock_t inst_lock; /* Protects instance list */
	struct video_device *video_dev_dec;
	struct mutex dev_lock; /* Protects video_device, src, dst vb2_queue */
	struct mutex hw_lock; /* Protects register access */
	struct vpu_attr	attr;
	void __iomem *reg_base;

	/* Allocates per-core, used during decode/encode process. */
	struct vpu_buf temp_vbuf;

	struct clk_bulk_data *clks;
	int num_clks;

	/* Stores interrupt information quickly, consumed in irq_thread. */
	struct kfifo irq_fifo;
	struct vpu_irq irq_buffer[MAX_NUM_INSTANCE];
	int irq;

	const struct wave6_vpu_core_resource *res;
	atomic_t active_count;
	bool vpu_held;
};

struct vpu_instance;

struct vpu_instance_ops {
	int (*prepare_process)(struct vpu_instance *inst);
	int (*start_process)(struct vpu_instance *inst);
	void (*finish_process)(struct vpu_instance *inst, bool error);
};

/**
 * struct vpu_instance - VPU instance structure
 * @list:		List head for VPU core device instance list
 * @v4l2_fh:		V4L2 file handler
 * @v4l2_ctrl_hdl:	V4L2 control handler
 * @dev:		VPU core driver structure
 * @irq_done:		Completion for command finish
 * @task_timer:		Watchdog of the running decode/encode job
 * @lock:		Protects the drain state
 * @enable:		Instance enable flag
 * @src_fmt:		V4L2 pixel format for source
 * @dst_fmt:		V4L2 pixel format for destination
 * @crop:		Crop rectangle
 * @scaler_info:	Decoder scaler information
 * @colorspace:		V4L2 colorspace
 * @xfer_func:		V4L2 transfer function
 * @ycbcr_enc:		V4L2 YCbCr encoding
 * @quantization:	V4L2 quantization
 * @state:		Instance state
 * @state_in_seek:	Previous state before seek
 * @type:		Instance type (decoder or encoder)
 * @ops:		Instance operations
 * @std:		Codec standard
 * @id:			Instance id
 * @codec_info:		Codec-specific information
 * @frame_buf:		Metadata for reference frame buffers
 * @frame_vbuf:		Reference frame buffers
 * @aux_vbuf:		Auxiliary buffers
 * @fbc_buf_registered:	Reference frame buffers registration flag
 * @queued_src_buf_num:	number of queued source buffers
 * @queued_dst_buf_num:	number of queued destination buffers
 * @processed_buf_num:	number of processed buffers
 * @error_buf_num:	number of error buffers
 * @sequence:		V4L2 buffers sequence number
 * @drain_src_buf_num:	Number of OUTPUT buffers left to decode in the drain
 * @drain:		Decoder drain is in progress
 * @next_dst_buf_last:	Next queued CAPTURE buffer is returned as the last one
 * @cbcr_interleave:	CbCr interleave format flag
 * @nv21:		NV21 format flag
 * @disp_mode:		Display mode for decoder V4L2 control
 */
struct vpu_instance {
	struct list_head list;
	struct v4l2_fh v4l2_fh;
	struct v4l2_ctrl_handler v4l2_ctrl_hdl;
	struct vpu_core_device *dev;

	/* Signals when INIT_SEQ, SET_PARAM command is done. */
	struct completion irq_done;

	/* Detects hangs during decode/encode and aborts if needed. */
	struct delayed_work task_timer;

	/* Protects the drain state. */
	struct mutex lock;

	bool enable;

	struct v4l2_pix_format_mplane src_fmt;
	struct v4l2_pix_format_mplane dst_fmt;
	struct v4l2_rect crop;
	struct dec_scaler_info scaler_info;
	enum v4l2_colorspace colorspace;
	enum v4l2_xfer_func xfer_func;
	enum v4l2_ycbcr_encoding ycbcr_enc;
	enum v4l2_quantization quantization;

	enum vpu_instance_state state;
	enum vpu_instance_state state_in_seek;
	enum vpu_instance_type type;
	const struct vpu_instance_ops *ops;

	enum codec_std std;
	u32 id;
	union {
		struct dec_info dec_info;
	} *codec_info;
	struct frame_buffer frame_buf[WAVE6_MAX_FBS];
	struct vpu_buf frame_vbuf[WAVE6_MAX_FBS];
	struct vpu_buf aux_vbuf[AUX_BUF_TYPE_MAX][WAVE6_MAX_FBS];
	bool fbc_buf_registered;
	u32 queued_src_buf_num;
	u32 queued_dst_buf_num;
	u32 processed_buf_num;
	u32 error_buf_num;
	u32 sequence;
	u32 drain_src_buf_num;
	bool drain;
	bool next_dst_buf_last;
	bool cbcr_interleave;
	bool nv21;

	enum display_mode disp_mode;
};

void wave6_vpu_writel(struct vpu_core_device *core, u32 addr, u32 data);
void wave6_vpu_writel_relaxed(struct vpu_core_device *core, u32 addr, u32 data);
u32 wave6_vpu_readl(struct vpu_core_device *core, u32 addr);
u32 wave6_vpu_readl_relaxed(struct vpu_core_device *core, u32 addr);

int wave6_vpu_dec_open(struct vpu_instance *inst, struct dec_open_param *pop);
int wave6_vpu_dec_close(struct vpu_instance *inst, u32 *fail_res);
int wave6_vpu_dec_issue_seq_init(struct vpu_instance *inst);
int wave6_vpu_dec_complete_seq_init(struct vpu_instance *inst, struct dec_seq_info *info);
int wave6_vpu_dec_get_aux_buffer_size(struct vpu_instance *inst,
				      struct aux_buffer_size_info info, u32 *size);
int wave6_vpu_dec_register_frame_buffer(struct vpu_instance *inst);
int wave6_vpu_dec_register_display_buffer(struct vpu_instance *inst, struct frame_buffer fb);
int wave6_vpu_dec_start_one_frame(struct vpu_instance *inst, struct dec_param *param,
				  u32 *fail_res);
int wave6_vpu_dec_get_output_info(struct vpu_instance *inst, struct dec_output_info *info);
void wave6_vpu_dec_set_rd_ptr(struct vpu_instance *inst, dma_addr_t addr,
			      bool update_wr_ptr);
void wave6_vpu_dec_reset_frame_buffer_info(struct vpu_instance *inst);
void wave6_vpu_dec_get_bitstream_buffer(struct vpu_instance *inst,
					dma_addr_t *p_rd_ptr,
					dma_addr_t *p_wr_ptr);
int wave6_vpu_dec_update_bitstream_buffer(struct vpu_instance *inst, int size);
int wave6_vpu_dec_flush_instance(struct vpu_instance *inst);

#endif /* __WAVE6_VPUAPI_H__ */
