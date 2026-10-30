// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020 VeriSilicon Holdings Co., Ltd.
 * Copyright (C) 2026 StarFive Technology Co., Ltd.
 */

#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/media-bus-format.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/workqueue.h>

#include <drm/drm_atomic_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_edid.h>
#include <drm/drm_encoder.h>
#include <drm/drm_managed.h>
#include <drm/drm_modes.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>

#include "vs_crtc.h"
#include "vs_dc.h"
#include "vs_drv.h"
#include "vs_virtual.h"

#define GET_EDID_SUCCESS		0
#define GET_EDID_FAIL			1

#define VS_MODE_NUM			16

/* Fallback modes when the BMC does not provide an EDID */
static const struct {
	int w, h, hz, clk;
} dmt_mode[VS_MODE_NUM] = {
	{640, 480, 60, 25175}, {720, 400, 85, 35500},
	{800, 600, 60, 40000}, {1024, 768, 60, 65000},
	{1152, 864, 75, 108000}, {1280, 720, 60, 74250},
	{1280, 768, 60, 79500}, {1280, 960, 60, 108000},
	{1280, 1024, 60, 108000}, {1440, 900, 60, 106500},
	{1600, 900, 60, 108000}, {1600, 1200, 60, 162000},
	{1920, 1080, 60, 148500}, {1920, 1200, 60, 193250},
	{2048, 1080, 60, 147180}, {2048, 1152, 60, 162000},
};

/* The DC8000 front end on the BMC only accepts the modes above */
enum drm_mode_status vs_vd_mode_valid(struct drm_device *dev,
				      const struct drm_display_mode *mode)
{
	int i, vf;

	if (mode->hdisplay > 2048)
		return MODE_BAD;

	vf = drm_mode_vrefresh(mode);

	for (i = 0; i < VS_MODE_NUM; i++) {
		if (mode->hdisplay == dmt_mode[i].w &&
		    mode->vdisplay == dmt_mode[i].h &&
		    vf == dmt_mode[i].hz) {
			return MODE_OK;
		}
	}

	return MODE_BAD;
}

static void vd_encoder_atomic_mode_set(struct drm_encoder *encoder,
				       struct drm_crtc_state *crtc_state,
				       struct drm_connector_state *conn_state)
{
	struct vs_drm_private *priv = to_vs_priv(encoder->dev);
	struct drm_display_mode *adjusted_mode = &crtc_state->adjusted_mode;

	/*
	 * Remember the mode so it can be re-sent after a hotplug. Update it and
	 * send it under the same lock so that a concurrent vs_single_node_work()
	 * can never re-send a stale mode after this one.
	 */
	mutex_lock(&priv->bmc_lock);
	drm_mode_copy(&priv->last_mode, adjusted_mode);
	__vs_dc_h2b_assign_task(priv, MODE_BIT, adjusted_mode);
	mutex_unlock(&priv->bmc_lock);
}

static int vd_encoder_atomic_check(struct drm_encoder *encoder,
				   struct drm_crtc_state *crtc_state,
				   struct drm_connector_state *conn_state)
{
	struct vs_crtc_state *vs_crtc_state = to_vs_crtc_state(crtc_state);
	struct drm_connector *connector = conn_state->connector;

	vs_crtc_state->encoder_type = encoder->encoder_type;

	if (connector->display_info.num_bus_formats)
		vs_crtc_state->output_fmt =
					connector->display_info.bus_formats[0];
	else
		vs_crtc_state->output_fmt = MEDIA_BUS_FMT_RGB888_1X24;

	switch (vs_crtc_state->output_fmt) {
	case MEDIA_BUS_FMT_RGB565_1X16:
	case MEDIA_BUS_FMT_RGB666_1X18:
	case MEDIA_BUS_FMT_RGB888_1X24:
	case MEDIA_BUS_FMT_RGB101010_1X30:
		break;
	default:
		vs_crtc_state->output_fmt = MEDIA_BUS_FMT_RGB888_1X24;
		break;
	}

	return 0;
}

static const struct drm_encoder_helper_funcs vd_encoder_helper_funcs = {
	.atomic_mode_set = vd_encoder_atomic_mode_set,
	.atomic_check = vd_encoder_atomic_check,
};

