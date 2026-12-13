/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __LINUX_SOC_MEDIATEK_MTK_VCP_H
#define __LINUX_SOC_MEDIATEK_MTK_VCP_H

#include <linux/bits.h>
#include <linux/types.h>
#include <linux/videodev2.h>

struct device;
struct dma_buf;
struct mtk_vcp_vdec_session;
struct mtk_vcp_venc_session;

#define MTK_VCP_VDEC_DEVICE_NAME	"mtk-vcp-vdec"
#define MTK_VCP_VENC_DEVICE_NAME	"mtk-vcp-venc"
#define MTK_VCP_VDEC_MAX_BUFFERS	32

#define MTK_VCP_VDEC_RES_CHANGE		BIT(0)
#define MTK_VCP_VDEC_NEED_HEADER	BIT(3)
#define MTK_VCP_VDEC_NEED_BUFFER	BIT(4)
#define MTK_VCP_VDEC_CROP_CHANGE	BIT(5)
#define MTK_VCP_VDEC_NO_OUTPUT		BIT(6)

struct mtk_vcp_vdec_picture {
	u32 width;
	u32 height;
	u32 stride;
	u32 buffer_height;
	u32 size;
	u32 min_buffers;
	struct v4l2_rect crop;
	u32 colorspace;
	u32 ycbcr_enc;
	u32 xfer_func;
	u32 quantization;
};

struct mtk_vcp_vdec_packet_info {
	dma_addr_t dma;
	u32 length;
	u32 capacity;
	u32 flags;
	u32 queued_frames;
	u32 index;
	u64 token;
	u64 timestamp;
	bool header;
};

struct mtk_vcp_vdec_result {
	u32 changes;
	u32 error_map;
	bool latency_started;
};

enum mtk_vcp_vdec_event_type {
	MTK_VCP_VDEC_STREAM_FREE,
	MTK_VCP_VDEC_FRAME_DISPLAY,
	MTK_VCP_VDEC_FRAME_FREE,
};

struct mtk_vcp_vdec_ops {
	void (*wake)(void *data);
	void (*picture_done)(void *data);
	struct dma_buf *(*pin_buffer)(void *data, bool capture, u32 index);
	void (*buffer)(void *data, enum mtk_vcp_vdec_event_type type,
		       u64 token, u64 timestamp, u32 flags);
};

/* The caller serializes all session operations. The wake callback runs in IRQ context. */
struct mtk_vcp_vdec_session *
mtk_vcp_vdec_open(struct device *dev, u32 fourcc,
		  const struct mtk_vcp_vdec_ops *ops, void *data);
void mtk_vcp_vdec_close(struct mtk_vcp_vdec_session *session);
int mtk_vcp_vdec_process(struct mtk_vcp_vdec_session *session);
int mtk_vcp_vdec_configure(struct mtk_vcp_vdec_session *session, u32 width, u32 height);
int mtk_vcp_vdec_frame_count(struct mtk_vcp_vdec_session *session, u32 count);
int mtk_vcp_vdec_push_stream(struct mtk_vcp_vdec_session *session,
			     const struct mtk_vcp_vdec_packet_info *packet,
			     struct mtk_vcp_vdec_result *result);
int mtk_vcp_vdec_picture(struct mtk_vcp_vdec_session *session,
			 struct mtk_vcp_vdec_picture *picture);
void mtk_vcp_vdec_color(struct mtk_vcp_vdec_picture *picture, u32 primaries,
			u32 transfer, u32 matrix, bool full_range);
int mtk_vcp_vdec_push_frame(struct mtk_vcp_vdec_session *session,
			    dma_addr_t dma, u64 token, u32 index);
int mtk_vcp_vdec_flush(struct mtk_vcp_vdec_session *session, bool drain);
struct device *mtk_vcp_vdec_get_core(struct device *dev);

struct mtk_vcp_venc_settings {
	u32 format;
	u32 width;
	u32 height;
	u32 buffer_width;
	u32 buffer_height;
	u32 bitrate;
	u32 framerate;
	u32 gop_size;
	u32 intra_period;
	u32 profile;
	u32 level;
};

struct device *mtk_vcp_venc_get_dma_dev(struct device *dev);
struct mtk_vcp_venc_session *mtk_vcp_venc_open(struct device *dev);
void mtk_vcp_venc_close(struct mtk_vcp_venc_session *session);
int mtk_vcp_venc_setup(struct mtk_vcp_venc_session *session,
		       const struct mtk_vcp_venc_settings *settings);
int mtk_vcp_venc_update(struct mtk_vcp_venc_session *session, u32 id, u32 value,
			bool has_value);
int mtk_vcp_venc_encode(struct mtk_vcp_venc_session *session, const dma_addr_t *input,
			const u32 *sizes, unsigned int planes, dma_addr_t output,
			u32 capacity, u32 *bytes, bool *keyframe);
/* The caller serializes session operations. The header is valid until the
 * next header command, session reset or close.
 */
int mtk_vcp_venc_encode_header(struct mtk_vcp_venc_session *session, const void **header,
			       u32 *bytes);

#endif
