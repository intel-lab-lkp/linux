// SPDX-License-Identifier: GPL-2.0
/* USB High Speed connector multiplexer: one role switch per connector port. */

#include <linux/device.h>
#include <linux/err.h>
#include <linux/mutex.h>
#include <linux/mux/consumer.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/spinlock.h>
#include <linux/usb/role.h>

#define USB_HS_MUX_PORTS	2
#define USB_HS_MUX_CTRL_PORT	2

struct usb_hs_mux;

struct usb_hs_mux_port {
	struct usb_hs_mux	*parent;
	struct usb_role_switch	*sw;
	struct fwnode_handle	*fwnode;
	unsigned int		state;
	enum usb_role		role;
	u64			seq;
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
	enum usb_role		ctrl_role;

	struct usb_hs_mux_port	ports[USB_HS_MUX_PORTS];
	int			desired_port;
	int			active_port;
	u64			seq;
};

static int usb_hs_mux_pick(struct usb_hs_mux *mux)
{
	int sel = -1;
	int i;

	/* The port that went active first (smallest seq) keeps the mux. */
	for (i = 0; i < USB_HS_MUX_PORTS; i++) {
		if (mux->ports[i].role == USB_ROLE_NONE)
			continue;
		if (sel < 0 || mux->ports[i].seq < mux->ports[sel].seq)
			sel = i;
	}

	return sel < 0 ? mux->desired_port : sel;
}

static void usb_hs_mux_rollback(struct usb_hs_mux *mux,
				struct usb_hs_mux_port *port,
				enum usb_role old_role, u64 old_seq,
				int old_desired, int old_active)
{
	unsigned long flags;

	if (mux->active_port != old_active) {
		if (mux->active_port >= 0)
			mux_control_deselect(mux->mux);
		mux->active_port = -1;
		if (old_active >= 0 &&
		    !mux_control_select(mux->mux,
					mux->ports[old_active].state))
			mux->active_port = old_active;
	}

	spin_lock_irqsave(&mux->state_lock, flags);
	port->role = old_role;
	port->seq = old_seq;
	mux->desired_port = old_desired;
	spin_unlock_irqrestore(&mux->state_lock, flags);
}

static int usb_hs_mux_set_role(struct usb_role_switch *sw, enum usb_role role)
{
	struct usb_hs_mux_port *port = usb_role_switch_get_drvdata(sw);
	struct usb_hs_mux *mux = port->parent;
	unsigned long flags;
	enum usb_role old_role, selected_role;
	u64 old_seq;
	int old_desired, old_active;
	int selected;
	int ret;

	if (role > USB_ROLE_DEVICE)
		return -EINVAL;

	/* Pairs the mux move with the controller role change below. */
	mutex_lock(&mux->lock);

	if (!mux->ready) {
		mutex_unlock(&mux->lock);
		return -ENODEV;
	}

	spin_lock_irqsave(&mux->state_lock, flags);
	old_role = port->role;
	old_seq = port->seq;
	if (port->role == USB_ROLE_NONE && role != USB_ROLE_NONE)
		port->seq = ++mux->seq;
	port->role = role;
	selected = usb_hs_mux_pick(mux);
	selected_role = mux->ports[selected].role;
	old_desired = mux->desired_port;
	mux->desired_port = selected;
	spin_unlock_irqrestore(&mux->state_lock, flags);

	/* Move the data path before the role so a new role sees its connector. */
	old_active = mux->active_port;
	if (selected != mux->active_port) {
		if (mux->active_port >= 0)
			mux_control_deselect(mux->mux);
		mux->active_port = -1;

		ret = mux_control_select(mux->mux, mux->ports[selected].state);
		if (ret) {
			dev_err_ratelimited(mux->dev,
					    "failed to select connector %d: %d\n",
					    selected, ret);
			usb_hs_mux_rollback(mux, port, old_role, old_seq,
					    old_desired, old_active);
			mutex_unlock(&mux->lock);
			return ret;
		}
		mux->active_port = selected;
	}

	/* A same-role move only flips the mux, not the controller. */
	if (selected_role != mux->ctrl_role) {
		ret = usb_role_switch_set_role(mux->ctrl_sw, selected_role);
		if (ret) {
			dev_err_ratelimited(mux->dev,
					    "controller role switch failed: %d\n",
					    ret);
			usb_hs_mux_rollback(mux, port, old_role, old_seq,
					    old_desired, old_active);
			mutex_unlock(&mux->lock);
			return ret;
		}
		mux->ctrl_role = selected_role;
	}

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
	bool was_ready;
	int i;

	mutex_lock(&mux->lock);
	was_ready = mux->ready;
	mux->ready = false;
	mutex_unlock(&mux->lock);

	for (i = 0; i < USB_HS_MUX_PORTS; i++) {
		if (mux->ports[i].sw)
			usb_role_switch_unregister(mux->ports[i].sw);
		mux->ports[i].sw = NULL;
	}

	if (mux->ctrl_sw) {
		mutex_lock(&mux->lock);
		/* Only reset a controller role this driver took over. */
		if (was_ready && mux->ctrl_role != USB_ROLE_NONE) {
			usb_role_switch_set_role(mux->ctrl_sw, USB_ROLE_NONE);
			mux->ctrl_role = USB_ROLE_NONE;
		}
		mutex_unlock(&mux->lock);
		usb_role_switch_put(mux->ctrl_sw);
		mux->ctrl_sw = NULL;
	}

	if (mux->active_port >= 0) {
		mux_control_deselect(mux->mux);
		mux->active_port = -1;
	}

	for (i = 0; i < USB_HS_MUX_PORTS; i++) {
		fwnode_handle_put(mux->ports[i].fwnode);
		mux->ports[i].fwnode = NULL;
	}
}

