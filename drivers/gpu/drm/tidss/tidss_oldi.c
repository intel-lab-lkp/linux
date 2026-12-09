// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2025 - Texas Instruments Incorporated
 *
 * Aradhya Bhatia <a-bhatia1@ti.com>
 */

#include <linux/auxiliary_bus.h>
#include <linux/clk.h>
#include <linux/component.h>
#include <linux/idr.h>
#include <linux/of.h>
#include <linux/of_graph.h>
#include <linux/mfd/syscon.h>
#include <linux/media-bus-format.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/slab.h>

#include <drm/drm_atomic_helper.h>
#include <drm/drm_bridge.h>
#include <drm/drm_of.h>

#include "tidss_dispc.h"
#include "tidss_dispc_regs.h"
#include "tidss_oldi.h"

struct tidss_oldi {
	struct tidss_device	*tidss;
	struct device		*dev;

	struct drm_bridge	bridge;

	enum tidss_oldi_link_type link_type;
	const struct oldi_bus_format *bus_format;
	u32 oldi_instance;
	int companion_instance;	/* -1 when OLDI TX operates in Single-Link */
	u32 parent_vp;

	struct clk *serial;
	struct regmap *io_ctrl;

	struct device *companion_dev;
};

struct oldi_bus_format {
	u32 bus_fmt;
	u32 data_width;
	enum oldi_mode_reg_val oldi_mode_reg_val;
	u32 input_bus_fmt;
};

static const struct oldi_bus_format oldi_bus_formats[] = {
	{ MEDIA_BUS_FMT_RGB666_1X7X3_SPWG,	18, SPWG_18,	MEDIA_BUS_FMT_RGB666_1X18 },
	{ MEDIA_BUS_FMT_RGB888_1X7X4_SPWG,	24, SPWG_24,	MEDIA_BUS_FMT_RGB888_1X24 },
	{ MEDIA_BUS_FMT_RGB888_1X7X4_JEIDA,	24, JEIDA_24,	MEDIA_BUS_FMT_RGB888_1X24 },
};

#define OLDI_IDLE_CLK_HZ	25000000 /*25 MHz */

static inline struct tidss_oldi *
drm_bridge_to_tidss_oldi(struct drm_bridge *bridge)
{
	return container_of(bridge, struct tidss_oldi, bridge);
}

static int tidss_oldi_bridge_attach(struct drm_bridge *bridge,
				    struct drm_encoder *encoder,
				    enum drm_bridge_attach_flags flags)
{
	struct tidss_oldi *oldi = drm_bridge_to_tidss_oldi(bridge);

	if (!(flags & DRM_BRIDGE_ATTACH_NO_CONNECTOR)) {
		dev_err(oldi->dev,
			"%s: OLDI%u DRM_BRIDGE_ATTACH_NO_CONNECTOR is mandatory.\n",
			__func__, oldi->oldi_instance);
		return -EINVAL;
	}

	return drm_bridge_attach(encoder, bridge->next_bridge, bridge, flags);
}

static int
tidss_oldi_set_serial_clk(struct tidss_oldi *oldi, unsigned long rate)
{
	unsigned long new_rate;
	int ret;

	ret = clk_set_rate(oldi->serial, rate);
	if (ret) {
		dev_err(oldi->dev,
			"OLDI%u: failed to set serial clk rate to %lu Hz\n",
			 oldi->oldi_instance, rate);
		return ret;
	}

	new_rate = clk_get_rate(oldi->serial);

	if (dispc_pclk_diff(rate, new_rate) > 5)
		dev_warn(oldi->dev,
			 "OLDI%u Clock rate %lu differs over 5%% from requested %lu\n",
			 oldi->oldi_instance, new_rate, rate);

	dev_dbg(oldi->dev, "OLDI%u: new rate %lu Hz (requested %lu Hz)\n",
		oldi->oldi_instance, clk_get_rate(oldi->serial), rate);

	return 0;
}

