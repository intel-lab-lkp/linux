// SPDX-License-Identifier: GPL-2.0+
/*
 *  HID plugin helpers
 *
 *  Copyright (c) 2026 Rong Zhang <i@rong.moe>
 */

#define pr_fmt(fmt) "hid-plugin: " fmt
#define dev_fmt pr_fmt

#include <linux/bug.h>
#include <linux/cleanup.h>
#include <linux/compiler.h>
#include <linux/err.h>
#include <linux/hid.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>
#include <linux/types.h>

#include "hid-plugin.h"

static const char * const hid_plugin_mod_names[NR_HID_PLUGINS] = {
#if IS_MODULE(CONFIG_HID_HAPTIC)
	[HID_PLUGIN_HAPTIC] = "hid-haptic",
#endif
};

static struct hid_plugin __rcu *hid_plugins[NR_HID_PLUGINS];

static inline struct hid_plugin *hid_plugin_try_module_get(enum hid_plugin_id id)
{
	struct hid_plugin *plugin;

	guard(rcu)();

	plugin = rcu_dereference(hid_plugins[id]);
	if (!plugin)
		return NULL;

	/* Is the module unloading? */
	return try_module_get(plugin->owner) ? plugin : ERR_PTR(-ENOENT);
}

static inline struct hid_plugin *hid_plugin_request(struct hid_device *hdev, enum hid_plugin_id id)
{
	struct hid_plugin *plugin;
	const char *mod_name;
	int ret;

	plugin = hid_plugin_try_module_get(id);
	if (plugin)
		return plugin;

	mod_name = hid_plugin_mod_names[id];
	if (WARN_ON(!mod_name)) /* Huh? Builtin plugins can't reach here. */
		return ERR_PTR(-ENXIO);

	hid_dbg(hdev, "Requesting [%d] %s\n", id, mod_name);

	ret = request_module(mod_name);
	if (ret) {
		hid_warn(hdev, "Failed to request [%d] %s: %d\n", id, mod_name, ret);
		return ERR_PTR(-ENXIO); /* Don't return positive error code. */
	}

	plugin = hid_plugin_try_module_get(id);
	return plugin ?: ERR_PTR(-ENOENT);
}

void *__hid_plugin_connect(struct hid_device *hdev, enum hid_plugin_id id)
{
	struct hid_plugin *plugin;
	void *priv = NULL;

	if (WARN_ON(hdev->plugins[id]))
		return ERR_PTR(-EEXIST);

	hid_dbg(hdev, "Connecting to [%d]\n", id);

	plugin = hid_plugin_request(hdev, id);
	if (IS_ERR(plugin)) {
		hdev->plugins[id] = ERR_CAST(plugin);
		return ERR_CAST(plugin);
	}

	if (plugin->connect)
		priv = plugin->connect(hdev);

	/* Missing the callback or allocating nothing is a bug. */
	if (WARN_ON(!priv))
		priv = ERR_PTR(-ENOTCONN);
	if (IS_ERR(priv))
		module_put(plugin->owner);

	hdev->plugins[id] = priv;
	return priv;
}
EXPORT_SYMBOL_GPL(__hid_plugin_connect);

static void hid_plugin_disconnect_with_err(struct hid_device *hdev, enum hid_plugin_id id, int err)
{
	struct hid_plugin *plugin;

	if (IS_ERR_OR_NULL(hdev->plugins[id])) {
		hdev->plugins[id] = ERR_PTR(err);
		return;
	}

	hid_dbg(hdev, "Disconnecting from [%d]: %d\n", id, err);

	/*
	 * Reaching here means the HID device still holds the plugin's module
	 * refcount and protects our access.
	 */
	plugin = rcu_dereference_protected(hid_plugins[id], true);

	if (plugin->disconnect)
		plugin->disconnect(hdev, hdev->plugins[id]);

	module_put(plugin->owner);

	kfree(hdev->plugins[id]);
	hdev->plugins[id] = ERR_PTR(err);
}

void __hid_plugin_disconnect(struct hid_device *hdev, enum hid_plugin_id id)
{
	hid_plugin_disconnect_with_err(hdev, id, -EIDRM);
}
EXPORT_SYMBOL_GPL(__hid_plugin_disconnect);

/* Not exported. Internal use only. */
void __hid_plugin_cleanup(struct hid_device *hdev)
{
	for (int i = 0; i < NR_HID_PLUGINS; i++)
		hid_plugin_disconnect_with_err(hdev, i, 0);
}

int __hid_plugin_register(enum hid_plugin_id id, struct hid_plugin *plugin)
{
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

	pr_debug("Registering [%d]\n", id);

	rcu_assign_pointer(hid_plugins[id], plugin);

	return 0;
}
EXPORT_SYMBOL_GPL(__hid_plugin_register);

void __hid_plugin_unregister(enum hid_plugin_id id, struct hid_plugin *plugin)
{
	if (WARN_ON(rcu_access_pointer(hid_plugins[id]) != plugin))
		return;

	pr_debug("Unregistering [%d]\n", id);

	rcu_assign_pointer(hid_plugins[id], NULL);
	synchronize_rcu();
}
EXPORT_SYMBOL_GPL(__hid_plugin_unregister);
