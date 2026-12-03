// SPDX-License-Identifier: GPL-2.0
/*
 * Qualcomm MSM Camera Subsystem - VFE (Video Front End) Module gen3
 *
 * Copyright (c) 2024 Qualcomm Technologies, Inc.
 */

#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>

#include "camss.h"
#include "camss-vfe.h"

/**
 * struct vfe_gen3_cfg - VFE register layout
 * @bus_base_full: bus register base on a full VFE
 * @bus_base_lite: bus register base on a VFE lite
 * @test_bus_ctrl: offset of the WM test bus control register from the bus base
 * @wm_base: offset of the first WM register block from the bus base
 * @rdi_wm_full: WM client ID of RDI0 on a full VFE, it is 0 on a VFE lite
 * @addr_shift: right shift applied to the image address and frame increment
 * @disable_ds: disable the DS4 and DS16 downscalers
 * @lite_has_framedrop: the VFE lite write masters have frame drop registers
 */
struct vfe_gen3_cfg {
	u32 bus_base_full;
	u32 bus_base_lite;
	u32 test_bus_ctrl;
	u32 wm_base;
	u8 rdi_wm_full;
	u8 addr_shift;
	bool disable_ds;
	bool lite_has_framedrop;
};

#define GEN3_CFG		(vfe->res->gen3_cfg)

#define BUS_REG_BASE \
	    (vfe_is_lite(vfe) ? GEN3_CFG->bus_base_lite : GEN3_CFG->bus_base_full)

#define VFE_TOP_CORE_CFG (0x24)
#define VFE_DISABLE_DSCALING_DS4  BIT(21)
#define VFE_DISABLE_DSCALING_DS16 BIT(22)

#define VFE_BUS_WM_TEST_BUS_CTRL	(BUS_REG_BASE + GEN3_CFG->test_bus_ctrl)
/*
 * Bus client mapping:
 *
 * Full VFE:
 * VFE_680: 24 = RDI0, 25 = RDI1, 26 = RDI2
 * VFE_690: 16 = RDI0, 17 = RDI1, 18 = RDI2
 * VFE_780: 23 = RDI0, 24 = RDI1, 25 = RDI2
 * VFE_1080: 23 = RDI0, 24 = RDI1, 25 = RDI2, 26 = RDI3, 27 = RDI4
 *
 * VFE LITE:
 * VFE_680 : 0 = RDI0, 1 = RDI1, 2 = RDI2, 3 = RDI3
 * VFE_690 : 0 = RDI0, 1 = RDI1, 2 = RDI2, 3 = RDI3, 4 = RDI4, 5 = RDI5
 * VFE_780 : 0 = RDI0, 1 = RDI1, 2 = RDI2, 3 = RDI3, 4 = RDI4
 * VFE_1080: 0 = RDI0, 1 = RDI1, 2 = RDI2, 3 = RDI3
 */
#define RDI_WM(n)	((vfe_is_lite(vfe) ? 0x0 : GEN3_CFG->rdi_wm_full) + (n))

#define VFE_BUS_WM_CGC_OVERRIDE		(BUS_REG_BASE + 0x08)
#define		WM_CGC_OVERRIDE_ALL		(0x7FFFFFF)

#define VFE_BUS_WM(n)			(BUS_REG_BASE + GEN3_CFG->wm_base + (n) * 0x100)
#define VFE_BUS_WM_CFG(n)		VFE_BUS_WM(n)
#define		WM_CFG_EN			BIT(0)
#define		WM_VIR_FRM_EN			BIT(1)
#define		WM_CFG_MODE			BIT(16)
#define VFE_BUS_WM_IMAGE_ADDR(n)	(VFE_BUS_WM(n) + 0x04)
#define VFE_BUS_WM_FRAME_INCR(n)	(VFE_BUS_WM(n) + 0x08)
#define VFE_BUS_WM_IMAGE_CFG_0(n)	(VFE_BUS_WM(n) + 0x0c)
#define		WM_IMAGE_CFG_0_DEFAULT_WIDTH	(0xFFFF)
#define VFE_BUS_WM_IMAGE_CFG_2(n)	(VFE_BUS_WM(n) + 0x14)
#define		WM_IMAGE_CFG_2_DEFAULT_STRIDE	(0xFFFF)
#define VFE_BUS_WM_PACKER_CFG(n)	(VFE_BUS_WM(n) + 0x18)