static void tidss_oldi_tx_power(struct tidss_oldi *oldi, bool enable)
{
	u32 mask;

	/*
	 * The power control bits are Active Low, and remain powered off by
	 * default. That is, the bits are set to 1. To power on the OLDI TXes,
	 * the bits must be cleared to 0. Since there are cases where not all
	 * OLDI TXes are being used, the power logic selectively powers them
	 * on.
	 * Setting the variable 'val' to particular bit masks, makes sure that
	 * the undesired OLDI TXes remain powered off.
	 */

	if (enable) {
		switch (oldi->link_type) {
		case OLDI_MODE_SINGLE_LINK:
			/* Power-on only the required OLDI TX's IO*/
			mask = OLDI_PWRDOWN_TX(oldi->oldi_instance) | OLDI_PWRDN_BG;
			break;
		case OLDI_MODE_CLONE_SINGLE_LINK:
		case OLDI_MODE_DUAL_LINK:
			/* Power-on both the OLDI TXes' IOs */
			mask = OLDI_PWRDOWN_TX(oldi->oldi_instance) |
			       OLDI_PWRDOWN_TX(oldi->companion_instance) |
			       OLDI_PWRDN_BG;
			break;
		default:
			/*
			 * This code execution should never reach here as any
			 * OLDI with an unsupported OLDI mode would never get
			 * registered in the first place.
			 * However, power-off the OLDI in concern just in case.
			 */
			mask = OLDI_PWRDOWN_TX(oldi->oldi_instance);
			enable = false;
			break;
		}
	} else {
		switch (oldi->link_type) {
		case OLDI_MODE_CLONE_SINGLE_LINK:
		case OLDI_MODE_DUAL_LINK:
			mask = OLDI_PWRDOWN_TX(oldi->oldi_instance) |
			       OLDI_PWRDOWN_TX(oldi->companion_instance) |
			       OLDI_PWRDN_BG;
			break;
		case OLDI_MODE_SINGLE_LINK:
		default:
			mask = OLDI_PWRDOWN_TX(oldi->oldi_instance);
			break;
		}
	}

	regmap_update_bits(oldi->io_ctrl, OLDI_PD_CTRL, mask, enable ? 0 : mask);
}

static int tidss_oldi_config(struct tidss_oldi *oldi,
			     struct drm_bridge_state *bridge_state)
{
	const struct oldi_bus_format *bus_fmt = NULL;
	u32 oldi_cfg = 0;
	int ret;

	bus_fmt = oldi->bus_format;

	/*
	 * MASTERSLAVE and SRC bits of OLDI Config are always set to 0.
	 */

	if (bus_fmt->data_width == 24)
		oldi_cfg |= OLDI_MSB;
	else if (bus_fmt->data_width != 18)
		dev_warn(oldi->dev,
			 "OLDI%u: DSS port width %d not supported\n",
			 oldi->oldi_instance, bus_fmt->data_width);

	if (bridge_state->input_bus_cfg.flags & DRM_BUS_FLAG_DE_LOW)
		oldi_cfg |= OLDI_DEPOL; /* 1 = active low */

	oldi_cfg = (oldi_cfg & (~OLDI_MAP)) | (bus_fmt->oldi_mode_reg_val << 1);

	oldi_cfg |= OLDI_SOFTRST;

	oldi_cfg |= OLDI_ENABLE;

	switch (oldi->link_type) {
	case OLDI_MODE_SINGLE_LINK:
		/* All configuration is done for this mode.  */
		break;

	case OLDI_MODE_CLONE_SINGLE_LINK:
		oldi_cfg |= OLDI_CLONE_MODE;
		break;

	case OLDI_MODE_DUAL_LINK:
		/* data-mapping field also indicates dual-link mode */
		oldi_cfg |= BIT(3);
		oldi_cfg |= OLDI_DUALMODESYNC;
		break;

	default:
		dev_err(oldi->dev, "OLDI%u: Unsupported mode.\n",
			oldi->oldi_instance);
		return -EINVAL;
	}

	ret = tidss_configure_oldi(oldi->tidss, oldi->parent_vp, oldi_cfg);
	if (ret == -ETIMEDOUT)
		dev_warn(oldi->dev, "OLDI%u: timeout waiting for OLDI reset done.\n",
			 oldi->oldi_instance);

	return ret;
}

static int tidss_oldi_atomic_check(struct drm_bridge *bridge,
				   struct drm_bridge_state *bridge_state,
				   struct drm_crtc_state *crtc_state,
				   struct drm_connector_state *conn_state)
{
	bridge_state->input_bus_cfg.flags &=
		~(DRM_BUS_FLAG_PIXDATA_SAMPLE_NEGEDGE |
		  DRM_BUS_FLAG_SYNC_SAMPLE_NEGEDGE);

