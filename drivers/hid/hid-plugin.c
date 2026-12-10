// SPDX-License-Identifier: GPL-2.0+
/*
 *  HID plugin helpers
 *
 *  Copyright (c) 2026 Rong Zhang <i@rong.moe>
 */

#define pr_fmt(fmt) "hid-plugin: " fmt
#define dev_fmt pr_fmt

#include <linux/bitmap.h>
#include <linux/bug.h>
#include <linux/cleanup.h>
#include <linux/compiler.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/hid.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include "hid-plugin.h"

static const char * const hid_plugin_mod_names[NR_HID_PLUGINS] = {
#if IS_MODULE(CONFIG_HID_HAPTIC)
	[HID_PLUGIN_HAPTIC] = "hid-haptic",
#endif
};

static const struct hid_plugin __rcu *hid_plugins[NR_HID_PLUGINS];

static const struct hid_plugin *hid_plugin_try_module_get(enum hid_plugin_id id)
{
	const struct hid_plugin *plugin;

	guard(rcu)();

	plugin = rcu_dereference(hid_plugins[id]);
	if (!plugin)
		return NULL;

	/*
	 * If the module is unloading, defer the plugin without requesting the
	 * module again, so that the device can still be reprobed once the
	 * plugin module is somehow loaded by others.
	 */
	return try_module_get(plugin->owner) ? plugin : ERR_PTR(-EAGAIN);
}

static const struct hid_plugin *hid_plugin_request(struct hid_device *hdev, enum hid_plugin_id id)
{
	const struct hid_plugin *plugin;
	const char *mod_name;
	int ret;

	plugin = hid_plugin_try_module_get(id);
	if (plugin)
		return plugin;

	mod_name = hid_plugin_mod_names[id];
	if (WARN_ON(!mod_name)) /* Huh? Builtin plugins can't reach here. */
		return ERR_PTR(-ENXIO);

	ret = request_module_nowait("%s", mod_name);

	/*
	 * Errors could be transient, so always return -EAGAIN even on error.
	 * See also hid_plugin_try_module_get().
	 */
	if (ret)
		hid_warn(hdev, "Failed to request [%d]%s: %d\n", id, mod_name, ret);
	else
		hid_dbg(hdev, "Requested [%d]%s\n", id, mod_name);

	/*
	 * There is a chance that the module may have been ready due to others
	 * loading the same module at the same time or reschedule latency. Retry
	 * optimistically, otherwise defer the plugin.
	 */
	plugin = hid_plugin_try_module_get(id);

	return plugin ?: ERR_PTR(-EAGAIN);
}

void *__hid_plugin_connect(struct hid_device *hdev, enum hid_plugin_id id)
{
	const struct hid_plugin *plugin;
	void *priv;

	device_lock_assert(&hdev->dev);
	WARN_ON(hdev->io_started);

	if (WARN_ON(hdev->plugins[id]))
		return ERR_PTR(-EEXIST);

	plugin = hid_plugin_request(hdev, id);
	if (IS_ERR(plugin)) {
		hdev->plugins[id] = ERR_CAST(plugin);
		return ERR_CAST(plugin);
	}

	priv = plugin->connect(hdev);
	if (WARN_ON(!priv))
		priv = ERR_PTR(-ENOTCONN);
	if (IS_ERR(priv)) {
		module_put(plugin->owner);
		hid_warn(hdev, "Failed to connect [%d]: %pe\n", id, priv);
	} else {
		hid_dbg(hdev, "Connected [%d]\n", id);
	}

	hdev->plugins[id] = priv;
	return priv;
}
EXPORT_SYMBOL_GPL(__hid_plugin_connect);

static void hid_plugin_disconnect_with_err(struct hid_device *hdev, enum hid_plugin_id id,
					   int err, bool force)
{
	const struct hid_plugin *plugin;

	if (IS_ERR_OR_NULL(hdev->plugins[id])) {
		if (force)
			hdev->plugins[id] = ERR_PTR(err);
		return;
	}

	/*
	 * The HID device still holds the plugin's module refcount and protects
	 * our access.
	 */
	plugin = rcu_dereference_protected(hid_plugins[id], true);

	if (!force && plugin->bound(hdev, hdev->plugins[id]))
		return;

	plugin->disconnect(hdev, hdev->plugins[id]);
	hdev->plugins[id] = ERR_PTR(err);
	module_put(plugin->owner);

	hid_dbg(hdev, "Disconnected [%d]: %d\n", id, err);
}

void __hid_plugin_disconnect(struct hid_device *hdev, enum hid_plugin_id id)
{
	device_lock_assert(&hdev->dev);
	WARN_ON(hdev->io_started);

	hid_plugin_disconnect_with_err(hdev, id, -EIDRM, true);
}
EXPORT_SYMBOL_GPL(__hid_plugin_disconnect);

void __hid_plugin_prune(struct hid_device *hdev)
{
	bool io_stopped = false;
	int i;

	device_lock_assert(&hdev->dev);

	for (i = 0; i < NR_HID_PLUGINS; i++) {
		if (!IS_ERR_OR_NULL(hdev->plugins[i]))
			break;
	}

	/* Nothing to prune if no plugin is connected. */
	if (i == NR_HID_PLUGINS)
		return;

	/*
	 * Temporarily drain and disable HID input report handling to prevent
	 * ongoing or later report handling from calling hid_plugin_to_priv()
	 * and thus racing with us.
	 */
	if (hdev->io_started) {
		hid_device_io_stop(hdev);
		io_stopped = true;
	}

	for (i = 0; i < NR_HID_PLUGINS; i++)
		hid_plugin_disconnect_with_err(hdev, i, -EIDRM, false);

	if (io_stopped)
		hid_device_io_start(hdev);
}