#define VFE_BUS_WM_IRQ_SUBSAMPLE_PERIOD(n)	(VFE_BUS_WM(n) + 0x30)
#define VFE_BUS_WM_IRQ_SUBSAMPLE_PATTERN(n)	(VFE_BUS_WM(n) + 0x34)
#define VFE_BUS_WM_FRAMEDROP_PERIOD(n)		(VFE_BUS_WM(n) + 0x38)
#define VFE_BUS_WM_FRAMEDROP_PATTERN(n)		(VFE_BUS_WM(n) + 0x3c)

#define VFE_BUS_WM_MMU_PREFETCH_CFG(n)		(VFE_BUS_WM(n) + 0x60)
#define VFE_BUS_WM_MMU_PREFETCH_MAX_OFFSET(n)	(VFE_BUS_WM(n) + 0x64)

static void vfe_wm_start(struct vfe_device *vfe, u8 wm, struct vfe_line *line)
{
	struct v4l2_pix_format_mplane *pix =
		&line->video_out.active_fmt.fmt.pix_mp;

	wm = RDI_WM(wm);

	/* no clock gating at bus input */
	writel(WM_CGC_OVERRIDE_ALL, vfe->base + VFE_BUS_WM_CGC_OVERRIDE);

	writel(0x0, vfe->base + VFE_BUS_WM_TEST_BUS_CTRL);

	writel(ALIGN(pix->plane_fmt[0].bytesperline, 16) * pix->height >>
	       GEN3_CFG->addr_shift, vfe->base + VFE_BUS_WM_FRAME_INCR(wm));

	writel((WM_IMAGE_CFG_0_DEFAULT_WIDTH & 0xFFFF),
	       vfe->base + VFE_BUS_WM_IMAGE_CFG_0(wm));
	writel(WM_IMAGE_CFG_2_DEFAULT_STRIDE,
	       vfe->base + VFE_BUS_WM_IMAGE_CFG_2(wm));
	writel(0, vfe->base + VFE_BUS_WM_PACKER_CFG(wm));

	/* TOP CORE CFG */
	if (GEN3_CFG->disable_ds)
		writel(VFE_DISABLE_DSCALING_DS4 | VFE_DISABLE_DSCALING_DS16,
			vfe->base + VFE_TOP_CORE_CFG);

	/* no dropped frames, one irq per frame */
	if (!vfe_is_lite(vfe) || GEN3_CFG->lite_has_framedrop) {
		writel(0, vfe->base + VFE_BUS_WM_FRAMEDROP_PERIOD(wm));
		writel(1, vfe->base + VFE_BUS_WM_FRAMEDROP_PATTERN(wm));
	}
	writel(0, vfe->base + VFE_BUS_WM_IRQ_SUBSAMPLE_PERIOD(wm));
	writel(1, vfe->base + VFE_BUS_WM_IRQ_SUBSAMPLE_PATTERN(wm));

	writel(1, vfe->base + VFE_BUS_WM_MMU_PREFETCH_CFG(wm));
	writel(0xFFFFFFFF, vfe->base + VFE_BUS_WM_MMU_PREFETCH_MAX_OFFSET(wm));

	writel(WM_CFG_EN | WM_CFG_MODE, vfe->base + VFE_BUS_WM_CFG(wm));
}

static void vfe_wm_stop(struct vfe_device *vfe, u8 wm)
{
	wm = RDI_WM(wm);
	writel(0, vfe->base + VFE_BUS_WM_CFG(wm));
}

static void vfe_wm_update(struct vfe_device *vfe, u8 wm, u32 addr,
			  struct vfe_line *line)
{
	wm = RDI_WM(wm);

	writel(addr >> GEN3_CFG->addr_shift, vfe->base + VFE_BUS_WM_IMAGE_ADDR(wm));

	dev_dbg(vfe->camss->dev, "wm:%d, image buf addr:0x%x\n",
		wm, addr);
}

static void vfe_reg_update(struct vfe_device *vfe, enum vfe_line_id line_id)
{
	int port_id = line_id;

	camss_reg_update(vfe->camss, vfe->id, port_id, false);
}

static inline void vfe_reg_update_clear(struct vfe_device *vfe,
					enum vfe_line_id line_id)
{
	int port_id = line_id;

	camss_reg_update(vfe->camss, vfe->id, port_id, true);
}