	bridge_state->input_bus_cfg.flags |=
		DRM_BUS_FLAG_PIXDATA_SAMPLE_POSEDGE |
		DRM_BUS_FLAG_SYNC_SAMPLE_POSEDGE;

	return 0;
}

static void tidss_oldi_atomic_pre_enable(struct drm_bridge *bridge,
					 struct drm_atomic_commit *state)
{
	struct tidss_oldi *oldi = drm_bridge_to_tidss_oldi(bridge);
	struct drm_connector *connector;
	struct drm_connector_state *conn_state;
	struct drm_crtc_state *crtc_state;
	struct drm_display_mode *mode;
	struct drm_bridge_state *bridge_state;

	if (oldi->link_type == OLDI_MODE_SECONDARY_CLONE_SINGLE_LINK)
		return;

	WARN_ON(pm_runtime_get_sync(oldi->dev) < 0);

	connector = drm_atomic_get_new_connector_for_encoder(state,
							     bridge->encoder);
	if (WARN_ON(!connector))
		return;

	conn_state = drm_atomic_get_new_connector_state(state, connector);
	if (WARN_ON(!conn_state))
		return;

	crtc_state = drm_atomic_get_new_crtc_state(state, conn_state->crtc);
	if (WARN_ON(!crtc_state))
		return;

	bridge_state = drm_atomic_get_new_bridge_state(state, bridge);
	if (WARN_ON(!bridge_state))
		return;

	mode = &crtc_state->adjusted_mode;

	/* Configure the OLDI params*/
	tidss_oldi_config(oldi, bridge_state);

	/* Set the OLDI serial clock (7 times the pixel clock) */
	tidss_oldi_set_serial_clk(oldi, mode->clock * 7 * 1000);

	/* Enable OLDI IO power */
	tidss_oldi_tx_power(oldi, true);
}

static void tidss_oldi_atomic_post_disable(struct drm_bridge *bridge,
					   struct drm_atomic_commit *state)
{
	struct tidss_oldi *oldi = drm_bridge_to_tidss_oldi(bridge);

	if (oldi->link_type == OLDI_MODE_SECONDARY_CLONE_SINGLE_LINK)
		return;

	/* Disable OLDI IO power */
	tidss_oldi_tx_power(oldi, false);

	/* Set the OLDI serial clock to IDLE Frequency */
	tidss_oldi_set_serial_clk(oldi, OLDI_IDLE_CLK_HZ);

	/* Clear OLDI Config */
	tidss_disable_oldi(oldi->tidss, oldi->parent_vp);

	pm_runtime_put(oldi->dev);
}

#define MAX_INPUT_SEL_FORMATS	1

static u32 *tidss_oldi_atomic_get_input_bus_fmts(struct drm_bridge *bridge,
						 struct drm_bridge_state *bridge_state,
						 struct drm_crtc_state *crtc_state,
						 struct drm_connector_state *conn_state,
						 u32 output_fmt,
						 unsigned int *num_input_fmts)
{
	struct tidss_oldi *oldi = drm_bridge_to_tidss_oldi(bridge);
	u32 *input_fmts;
	int i;

	*num_input_fmts = 0;

	for (i = 0; i < ARRAY_SIZE(oldi_bus_formats); i++)
		if (oldi_bus_formats[i].bus_fmt == output_fmt)
			break;

	if (i == ARRAY_SIZE(oldi_bus_formats))
		return NULL;

	input_fmts = kzalloc_objs(*input_fmts, MAX_INPUT_SEL_FORMATS);
	if (!input_fmts)
		return NULL;

	*num_input_fmts = 1;
	input_fmts[0] = oldi_bus_formats[i].input_bus_fmt;
	oldi->bus_format = &oldi_bus_formats[i];

	return input_fmts;
}