/* Copy the EDID the BMC placed into a B2H mailbox and parse it */
static const struct drm_edid *bmc_read_edid(void __iomem *base)
{
	const struct drm_edid *drm_edid;
	size_t len;
	u8 *buf;

	if (vs_dc_read_reg(base, 0) & EDID_BIT)
		len = MAX_EDID_LEN;
	else
		len = EDID_LENGTH;

	buf = kmalloc(len, GFP_KERNEL);
	if (!buf)
		return NULL;

	memcpy_fromio(buf, base + B2H_DATA, len);
	drm_edid = drm_edid_alloc(buf, len);
	kfree(buf);

	return drm_edid;
}

/* EDID of the sink on the primary (DP) output */
static const struct drm_edid *bmc_request_edid(struct vs_drm_private *priv)
{
	return bmc_read_edid(priv->comm_b2h);
}

/* EDID of the sink on the secondary (VGA) output, if one is connected */
static const struct drm_edid *bmc_request_next_edid(struct vs_drm_private *priv)
{
	if (!(vs_dc_read_reg(priv->comm_b2h, B2H_CONNECT) & BMC_VGA_STATUS))
		return NULL;

	return bmc_read_edid(priv->comm_b2h + B2H_SIZE);
}

static int vs_add_edid_modes(struct drm_connector *connector,
			     const struct drm_edid *drm_edid)
{
	int count;

	/*
	 * drm_edid_connector_add_modes() re-reads the EDID from the connector
	 * property blob, so the update must have succeeded first.
	 */
	if (drm_edid_connector_update(connector, drm_edid)) {
		drm_edid_free(drm_edid);
		return 0;
	}

	count = drm_edid_connector_add_modes(connector);
	drm_edid_free(drm_edid);

	return count;
}

static int vs_add_modes_noedid(struct drm_connector *connector)
{
	unsigned int count, i;
	struct drm_display_mode *mode = NULL;

	count = 0;
	for (i = 0; i < VS_MODE_NUM; i++) {
		mode = drm_mode_find_dmt(connector->dev, dmt_mode[i].w,
					 dmt_mode[i].h, dmt_mode[i].hz, false);
		if (mode) {
			drm_mode_probed_add(connector, mode);
			count++;
		}
	}

	return count;
}

static int vs_try_get_vga_node_modes(struct vs_drm_private *priv,
				     struct drm_connector *connector)
{
	int count;

	count = vs_add_edid_modes(connector, bmc_request_next_edid(priv));

	drm_dbg_kms(connector->dev, "vs vga edid modes:%d\n", count);

	return count;
}

static int vs_try_get_node_modes(struct vs_drm_private *priv,
				 struct drm_connector *connector)
{
	int count;

	count = vs_add_edid_modes(connector, bmc_request_edid(priv));

	drm_dbg_kms(connector->dev, "vs edid modes:%d\n", count);

	return count;
}

/*
 * When both the DP and the VGA output of the BMC are connected, only keep
 * the modes which both sinks support.
 */
static int vs_try_get_shared_modes(struct vs_drm_private *priv,
				   struct drm_connector *con,
				   int old_count)
{
	int count = 0;
	const struct drm_edid *drm_edid;
	struct drm_connector *connector;
	struct drm_display_mode *pmode, *pm;
	struct drm_display_mode *pmode_next, *pm_next;

	/*
	 * Parse the second EDID into a scratch connector which is never
	 * registered, only its probed_modes list is used.
	 */
	connector = kzalloc_obj(*connector);
	if (!connector)
		return old_count;

	connector->dev = con->dev;
	INIT_LIST_HEAD(&connector->probed_modes);
	INIT_LIST_HEAD(&connector->modes);
	drm_edid = bmc_request_next_edid(priv);
	if (drm_edid) {
		count = drm_add_edid_modes(connector,
					   (struct edid *)drm_edid_raw(drm_edid));
		drm_edid_free(drm_edid);
	}
	drm_dbg_kms(con->dev, "vs next edid modes:%d\n", count);

	if (!count) {
		kfree(connector);
		return old_count;
	}

	count = 0;
	list_for_each_entry_safe(pmode_next, pm_next, &con->probed_modes, head) {
		bool found = false;

		list_for_each_entry_safe(pmode, pm, &connector->probed_modes, head) {
			if (drm_mode_equal(pmode, pmode_next)) {
				list_del(&pmode->head);
				drm_mode_destroy(connector->dev, pmode);
				found = true;
				count++;
				break;
			}
			found = false;
		}

		if (!found) {
			list_del(&pmode_next->head);
			drm_mode_destroy(con->dev, pmode_next);
		}
	}

	list_for_each_entry_safe(pmode, pm, &connector->probed_modes, head) {
		list_del(&pmode->head);
		drm_mode_destroy(connector->dev, pmode);
	}

	kfree(connector);

	return count;
}

