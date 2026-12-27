// SPDX-License-Identifier: GPL-2.0
/*
 * USB High Speed connector multiplexer
 *
 * Two USB connectors can share one High Speed D+/D- pair when a multiplexer
 * selects which connector is connected to the controller.  This driver owns
 * the multiplexer and exposes one USB role switch per connector to the
 * connector drivers, forwarding the selected role to the USB controller's
 * existing role switch.
 *
 * The controller does not need to know about the multiplexer or the second
 * connector: it only receives role changes.
 */

#include <linux/device.h>
#include <linux/err.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/spinlock.h>
#include <linux/usb/role.h>
#include <linux/mux/consumer.h>

#define USB_HS_MUX_PORTS	2

struct usb_hs_mux;

struct usb_hs_mux_port {
	struct usb_hs_mux	*parent;
	struct usb_role_switch	*sw;
	struct fwnode_handle	*fwnode;
	unsigned int		state;
	enum usb_role		role;
	u64			seq;
	unsigned int		errors;
};

struct usb_hs_mux {
	struct device		*dev;
	struct mux_control	*mux;
	struct usb_role_switch	*ctrl_sw;

	/* Serialises role requests and mux operations. */
	struct mutex		lock;
	/* Protects the per-port role/sequence bookkeeping. */
	spinlock_t		state_lock;
	bool			ready;

	struct usb_hs_mux_port	ports[USB_HS_MUX_PORTS];
	int			desired_port;
	int			active_port;
	u64			seq;
};

static int usb_hs_mux_pick(struct usb_hs_mux *mux)
{
	int sel = -1;
	int i;

	for (i = 0; i < USB_HS_MUX_PORTS; i++) {
		if (mux->ports[i].role == USB_ROLE_NONE)
			continue;
		if (sel < 0 || mux->ports[i].seq < mux->ports[sel].seq)
			sel = i;
	}

	return sel < 0 ? mux->desired_port : sel;
}

static int usb_hs_mux_set_role(struct usb_role_switch *sw, enum usb_role role)
{
	struct usb_hs_mux_port *port = usb_role_switch_get_drvdata(sw);
	struct usb_hs_mux *mux = port->parent;
	unsigned long flags;
	enum usb_role selected_role;
	int selected;
	int ret;

	if (role > USB_ROLE_DEVICE)
		return -EINVAL;

	mutex_lock(&mux->lock);

	if (!mux->ready) {
		mutex_unlock(&mux->lock);
		return -ENODEV;
	}

	spin_lock_irqsave(&mux->state_lock, flags);
	if (port->role == USB_ROLE_NONE && role != USB_ROLE_NONE)
		port->seq = ++mux->seq;
	port->role = role;
	selected = usb_hs_mux_pick(mux);
	selected_role = selected < 0 ? USB_ROLE_NONE :
			mux->ports[selected].role;
	if (selected >= 0)
		mux->desired_port = selected;
	spin_unlock_irqrestore(&mux->state_lock, flags);

	/*
	 * Move the shared data path before handing the new role to the
	 * controller, so the instance created for the new role sees the right
	 * connector.  Deselect the old state first: the mux framework takes a
	 * lock per selection and the previously selected state is still held
	 * between switches.
	 */
	if (selected >= 0 && selected != mux->active_port) {
		if (mux->active_port >= 0)
			mux_control_deselect(mux->mux);

		ret = mux_control_select(mux->mux, mux->ports[selected].state);
		if (ret) {
			dev_err_ratelimited(mux->dev,
					    "failed to select connector %d: %d\n",
					    selected, ret);
			mux->ports[selected].errors++;
			mux->active_port = -1;
		} else {
			mux->active_port = selected;
		}
	}

	/*
	 * The controller's role switch is asynchronous but idempotent for an
	 * unchanged role: a same-role move of the data path only flips the mux
	 * and does not reinitialise the controller.
	 */
	ret = usb_role_switch_set_role(mux->ctrl_sw, selected_role);
	if (ret)
		dev_err_ratelimited(mux->dev, "controller role switch failed: %d\n",
				    ret);

	mutex_unlock(&mux->lock);

	return 0;
}

static enum usb_role usb_hs_mux_get_role(struct usb_role_switch *sw)
{
	struct usb_hs_mux_port *port = usb_role_switch_get_drvdata(sw);
	struct usb_hs_mux *mux = port->parent;
	unsigned long flags;
	enum usb_role role;

	spin_lock_irqsave(&mux->state_lock, flags);
	role = port->role;
	spin_unlock_irqrestore(&mux->state_lock, flags);

	return role;
}

static void usb_hs_mux_cleanup(void *data)
{
	struct usb_hs_mux *mux = data;
	int i;

	mutex_lock(&mux->lock);
	mux->ready = false;
	mutex_unlock(&mux->lock);

	for (i = 0; i < USB_HS_MUX_PORTS; i++) {
		if (mux->ports[i].sw)
			usb_role_switch_unregister(mux->ports[i].sw);
		mux->ports[i].sw = NULL;
		if (mux->ports[i].fwnode)
			fwnode_handle_put(mux->ports[i].fwnode);
		mux->ports[i].fwnode = NULL;
	}

	if (mux->ctrl_sw) {
		usb_role_switch_put(mux->ctrl_sw);
		mux->ctrl_sw = NULL;
	}

	if (mux->active_port >= 0) {
		mux_control_deselect(mux->mux);
		mux->active_port = -1;
	}
}