static enum drm_mode_status
tidss_oldi_mode_valid(struct drm_bridge *bridge,
		      const struct drm_display_info *info,
		      const struct drm_display_mode *mode)
{
	struct tidss_oldi *oldi = drm_bridge_to_tidss_oldi(bridge);
	unsigned long round_clock;

	round_clock = clk_round_rate(oldi->serial, mode->clock * 7 * 1000);
	/*
	 * To keep the check consistent with dispc_vp_set_clk_rate(),
	 * we use the same 5% check here.
	 */
	if (dispc_pclk_diff(mode->clock * 7 * 1000, round_clock) > 5)
		return MODE_CLOCK_RANGE;

	return MODE_OK;
}

static const struct drm_bridge_funcs tidss_oldi_bridge_funcs = {
	.attach = tidss_oldi_bridge_attach,
	.atomic_check = tidss_oldi_atomic_check,
	.atomic_pre_enable = tidss_oldi_atomic_pre_enable,
	.atomic_post_disable = tidss_oldi_atomic_post_disable,
	.atomic_get_input_bus_fmts = tidss_oldi_atomic_get_input_bus_fmts,
	.atomic_duplicate_state = drm_atomic_helper_bridge_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_bridge_destroy_state,
	.atomic_create_state = drm_atomic_helper_bridge_create_state,
	.mode_valid = tidss_oldi_mode_valid,
};

static int get_oldi_mode(struct device_node *oldi_tx, int *companion_instance)
{
	u32 companion_reg;
	bool secondary_oldi = false;
	int pixel_order;

	/*
	 * Find if the OLDI is paired with another OLDI for combined OLDI
	 * operation (dual-link or clone).
	 */
	struct device_node *companion __free(device_node) =
		of_parse_phandle(oldi_tx, "ti,companion-oldi", 0);
	if (!companion)
		/*
		 * The OLDI TX does not have a companion, nor is it a
		 * secondary OLDI. It will operate independently.
		 */
		return OLDI_MODE_SINGLE_LINK;

	if (of_property_read_u32(companion, "reg", &companion_reg))
		return OLDI_MODE_UNSUPPORTED;

	if (companion_reg > (TIDSS_MAX_OLDI_TXES - 1))
		/* Invalid companion OLDI reg value. */
		return OLDI_MODE_UNSUPPORTED;

	*companion_instance = (int)companion_reg;

	if (of_property_read_bool(oldi_tx, "ti,secondary-oldi"))
		secondary_oldi = true;

	/*
	 * We need to work out if the sink is expecting us to function in
	 * dual-link mode. We do this by looking at the DT port nodes, the
	 * OLDI TX ports are connected to. If they are marked as expecting
	 * even pixels and odd pixels, then we need to enable dual-link.
	 */
	struct device_node *port0 __free(device_node) =
		of_graph_get_port_by_id(oldi_tx, 1);
	struct device_node *port1 __free(device_node) =
		of_graph_get_port_by_id(companion, 1);
	pixel_order = drm_of_lvds_get_dual_link_pixel_order(port0, port1);

	switch (pixel_order) {
	case -EINVAL:
		/*
		 * The dual-link properties were not found in at least
		 * one of the sink nodes. Since 2 OLDI ports are present
		 * in the DT, it can be safely assumed that the required
		 * configuration is Clone Mode.
		 */
		return (secondary_oldi ? OLDI_MODE_SECONDARY_CLONE_SINGLE_LINK :
					 OLDI_MODE_CLONE_SINGLE_LINK);

	case DRM_LVDS_DUAL_LINK_ODD_EVEN_PIXELS:
		/*
		 * Primary OLDI can only support "ODD" pixels. So, from its
		 * perspective, the pixel order has to be ODD-EVEN.
		 */
		return (secondary_oldi ? OLDI_MODE_UNSUPPORTED :
					 OLDI_MODE_DUAL_LINK);

	case DRM_LVDS_DUAL_LINK_EVEN_ODD_PIXELS:
		/*
		 * Secondary OLDI can only support "EVEN" pixels. So, from its
		 * perspective, the pixel order has to be EVEN-ODD.
		 */
		return (secondary_oldi ? OLDI_MODE_SECONDARY_DUAL_LINK :
					 OLDI_MODE_UNSUPPORTED);

	default:
		return OLDI_MODE_UNSUPPORTED;
	}
}