static int usb_hs_mux_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct usb_hs_mux *mux;
	struct fwnode_handle *ctrl = NULL, *ep, *port;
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
	mux->ctrl_role = USB_ROLE_NONE;
	mutex_init(&mux->lock);
	spin_lock_init(&mux->state_lock);

	mux->mux = devm_mux_control_get(dev, NULL);
	if (IS_ERR(mux->mux))
		return dev_err_probe(dev, PTR_ERR(mux->mux),
				     "failed to get mux controller\n");

	if (mux_control_states(mux->mux) < USB_HS_MUX_PORTS)
		return dev_err_probe(dev, -EINVAL,
				     "mux controller has %u states, need %d\n",
				     mux_control_states(mux->mux),
				     USB_HS_MUX_PORTS);

	ret = devm_add_action_or_reset(dev, usb_hs_mux_cleanup, mux);
	if (ret)
		return ret;

	ret = 0;
	fwnode_graph_for_each_endpoint(dev_fwnode(dev), ep) {
		port = fwnode_get_parent(ep);
		if (!port || fwnode_property_read_u32(port, "reg", &state)) {
			fwnode_handle_put(port);
			ret = -EINVAL;
			break;
		}

		if (state == USB_HS_MUX_CTRL_PORT) {
			fwnode_handle_put(port);
			if (ctrl) {
				ret = -EINVAL;
				break;
			}
			ctrl = fwnode_graph_get_remote_port_parent(ep);
			if (!ctrl)
				ret = -EINVAL;
			if (ret)
				break;
		} else if (state < USB_HS_MUX_PORTS) {
			if (mux->ports[state].fwnode) {
				fwnode_handle_put(port);
				ret = -EINVAL;
				break;
			}
			mux->ports[state].fwnode = port;
			mux->ports[state].state = state;
			mux->ports[state].parent = mux;
			mux->ports[state].role = USB_ROLE_NONE;
		} else {
			fwnode_handle_put(port);
			ret = -EINVAL;
			break;
		}
	}
	if (ret) {
		fwnode_handle_put(ep);
		goto err;
	}

	if (!ctrl) {
		ret = -EINVAL;
		goto err;
	}

	for (i = 0; i < USB_HS_MUX_PORTS; i++) {
		if (!mux->ports[i].fwnode) {
			ret = -EINVAL;
			goto err;
		}
	}

	if (!fwnode_device_is_available(ctrl)) {
		fwnode_handle_put(ctrl);
		return dev_err_probe(dev, -ENODEV, "USB controller is disabled\n");
	}

	mux->ctrl_sw = usb_role_switch_find_by_fwnode(ctrl);
	fwnode_handle_put(ctrl);
	ctrl = NULL;
	if (!mux->ctrl_sw)
		return dev_err_probe(dev, -EPROBE_DEFER,
				     "USB controller role switch not registered yet\n");

	/* Match the role the controller is already running. */
	mux->ctrl_role = usb_role_switch_get_role(mux->ctrl_sw);

	/* Hold the lock so a found switch cannot call in before both are ready. */
	mutex_lock(&mux->lock);

	for (i = 0; i < USB_HS_MUX_PORTS; i++) {
		snprintf(name, sizeof(name), "%s-port%d", dev_name(dev), i);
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

	/* Mux state cannot be read back, so start on connector 0. */
	ret = mux_control_select(mux->mux, 0);
	if (ret) {
		mutex_unlock(&mux->lock);
		return dev_err_probe(dev, ret,
				     "failed to select initial connector\n");
	}
	mux->active_port = 0;

	mux->ready = true;
	mutex_unlock(&mux->lock);

	return 0;

err:
	fwnode_handle_put(ctrl);
	return ret;
}

static const struct of_device_id usb_hs_mux_of_match[] = {
	{ .compatible = "usb-hs-mux" },
	{ }
};
MODULE_DEVICE_TABLE(of, usb_hs_mux_of_match);

static struct platform_driver usb_hs_mux_driver = {
	.probe = usb_hs_mux_probe,
	.driver = {
		.name = "usb-hs-mux",
		.of_match_table = usb_hs_mux_of_match,
	},
};
module_platform_driver(usb_hs_mux_driver);

MODULE_DESCRIPTION("USB High Speed connector multiplexer driver");
MODULE_LICENSE("GPL");
