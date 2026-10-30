/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2020 VeriSilicon Holdings Co., Ltd.
 * Copyright (C) 2026 StarFive Technology Co., Ltd.
 */
#ifndef __VS_DC_H__
#define __VS_DC_H__

#include <linux/io.h>
#include <linux/types.h>

#include "vs_crtc.h"
#include "vs_dc_hw.h"
#include "vs_plane.h"

struct device;
struct drm_device;
struct vs_drm_private;
struct vs_virtual_display;

/* Which of the two host slots of the BMC this device is plugged into */
#define VS_DC_FLAG_IS_HOST0		(0)
#define VS_DC_FLAG_IS_HOST1		(1)

#define MAX_EDID_LEN			(256 + 128)
#define HI_BASE_SIZE			0x100

/*
 * Host to BMC (H2B) and BMC to host (B2H) mailboxes, located in the CSR BAR.
 * The layout is shared with the BMC firmware.
 */
#define H2B_SIZE			0x100
#define H2B_DONE			0xfc
#define H2B_TYPE			0xf8
#define H2B_PIXEL			0xf4
#define H2B_VCE_STATUS			0xf0
#define H2B_VCE				0x88
#define H2B_DATA			0x10
#define H2B_BASE_OFF			0x400
#define H2B_VCE_MODE			0xec

#define B2H_SIZE			0x200
#define B2H_DONE			0x1fc
#define B2H_DATA			0x10
#define B2H_CONNECT			0x4
#define B2H_VCE_UPDATE			0x1f4
#define BMC_DC_REMOVE_STATUS		0x1f8

/* H2B_TYPE event bits */
#define VCE_BIT				BIT(0)
#define MODE_BIT			BIT(1)
#define PIXEL_BIT			BIT(2)
#define CONNECT_POWER_OFF		BIT(3)
#define DC_POWER_LOW			BIT(4)
#define DYNSW_OFF			BIT(5)
#define DYNSW_ON			BIT(6)
#define DC_POWER_ON			BIT(7)
#define DC_CRTC_ON			BIT(9)
#define DC_CRTC_OFF			BIT(10)

#define EDID_BIT			BIT(2)
#define HOTPLUG_BIT			BIT(2)

#define BMC_VGA_STATUS			BIT(1)
#define BMC_DP_STATUS			BIT(0)

#define COMM_TRY_CONT			15

#define VS_MAX_VECS			4
#define VS_MIN_VECS			1

/* MSI vector usage */
#define VS_DC_IRQ			0
#define VS_B2H_IRQ			1

/* All BARs are 64-bit, hence they occupy even BAR slots only */
#define VS_CSR_BAR			0
#define VS_DC_BAR			2
#define VS_MEM_BAR			4

/* Address of the memory BAR as seen by the DC DMA engine, per host slot */
#define VS_MEMORY_ADDR0			0x408000000ULL
#define VS_MEMORY_ADDR1			0x41c000000ULL
#define VS_NODE_TYPE			0x4

struct vs_dc {
	struct vs_crtc		*crtc;
	struct dc_hw		hw;

	unsigned int		flags;
	unsigned int		pix_clk_rate; /* in KHz */

	bool			first_frame;

	struct vs_virtual_display *vd;
};

#ifdef CONFIG_DRM_VERISILICON_DC8000_VCE
enum vce_buf_format {
	VIDEO_FMT_YUV444 = 0,
	VIDEO_FMT_NV16,
	VIDEO_FMT_NV12,
	VIDEO_FMT_XRGB8888,
	VIDEO_FMT_BUF_MAX
};

/* Frame buffer description handed to the BMC video capture engine */
struct video_timing {
	__u32 offset;        /* Frame buffer offset relative to base */
	__u32 width;         /* Frame width in pixels */
	__u32 height;        /* Frame height in pixels */
	__u32 format;        /* enum vce_buf_format */
	__u32 stride;        /* Bytes per line in framebuffer */

	__u8  dc_v_pol;      /* Vertical sync polarity (reserved) */
	__u8  dc_h_pol;      /* Horizontal sync polarity (reserved) */
	__u16 reserved;      /* Explicit padding for 4-byte alignment */
} __packed __aligned(4);
#endif

int vs_dc_pci_init(struct drm_device *drm_dev);
void vs_dc_pci_deinit(struct drm_device *drm_dev);
void __vs_dc_h2b_assign_task(struct vs_drm_private *priv, u32 event_type,
			     void *content);
void vs_dc_h2b_assign_task(struct vs_drm_private *priv, u32 event_type,
			   void *content);

static inline void vs_dc_write_reg(void __iomem *addr, u32 val, u32 offset)
{
	writel(val, addr + offset);
}

static inline u32 vs_dc_read_reg(void __iomem *addr, u32 reg)
{
	return readl(addr + reg);
}

#endif /* __VS_DC_H__ */