static int get_parent_dss_vp(struct device_node *oldi_tx, u32 *parent_vp)
{
	u32 vp;
	int ret;

	struct device_node *ep __free(device_node) =
		of_graph_get_endpoint_by_regs(oldi_tx, OLDI_INPUT_PORT, -1);
	if (!ep)
		return -ENODEV;

	struct device_node *dss_port __free(device_node) =
		of_graph_get_remote_port(ep);
	if (!dss_port)
		return -ENODEV;

	ret = of_property_read_u32(dss_port, "reg", &vp);
	if (ret)
		return ret;

	if (parent_vp)
		*parent_vp = vp;

	return 0;
}

static int tidss_oldi_component_bind(struct device *dev,
				     struct device *tidss_dev, void *data)
{
	struct tidss_oldi *oldi = dev_get_drvdata(dev);
	struct tidss_device *tidss = data;

	if (!oldi)
		return 0;

	oldi->tidss = tidss;
	tidss->is_ext_vp_clk[oldi->parent_vp] = true;

	return 0;
}

static void tidss_oldi_component_unbind(struct device *dev,
					struct device *tidss_dev, void *data)
{
	struct tidss_oldi *oldi = dev_get_drvdata(dev);
	struct tidss_device *tidss = data;

	if (!oldi)
		return;

	tidss->is_ext_vp_clk[oldi->parent_vp] = false;
	oldi->tidss = NULL;
}

static const struct component_ops tidss_oldi_component_ops = {
	.bind = tidss_oldi_component_bind,
	.unbind = tidss_oldi_component_unbind,
};

static void tidss_oldi_unlink_companion(void *data)
{
	struct tidss_oldi *oldi = data;

	device_link_remove(oldi->dev, oldi->companion_dev);
	put_device(oldi->companion_dev);
}

/*
 * Add a device link from the primary OLDI TX of a dual link to its
 * companion, so that the runtime PM of the primary also resumes the
 * companion.
 */
static int tidss_oldi_link_companion(struct tidss_oldi *oldi)
{
	struct device *dev = oldi->dev;
	struct device *companion_dev;

	struct device_node *companion __free(device_node) =
		of_parse_phandle(dev->of_node, "ti,companion-oldi", 0);
	companion_dev = device_find_child(dev->parent, companion,
					  device_match_of_node);

	if (!companion_dev)
		return dev_err_probe(dev, -EINVAL,
				     "OLDI%u: Companion OLDI not found.\n",
				     oldi->oldi_instance);

	if (!device_link_add(dev, companion_dev,
			     DL_FLAG_STATELESS | DL_FLAG_PM_RUNTIME)) {
		put_device(companion_dev);
		return dev_err_probe(dev, -EINVAL,
				     "OLDI%u: Failed to link the companion OLDI.\n",
				     oldi->oldi_instance);
	}

	oldi->companion_dev = companion_dev;

	return devm_add_action_or_reset(dev, tidss_oldi_unlink_companion, oldi);
}