static void vfe_addr_update(struct vfe_device *vfe, enum vfe_line_id line_id)
{
	int port_id = line_id;

	camss_addr_update(vfe->camss, vfe->id, port_id, false);
}

static void vfe_addr_update_clear(struct vfe_device *vfe,
				  enum vfe_line_id line_id)
{
	int port_id = line_id;

	camss_addr_update(vfe->camss, vfe->id, port_id, true);
}

static const struct camss_video_ops vfe_video_ops_gen3 = {
	.queue_buffer = vfe_queue_buffer_v2,
	.flush_buffers = vfe_flush_buffers,
};

static void vfe_subdev_init(struct device *dev, struct vfe_device *vfe)
{
	vfe->video_ops = vfe_video_ops_gen3;
}

static void vfe_global_reset(struct vfe_device *vfe)
{
	vfe_isr_reset_ack(vfe);
}

static irqreturn_t vfe_isr(int irq, void *dev)
{
	/* nop */
	return IRQ_HANDLED;
}

static int vfe_halt(struct vfe_device *vfe)
{
	/* rely on vfe_disable_output() to stop the VFE */
	return 0;
}

const struct vfe_gen3_cfg vfe_gen3_cfg_680 = {
	.bus_base_full = 0xC00,
	.bus_base_lite = 0x200,
	.test_bus_ctrl = 0xDC,
	.wm_base = 0x200,
	.rdi_wm_full = 24,
	.addr_shift = 0,
	.lite_has_framedrop = true,
};

const struct vfe_gen3_cfg vfe_gen3_cfg_690 = {
	.bus_base_full = 0x400,
	.bus_base_lite = 0x480,
	.test_bus_ctrl = 0xFC,
	.wm_base = 0x200,
	.rdi_wm_full = 0x10,
	.addr_shift = 0,
	.disable_ds = true,
	.lite_has_framedrop = true,
};

const struct vfe_gen3_cfg vfe_gen3_cfg_780 = {
	.bus_base_full = 0xC00,
	.bus_base_lite = 0x200,
	.test_bus_ctrl = 0xDC,
	.wm_base = 0x200,
	.rdi_wm_full = 0x17,
	.addr_shift = 8,
	.lite_has_framedrop = true,
};

const struct vfe_gen3_cfg vfe_gen3_cfg_1080 = {
	.bus_base_full = 0x1000,
	.bus_base_lite = 0x800,
	.test_bus_ctrl = 0x128,
	.wm_base = 0x500,
	.rdi_wm_full = 0x17,
	.addr_shift = 8,
};

const struct vfe_hw_ops vfe_ops_gen3 = {
	.global_reset = vfe_global_reset,
	.hw_version = vfe_hw_version,
	.isr = vfe_isr,
	.pm_domain_off = vfe_pm_domain_off,
	.pm_domain_on = vfe_pm_domain_on,
	.reg_update = vfe_reg_update,
	.reg_update_clear = vfe_reg_update_clear,
	.subdev_init = vfe_subdev_init,
	.vfe_disable = vfe_disable,
	.vfe_enable = vfe_enable_v2,
	.vfe_halt = vfe_halt,
	.vfe_wm_start = vfe_wm_start,
	.vfe_wm_stop = vfe_wm_stop,
	.vfe_buf_done = vfe_buf_done,
	.vfe_wm_update = vfe_wm_update,
};

/* VFEs splitting the address and register update commands */
const struct vfe_hw_ops vfe_ops_split_aup = {
	.addr_update = vfe_addr_update,
	.addr_update_clear = vfe_addr_update_clear,
	.global_reset = vfe_global_reset,
	.hw_version = vfe_hw_version,
	.isr = vfe_isr,
	.pm_domain_off = vfe_pm_domain_off,
	.pm_domain_on = vfe_pm_domain_on,
	.reg_update = vfe_reg_update,
	.reg_update_clear = vfe_reg_update_clear,
	.subdev_init = vfe_subdev_init,
	.vfe_disable = vfe_disable,
	.vfe_enable = vfe_enable_v2,
	.vfe_halt = vfe_halt,
	.vfe_wm_start = vfe_wm_start,
	.vfe_wm_stop = vfe_wm_stop,
	.vfe_buf_done = vfe_buf_done,
	.vfe_wm_update = vfe_wm_update,
};