static int usb_hs_mux_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct usb_hs_mux *mux;
	struct fwnode_handle *ctrl, *ep;
	struct usb_role_switch_desc desc = {};
	char name[64];
	u32 state;
	int ret, i;

	mux = devm_kzalloc(dev, sizeof(*mux), GFP_KERNEL);
	if (!mux)
		return -ENOMEM;

	mux->dev = dev;
	mux->desired_port = 0;
	mux->active_port = -1;
	mutex_init(&mux->lock);
	spin_lock_init(&mux->state_lock);

	mux->mux = devm_mux_control_get(dev, NULL);
	if (IS_ERR(mux->mux))
		return dev_err_probe(dev, PTR_ERR(mux->mux),
				     "failed to get mux controller\n");

	if (mux_control_states(mux->mux) < USB_HS_MUX_PORTS)
		return dev_err_probe(dev, -EINVAL,
				     "mux controller has %d states, need %d\n",
				     mux_control_states(mux->mux),
				     USB_HS_MUX_PORTS);

	ctrl = fwnode_find_reference(dev_fwnode(dev), "usb-controller", 0);
	if (IS_ERR(ctrl))
		return dev_err_probe(dev, PTR_ERR(ctrl),
				     "failed to find USB controller\n");

	mux->ctrl_sw = usb_role_switch_find_by_fwnode(ctrl);
	fwnode_handle_put(ctrl);
	if (!mux->ctrl_sw)
		return -EPROBE_DEFER;

	ret = devm_add_action_or_reset(dev, usb_hs_mux_cleanup, mux);
	if (ret)
		return ret;

	fwnode_graph_for_each_endpoint(dev_fwnode(dev), ep) {
		if (!fwnode_property_present(ep, "usb-role-switch"))
			continue;

		ret = fwnode_property_read_u32(ep, "mux-state", &state);
		if (ret || state >= USB_HS_MUX_PORTS) {
			ret = -EINVAL;
			goto err;
		}
		if (mux->ports[state].fwnode) {
			ret = -EINVAL;
			goto err;
		}

		mux->ports[state].fwnode = fwnode_handle_get(ep);
		mux->ports[state].state = state;
		mux->ports[state].parent = mux;
		mux->ports[state].role = USB_ROLE_NONE;
	}

	for (i = 0; i < USB_HS_MUX_PORTS; i++) {
		if (!mux->ports[i].fwnode) {
			ret = -EINVAL;
			goto err;
		}
	}

	/*
	 * Register both switches under the same lock that serialises role
	 * requests, so a connector driver that finds one immediately cannot
	 * call into us before both ports and the initial mux state are ready.
	 */
	mutex_lock(&mux->lock);

	for (i = 0; i < USB_HS_MUX_PORTS; i++) {
		snprintf(name, sizeof(name), "%s-port%u", dev_name(dev), i);
		desc.name = name;
		desc.fwnode = mux->ports[i].fwnode;
		desc.set = usb_hs_mux_set_role;
		desc.get = usb_hs_mux_get_role;
		desc.driver_data = &mux->ports[i];
		mux->ports[i].sw = usb_role_switch_register(dev, &desc);
		if (IS_ERR(mux->ports[i].sw)) {
			ret = PTR_ERR(mux->ports[i].sw);
			mux->ports[i].sw = NULL;
			mutex_unlock(&mux->lock);
			goto err;
		}
	}

	/*
	 * Start with connector 0 selected.  The mux state cannot be read back,
	 * so the boot-time connector cannot be detected; the first role request
	 * moves the mux if it comes from the other connector.
	 */
	ret = mux_control_select(mux->mux, 0);
	if (ret) {
		dev_err(dev, "failed to select initial connector: %d\n", ret);
		mux->active_port = -1;
	} else {
		mux->active_port = 0;
	}

	mux->ready = true;
	mutex_unlock(&mux->lock);

	platform_set_drvdata(pdev, mux);

	return 0;

err:
	for (i = 0; i < USB_HS_MUX_PORTS; i++) {
		if (mux->ports[i].fwnode)
			fwnode_handle_put(mux->ports[i].fwnode);
		mux->ports[i].fwnode = NULL;
	}
	return ret;
}

static void usb_hs_mux_remove(struct platform_device *pdev)
{
	/* cleanup runs through the devm action registered in probe */
}

static const struct of_device_id usb_hs_mux_of_match[] = {
	{ .compatible = "usb-hs-mux" },
	{ }
};
MODULE_DEVICE_TABLE(of, usb_hs_mux_of_match);

static struct platform_driver usb_hs_mux_driver = {
	.probe = usb_hs_mux_probe,
	.remove = usb_hs_mux_remove,
	.driver = {
		.name = "usb-hs-mux",
		.of_match_table = usb_hs_mux_of_match,
	},
};
module_platform_driver(usb_hs_mux_driver);

MODULE_DESCRIPTION("USB High Speed connector multiplexer driver");
MODULE_LICENSE("GPL");