static int tidss_oldi_probe(struct auxiliary_device *auxdev,
			    const struct auxiliary_device_id *id)
{
	struct device *dev = &auxdev->dev;
	struct device_node *oldi_tx = dev->of_node;
	struct tidss_oldi *oldi;
	struct drm_bridge *bridge;
	u32 parent_vp, oldi_instance;
	int companion_instance = -1;
	enum tidss_oldi_link_type link_type = OLDI_MODE_UNSUPPORTED;
	int ret;

	ret = get_parent_dss_vp(oldi_tx, &parent_vp);
	if (ret)
		return ret;

	ret = of_property_read_u32(oldi_tx, "reg", &oldi_instance);
	if (ret)
		return ret;

	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	link_type = get_oldi_mode(oldi_tx, &companion_instance);
	if (link_type == OLDI_MODE_UNSUPPORTED) {
		ret = dev_err_probe(dev, -EINVAL,
				    "OLDI%u: Unsupported OLDI connection.\n",
				    oldi_instance);
		return ret;
	} else if ((link_type == OLDI_MODE_SECONDARY_CLONE_SINGLE_LINK) ||
		   (link_type == OLDI_MODE_CLONE_SINGLE_LINK)) {
		/*
		 * The OLDI driver cannot support OLDI clone mode
		 * properly at present.
		 * The clone mode requires 2 working encoder-bridge
		 * pipelines, generating from the same crtc. The DRM
		 * framework does not support this at present. If
		 * there were to be, say, 2 OLDI sink bridges each
		 * connected to an OLDI TXes, they couldn't both be
		 * supported simultaneously.
		 * This driver still has some code pertaining to OLDI
		 * clone mode configuration in DSS hardware for future,
		 * when there is a better infrastructure in the DRM
		 * framework to support 2 encoder-bridge pipelines
		 * simultaneously.
		 * Till that time, this driver shall error out if it
		 * detects a clone mode configuration.
		 */
		ret = dev_err_probe(dev, -EOPNOTSUPP,
				    "The OLDI driver does not support Clone Mode at present.\n");
		return ret;
	} else if (link_type == OLDI_MODE_SECONDARY_DUAL_LINK) {
		/*
		 * This is the secondary OLDI node, which serves as a
		 * companion to the primary OLDI, when it is configured
		 * for the dual-link mode. Since the primary OLDI will
		 * be a part of bridge chain, no need to put this one
		 * too. The device is still a component, so that the
		 * DSS binds only after all OLDI TX devices probe.
		 */
		return component_add(dev, &tidss_oldi_component_ops);
	}

	/*
	 * Now that it's confirmed that OLDI is connected with DSS,
	 * let's continue getting the OLDI sinks ahead and other OLDI
	 * properties.
	 */
	bridge = of_drm_get_bridge_by_endpoint(oldi_tx, OLDI_OUTPUT_PORT, 0);
	if (IS_ERR(bridge)) {
		/*
		 * Either there was no OLDI sink in the devicetree, or
		 * the OLDI sink has not been added yet. In any case,
		 * return.
		 * We don't want to have an OLDI node connected to DSS
		 * but not to any sink.
		 */
		ret = dev_err_probe(dev, PTR_ERR(bridge),
				    "no panel/bridge for OLDI%u.\n",
				    oldi_instance);
		return ret;
	}

	oldi = devm_drm_bridge_alloc(dev, struct tidss_oldi, bridge,
				     &tidss_oldi_bridge_funcs);
	if (IS_ERR(oldi)) {
		drm_bridge_put(bridge);
		return PTR_ERR(oldi);
	}

	oldi->bridge.next_bridge = bridge;
	oldi->parent_vp = parent_vp;
	oldi->oldi_instance = oldi_instance;
	oldi->companion_instance = companion_instance;
	oldi->link_type = link_type;
	oldi->dev = dev;

	if (link_type == OLDI_MODE_DUAL_LINK) {
		ret = tidss_oldi_link_companion(oldi);
		if (ret)
			return ret;
	}

	/*
	 * Only the primary OLDI needs to reference the io-ctrl system
	 * registers, and the serial clock.
	 * We don't require a check for secondary OLDI in dual-link mode
	 * because the driver will not create a drm_bridge instance.
	 * But the driver will need to create a drm_bridge instance,
	 * for secondary OLDI in clone mode (once it is supported).
	 */
	if (link_type != OLDI_MODE_SECONDARY_CLONE_SINGLE_LINK) {
		oldi->io_ctrl = syscon_regmap_lookup_by_phandle(oldi_tx,
								"ti,oldi-io-ctrl");
		if (IS_ERR(oldi->io_ctrl)) {
			ret = dev_err_probe(oldi->dev, PTR_ERR(oldi->io_ctrl),
					    "OLDI%u: syscon_regmap_lookup_by_phandle failed.\n",
					    oldi_instance);
			return ret;
		}

		oldi->serial = devm_clk_get(dev, "serial");
		if (IS_ERR(oldi->serial)) {
			ret = dev_err_probe(oldi->dev, PTR_ERR(oldi->serial),
					    "OLDI%u: Failed to get serial clock.\n",
					    oldi_instance);
			return ret;
		}
	}

	/* Register the bridge. */
	oldi->bridge.of_node = oldi_tx;
	oldi->bridge.driver_private = oldi;

	ret = devm_drm_bridge_add(dev, &oldi->bridge);
	if (ret)
		return ret;

	auxiliary_set_drvdata(auxdev, oldi);

	return component_add(dev, &tidss_oldi_component_ops);
}

static void tidss_oldi_remove(struct auxiliary_device *auxdev)
{
	component_del(&auxdev->dev, &tidss_oldi_component_ops);
}

