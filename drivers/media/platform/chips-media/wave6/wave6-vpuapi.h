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

enum codec_std {
	W_HEVC_DEC	= 0x00,
	W_HEVC_ENC	= 0x01,
	W_AVC_DEC	= 0x02,
	W_AVC_ENC	= 0x03,
	STD_UNKNOWN	= 0xFF
};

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

struct dec_scaler_info {
	bool enable;
	int width;
	int height;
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

#endif /* __WAVE6_VPUAPI_H__ */
