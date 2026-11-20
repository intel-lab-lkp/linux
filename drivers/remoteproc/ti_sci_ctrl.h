/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Texas Instruments TI-SCI Processor and Device Controller Helper Functions
 *
 * Copyright (C) 2018-2026 Texas Instruments Incorporated - https://www.ti.com/
 *	Suman Anna <s-anna@ti.com>
 */

#ifndef REMOTEPROC_TI_SCI_CTRL_H
#define REMOTEPROC_TI_SCI_CTRL_H

#include <linux/of.h>
#include <linux/soc/ti/ti_sci_protocol.h>

/**
 * struct ti_sci_ctrl - structure representing a remoteproc control client
 * @sci: cached TI-SCI protocol handle
 * @dev: cached client device pointer
 * @dev_ops: cached TI-SCI device ops
 * @proc_ops: cached TI-SCI proc ops
 * @dev_id: TI-SCI device id for the consumer remoteproc device
 * @proc_id: processor id for the consumer remoteproc device
 * @host_id: host id to pass the control over for this consumer remoteproc
 *	     device
 */
struct ti_sci_ctrl {
	const struct ti_sci_handle *sci;
	struct device *dev;
	const struct ti_sci_dev_ops *dev_ops;
	const struct ti_sci_proc_ops *proc_ops;
	u32 dev_id;
	u8 proc_id;
	u8 host_id;
};

static inline
struct ti_sci_ctrl *ti_sci_ctrl_of_get(struct device *dev,
				       const struct ti_sci_handle *sci)
{
	struct ti_sci_ctrl *tsc;
	u32 proc_ids[2];
	int ret;

	tsc = devm_kzalloc(dev, sizeof(*tsc), GFP_KERNEL);
	if (!tsc)
		return ERR_PTR(-ENOMEM);

	ret = of_property_read_u32(dev_of_node(dev), "ti,sci-dev-id",
				   &tsc->dev_id);
	if (ret < 0)
		return ERR_PTR(ret);

	ret = of_property_read_u32_array(dev_of_node(dev), "ti,sci-proc-ids",
					 proc_ids, 2);
	if (ret < 0)
		return ERR_PTR(ret);

	tsc->dev = dev;
	tsc->sci = sci;
	tsc->dev_ops = &sci->ops.dev_ops;
	tsc->proc_ops = &sci->ops.proc_ops;
	tsc->proc_id = proc_ids[0];
	tsc->host_id = proc_ids[1];

	return tsc;
}

/* Power-management helper functions */
static inline int ti_sci_ctrl_dev_is_on(struct ti_sci_ctrl *tsc, bool *r_state,
					bool *c_state)
{
	int ret;

	ret = tsc->dev_ops->is_on(tsc->sci, tsc->dev_id, r_state, c_state);
	if (ret)
		dev_err(tsc->dev, "ti-sci device is_on failed: %d\n", ret);

	return ret;
}

/* Request power on to rproc */
static inline int ti_sci_ctrl_dev_get_device(struct ti_sci_ctrl *tsc)
{
	int ret;

	ret = tsc->dev_ops->get_device(tsc->sci, tsc->dev_id);
	if (ret)
		dev_err(tsc->dev, "ti-sci device get failed: %d\n", ret);

	return ret;
}

/* Request power off to a rproc */
static inline int ti_sci_ctrl_dev_put_device(struct ti_sci_ctrl *tsc)
{
	int ret;

	ret = tsc->dev_ops->put_device(tsc->sci, tsc->dev_id);
	if (ret)
		dev_err(tsc->dev, "ti-sci device put failed: %d\n", ret);

	return ret;
}

/* Processor control helper functions */
static inline int ti_sci_ctrl_proc_request(struct ti_sci_ctrl *tsc)
{
	int ret;

	ret = tsc->proc_ops->request(tsc->sci, tsc->proc_id);
	if (ret)
		dev_err(tsc->dev, "ti-sci processor request failed: %d\n",
			ret);
	return ret;
}

static inline int ti_sci_ctrl_proc_release(struct ti_sci_ctrl *tsc)
{
	int ret;

	ret = tsc->proc_ops->release(tsc->sci, tsc->proc_id);
	if (ret)
		dev_err(tsc->dev, "ti-sci processor release failed: %d\n",
			ret);
	return ret;
}

static inline int ti_sci_ctrl_proc_handover(struct ti_sci_ctrl *tsc)
{
	int ret;

	ret = tsc->proc_ops->handover(tsc->sci, tsc->proc_id, tsc->host_id);
	if (ret)
		dev_err(tsc->dev, "ti-sci processor handover of %d to %d failed: %d\n",
			tsc->proc_id, tsc->host_id, ret);

	return ret;
}

static inline int ti_sci_ctrl_proc_set_config(struct ti_sci_ctrl *tsc,
					      u64 boot_vector,
					 u32 cfg_set, u32 cfg_clr)
{
	int ret;

	ret = tsc->proc_ops->set_config(tsc->sci, tsc->proc_id, boot_vector,
					cfg_set, cfg_clr);
	if (ret)
		dev_err(tsc->dev, "ti-sci processor set_config failed: %d\n",
			ret);

	return ret;
}

static inline int ti_sci_ctrl_proc_set_control(struct ti_sci_ctrl *tsc,
					       u32 ctrl_set, u32 ctrl_clr)
{
	int ret;

	ret = tsc->proc_ops->set_control(tsc->sci, tsc->proc_id, ctrl_set,
					 ctrl_clr);
	if (ret)
		dev_err(tsc->dev, "ti-sci processor set_control failed: %d\n",
			ret);

	return ret;
}

static inline int ti_sci_ctrl_proc_get_status(struct ti_sci_ctrl *tsc,
					      u64 *boot_vector, u32 *cfg_flags,
					 u32 *ctrl_flags, u32 *status_flags)
{
	int ret;

	ret = tsc->proc_ops->get_status(tsc->sci, tsc->proc_id, boot_vector,
					cfg_flags, ctrl_flags, status_flags);
	if (ret)
		dev_err(tsc->dev, "ti-sci processor get_status failed: %d\n",
			ret);

	return ret;
}

#endif /* REMOTEPROC_TI_SCI_CTRL_H */