static const struct auxiliary_device_id tidss_oldi_id_table[] = {
	{ .name = KBUILD_MODNAME ".oldi" },
	{ }
};

static struct auxiliary_driver tidss_oldi_driver = {
	.name = "oldi",
	.probe = tidss_oldi_probe,
	.remove = tidss_oldi_remove,
	.id_table = tidss_oldi_id_table,
	.driver = {
		.suppress_bind_attrs = true,
	},
};

int tidss_oldi_register_driver(void)
{
	return auxiliary_driver_register(&tidss_oldi_driver);
}

void tidss_oldi_unregister_driver(void)
{
	auxiliary_driver_unregister(&tidss_oldi_driver);
}

/*
 * The auxiliary device IDs are not the OLDI TX instance numbers, as the
 * OLDI TX nodes of two DSS instances can have the same instance number.
 */
static DEFINE_IDA(tidss_oldi_ida);

static void tidss_oldi_device_release(struct device *dev)
{
	struct auxiliary_device *auxdev = to_auxiliary_dev(dev);

	ida_free(&tidss_oldi_ida, auxdev->id);
	of_node_put(dev->of_node);
	kfree(auxdev);
}

static int tidss_oldi_create_device(struct device *tidss_dev,
				    struct device_node *oldi_tx)
{
	struct auxiliary_device *auxdev;
	int ret;

	auxdev = kzalloc_obj(*auxdev);
	if (!auxdev)
		return -ENOMEM;

	ret = ida_alloc(&tidss_oldi_ida, GFP_KERNEL);
	if (ret < 0) {
		kfree(auxdev);
		return ret;
	}

	auxdev->name = "oldi";
	auxdev->id = ret;
	auxdev->dev.parent = tidss_dev;
	auxdev->dev.release = tidss_oldi_device_release;

	ret = auxiliary_device_init(auxdev);
	if (ret) {
		ida_free(&tidss_oldi_ida, auxdev->id);
		kfree(auxdev);
		return ret;
	}

	device_set_node(&auxdev->dev, of_fwnode_handle(of_node_get(oldi_tx)));

	ret = auxiliary_device_add(auxdev);
	if (ret) {
		auxiliary_device_uninit(auxdev);
		return ret;
	}

	return devm_add_action_or_reset(tidss_dev, auxiliary_device_destroy,
					auxdev);
}

int tidss_oldi_add_component_matches(struct device *tidss_dev,
				     struct component_match **match)
{
	int ret;

	struct device_node *oldi_parent __free(device_node) =
		of_get_child_by_name(tidss_dev->of_node, "oldi-transmitters");
	if (!oldi_parent)
		return 0;

	for_each_available_child_of_node_scoped(oldi_parent, child) {
		ret = get_parent_dss_vp(child, NULL);
		if (ret == -ENODEV)
			continue;
		if (ret)
			return ret;

		component_match_add_release(tidss_dev, match,
					    component_release_of,
					    component_compare_of,
					    of_node_get(child));

		if (IS_ERR(*match)) {
			of_node_put(child);
			return PTR_ERR(*match);
		}
	}

	return 0;
}

/*
 * Create an auxiliary device for each OLDI TX that connects to the DSS.
 * The devices are destroyed via devm when tidss unbinds.
 */
int tidss_oldi_create_devices(struct device *tidss_dev)
{
	int ret;

	struct device_node *oldi_parent __free(device_node) =
		of_get_child_by_name(tidss_dev->of_node, "oldi-transmitters");
	if (!oldi_parent)
		return 0;

	/*
	 * Create the devices of the secondary OLDI TXes first. The probe of
	 * a primary OLDI TX then finds the device of its companion.
	 */
	for (int pass = 0; pass < 2; pass++) {
		bool create_secondaries = pass == 0;

		for_each_available_child_of_node_scoped(oldi_parent, child) {
			bool secondary;

			ret = get_parent_dss_vp(child, NULL);
			if (ret == -ENODEV)
				continue;
			if (ret)
				return ret;

			secondary = of_property_read_bool(child,
							  "ti,secondary-oldi");
			if (secondary != create_secondaries)
				continue;

			ret = tidss_oldi_create_device(tidss_dev, child);
			if (ret)
				return ret;
		}
	}

	return 0;
}