void __hid_plugin_cleanup(struct hid_device *hdev)
{
	device_lock_assert(&hdev->dev);

	for (int i = 0; i < NR_HID_PLUGINS; i++)
		hid_plugin_disconnect_with_err(hdev, i, 0, true);
}

static unsigned long hid_plugin_reprobe_mask;
static_assert(NR_HID_PLUGINS > 0 && NR_HID_PLUGINS <= BITS_PER_LONG);

static bool hid_plugin_is_deferred(struct hid_device *hdev, unsigned long *mask)
{
	int i;

	/*
	 * Driver probe and exit may manipulate hdev->plugins. We need to wait
	 * until their values stabilize to prevent missing any deferral.
	 */
	scoped_guard(device, &hdev->dev) {
		for_each_set_bit(i, mask, NR_HID_PLUGINS) {
			void *priv = hdev->plugins[i];

			if (IS_ERR(priv) && PTR_ERR(priv) == -EAGAIN)
				return true;
		}
	}

	return false;
}

static int hid_plugin_reprobe_waiting(struct device *dev, void *data)
{
	struct hid_device *hdev = to_hid_device(dev);
	unsigned long *mask = data;
	int ret;

	if (!hid_plugin_is_deferred(hdev, mask))
		return 0;

	/*
	 * In the small window here, the device lock is dropped and the device
	 * may be reprobed due to other reasons. The rare extra reprobe should
	 * be fine as long as no deferral is missed.
	 */

	ret = device_reprobe(dev);
	hid_dbg(hdev, "Reprobed due to deferred plugin registration: %d\n", ret);

	/*
	 * Ignore errors. The device can still be used without the plugin, and
	 * a later plugin (re)registration or driver binding will retry probing.
	 */
	return 0;
}

static void hid_plugin_reprobe_worker(struct work_struct *work)
{
	unsigned long mask = xchg(&hid_plugin_reprobe_mask, 0);
	int ret, i;

	/*
	 * Rule out unregistering plugins, otherwise temporarily prohibit
	 * module unloading until we've done.
	 */
	for_each_set_bit(i, &mask, NR_HID_PLUGINS) {
		ret = IS_ERR_OR_NULL(hid_plugin_try_module_get(i));
		if (ret)
			__clear_bit(i, &mask);
	}

	if (!mask)
		return;

	ret = bus_for_each_dev(&hid_bus_type, NULL, &mask, hid_plugin_reprobe_waiting);
	if (ret)
		pr_warn("Failed to scan devices for [%*pbl] registration: %d\n",
			NR_HID_PLUGINS, &mask, ret);

	for_each_set_bit(i, &mask, NR_HID_PLUGINS) {
		/* Protected by module refcount. */
		const struct hid_plugin *plugin = rcu_dereference_protected(hid_plugins[i], true);

		module_put(plugin->owner);
	}
}

#define REPROBE_DELAY msecs_to_jiffies(200)
static DECLARE_DELAYED_WORK(hid_plugin_reprobe_dwork, hid_plugin_reprobe_worker);

int __hid_plugin_register(enum hid_plugin_id id, const struct hid_plugin *plugin)
{
	if (WARN_ON(!plugin->connect || !plugin->disconnect || !plugin->bound))
		return -EINVAL;

	/*
	 * The corresponding plugin is the only writer of hid_plugins[id], so
	 * there is no need to protect the our access during registration, as
	 * any reader in prior must have got NULL, i.e., there is nothing to
	 * protect or synchronize.
	 *
	 * However, try our best to do some sanity checks.
	 */
	if (WARN_ON(rcu_access_pointer(hid_plugins[id])))
		return -EEXIST;

	rcu_assign_pointer(hid_plugins[id], plugin);

	/* Builtin plugins are registered before driver probe. */
	if (plugin->owner) {
		/*
		 * If an HID device happens to request multiple plugins, wait
		 * for a while to hopefully merge successive reprobe requests.
		 */
		WARN_ON(test_and_set_bit(id, &hid_plugin_reprobe_mask));
		mod_delayed_work(system_dfl_wq, &hid_plugin_reprobe_dwork, REPROBE_DELAY);
	}

	pr_debug("Registered [%d]\n", id);

	return 0;
}
EXPORT_SYMBOL_GPL(__hid_plugin_register);

void __hid_plugin_unregister(enum hid_plugin_id id, const struct hid_plugin *plugin)
{
	if (WARN_ON(rcu_access_pointer(hid_plugins[id]) != plugin))
		return;

	clear_bit(id, &hid_plugin_reprobe_mask);

	rcu_assign_pointer(hid_plugins[id], NULL);
	synchronize_rcu();

	pr_debug("Unregistered [%d]\n", id);
}
EXPORT_SYMBOL_GPL(__hid_plugin_unregister);

void __hid_plugin_exit(void)
{
	disable_delayed_work_sync(&hid_plugin_reprobe_dwork);
}