static int vd_get_modes(struct drm_connector *connector)
{
	struct vs_drm_private *priv = to_vs_priv(connector->dev);
	int count = 0;
	u32 val;

	if (priv->node_type && !priv->flags) {
		val = vs_dc_read_reg(priv->comm_b2h, B2H_CONNECT);
		val &= BMC_DP_STATUS;
		if (!val)
			count = 0;
		else
			count = vs_try_get_node_modes(priv, connector);

		if (count == 0) {
			count = vs_try_get_vga_node_modes(priv, connector);
		} else {
			count = vs_try_get_shared_modes(priv, connector, count);
			if (count == 0)
				count = vs_try_get_node_modes(priv, connector);
		}
	} else {
		count = vs_try_get_node_modes(priv, connector);
	}

	priv->edid_status = count ? GET_EDID_SUCCESS : GET_EDID_FAIL;

	if (priv->edid_status)
		count = vs_add_modes_noedid(connector);

	drm_dbg_kms(connector->dev, "vs final edid modes:%d\n", count);

	return count;
}

static struct drm_encoder *vd_best_encoder(struct drm_connector *connector)
{
	struct vs_virtual_display *vd;

	vd = to_virtual_display_with_connector(connector);
	return &vd->encoder;
}

static enum drm_mode_status vd_mode_valid(struct drm_connector *connector,
					  const struct drm_display_mode *mode)
{
	return MODE_OK;
}

static const struct drm_connector_helper_funcs vd_connector_helper_funcs = {
	.get_modes = vd_get_modes,
	.mode_valid = vd_mode_valid,
	.best_encoder = vd_best_encoder,
};

static enum drm_connector_status
vd_connector_detect(struct drm_connector *connector, bool force)
{
	return connector_status_connected;
}

static const struct drm_connector_funcs vd_connector_funcs = {
	.fill_modes = drm_helper_probe_single_connector_modes,
	.detect = vd_connector_detect,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
	.reset = drm_atomic_helper_connector_reset,
};

/*
 * A sink plugged into the BMC while the pipeline is already running with a
 * mode it supports does not cause a modeset on the DRM side, so the BMC
 * would never (re)train its link. Re-send the current mode instead.
 */
void vs_single_node_work(struct work_struct *work)
{
	struct vs_drm_private *priv = container_of(work, struct vs_drm_private,
						   single_node_work);

	mutex_lock(&priv->bmc_lock);
	if (priv->last_mode.clock)
		__vs_dc_h2b_assign_task(priv, MODE_BIT, &priv->last_mode);
	mutex_unlock(&priv->bmc_lock);
}

static irqreturn_t vs_vd_irq(int irq, void *dev_id)
{
	return IRQ_WAKE_THREAD;
}

static irqreturn_t vs_vd_irq_thread(int irq, void *dev_id)
{
	struct drm_connector *connector = dev_id;
	struct vs_drm_private *priv = to_vs_priv(connector->dev);
	u32 val;

	val = vs_dc_read_reg(priv->comm_b2h, B2H_CONNECT);

	if (val & HOTPLUG_BIT) {
		val &= (~HOTPLUG_BIT);
		vs_dc_write_reg(priv->comm_b2h, val, B2H_CONNECT);
		vs_dc_write_reg(priv->comm_b2h, 0, B2H_DONE);
		dev_info(priv->base.dev, "hotplug event irq triggered\n");
		drm_kms_helper_connector_hotplug_event(connector);
		if (priv->node_type && !connector->dpms)
			schedule_work(&priv->single_node_work);
	}

	return IRQ_HANDLED;
}

#ifdef CONFIG_DRM_VERISILICON_DC8000_VCE
#define VCE_POLL_DELAY_MS	33

/*
 * Periodically hand the current frame buffer to the BMC video capture
 * engine. This shares the H2B mailbox with the mode and pixel clock events,
 * hence it runs as a work item so that it can take bmc_lock.
 */
static void vs_vce_work_fn(struct work_struct *work)
{
	struct vs_drm_private *priv = container_of(work, struct vs_drm_private,
						   vce_work.work);
	unsigned long flags;

	mutex_lock(&priv->bmc_lock);
	if (vs_dc_read_reg(priv->comm_h2b, H2B_VCE_STATUS) &&
	    priv->vce_fb.width != 0 && priv->vce_fb.height != 0 &&
	    !vs_dc_read_reg(priv->comm_h2b, H2B_DONE)) {
		spin_lock_irqsave(&priv->irq_lock, flags);
		memcpy_toio(priv->comm_h2b + H2B_VCE, &priv->vce_fb,
			    sizeof(struct video_timing));
		spin_unlock_irqrestore(&priv->irq_lock, flags);
		vs_dc_write_reg(priv->comm_h2b, VCE_BIT, H2B_TYPE);
		vs_dc_write_reg(priv->comm_h2b, 1, H2B_DONE);
	}
	mutex_unlock(&priv->bmc_lock);

	schedule_delayed_work(&priv->vce_work,
			      msecs_to_jiffies(VCE_POLL_DELAY_MS));
}

static void vs_vce_work_start(struct vs_drm_private *priv)
{
	INIT_DELAYED_WORK(&priv->vce_work, vs_vce_work_fn);
	schedule_delayed_work(&priv->vce_work, msecs_to_jiffies(100));
	dev_info(priv->base.dev, "send vce fb info start\n");
}

static void vs_vce_work_stop(struct vs_drm_private *priv)
{
	cancel_delayed_work_sync(&priv->vce_work);
}
#else
static inline void vs_vce_work_start(struct vs_drm_private *priv)
{
}

static inline void vs_vce_work_stop(struct vs_drm_private *priv)
{
}
#endif

int vs_vd_pci_init(struct drm_device *drm_dev)
{
	struct pci_dev *pdev = to_pci_dev(drm_dev->dev);
	struct device *dev = &pdev->dev;
	struct vs_drm_private *priv = to_vs_priv(drm_dev);
	struct vs_dc *dc = &priv->dc;
	struct vs_virtual_display *vd = NULL;
	struct drm_connector *connector = NULL;
	struct drm_encoder *encoder;
	int ret;

	vd = drmm_kzalloc(drm_dev, sizeof(*vd), GFP_KERNEL);
	if (!vd)
		return -ENOMEM;

	vd->bus_format = MEDIA_BUS_FMT_RGB888_1X24;
	vd->dc = dev;
	dc->vd = vd;

	/* Encoder */
	encoder = &vd->encoder;
	ret = drmm_encoder_init(drm_dev, encoder, NULL,
				DRM_MODE_ENCODER_VIRTUAL, NULL);
	if (ret)
		return ret;
	drm_encoder_helper_add(encoder, &vd_encoder_helper_funcs);

	encoder->possible_crtcs = drm_crtc_mask(&dc->crtc->base);

	/* Connector */
	connector = &vd->connector;
	ret = drmm_connector_init(drm_dev, connector, &vd_connector_funcs,
				  DRM_MODE_CONNECTOR_VIRTUAL, NULL);
	if (ret)
		return ret;

	/*
	 * Virtual connectors do not get the EDID property by default, but
	 * the sink EDID is relayed by the BMC and drm_edid_connector_update()
	 * stores it in that property.
	 */
	drm_connector_attach_edid_property(connector);

	drm_connector_helper_add(connector, &vd_connector_helper_funcs);
	connector->interlace_allowed = false;
	connector->doublescan_allowed = false;
	connector->dpms = DRM_MODE_DPMS_OFF;
	/* The BMC signals sink changes through the B2H interrupt */
	connector->polled = DRM_CONNECTOR_POLL_HPD;

	drm_display_info_set_bus_formats(&connector->display_info,
					 &vd->bus_format, 1);

	/* attach */
	ret = drm_connector_attach_encoder(connector, encoder);
	if (ret)
		return ret;

	ret = pci_request_irq(pdev, VS_B2H_IRQ, vs_vd_irq, vs_vd_irq_thread,
			      connector, "%s-hotplug", dev_name(dev));
	if (ret < 0)
		return ret;

	vs_vce_work_start(priv);

	return 0;
}

void vs_vd_pci_deinit(struct drm_device *drm_dev)
{
	struct pci_dev *pdev = to_pci_dev(drm_dev->dev);
	struct vs_drm_private *priv = to_vs_priv(drm_dev);
	struct vs_virtual_display *vd = priv->dc.vd;

	vs_vce_work_stop(priv);
	pci_free_irq(pdev, VS_B2H_IRQ, &vd->connector);
	cancel_work_sync(&priv->single_node_work);
}
