// SPDX-License-Identifier: GPL-2.0+
/*
 *  HID plugin helpers
 *
 *  Copyright (c) 2026 Rong Zhang <i@rong.moe>
 */

#define pr_fmt(fmt) "hid-plugin: " fmt

#include <linux/bug.h>
#include <linux/cleanup.h>
#include <linux/compiler.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/rcupdate.h>

#include "hid-plugin.h"

static const char * const hid_plugin_mod_names[NR_HID_PLUGINS] = {
#if IS_MODULE(CONFIG_HID_HAPTIC)
	[HID_PLUGIN_HAPTIC] = "hid-haptic",
#endif
};

static struct hid_plugin __rcu *hid_plugins[NR_HID_PLUGINS];

static struct hid_plugin *hid_plugin_try_module_get(enum hid_plugin_id id)
{
	guard(rcu)();

	struct hid_plugin *plugin = rcu_dereference(hid_plugins[id]);

	if (!plugin)
		return NULL;

	/* Is the module unloading? */
	return try_module_get(plugin->owner) ? plugin : ERR_PTR(-ENXIO);
}

struct hid_plugin *__hid_plugin_get(enum hid_plugin_id id)
{
	struct hid_plugin *plugin;
	const char *mod_name;
	int ret;

	/*
	 * Compile the function as a stub if plugin support is enabled but no
	 * plugin is actually enabled. Utilizing dead code elimination is the
	 * best thing we can do as it's impossible to evaluate an enumeration in
	 * macros.
	 */
	if (NR_HID_PLUGINS <= 0)
		return ERR_PTR(-ENOENT);

	plugin = hid_plugin_try_module_get(id);
	if (plugin)
		return plugin;

	mod_name = hid_plugin_mod_names[id];
	if (WARN_ON(!mod_name)) /* Huh? Builtin plugins can't reach here. */
		return ERR_PTR(-ENXIO);

	ret = request_module(mod_name);
	if (ret) {
		pr_warn("failed to load [%d]%s: %d\n", id, mod_name, ret);
		return ERR_PTR(-ENXIO); /* Don't return positive error code. */
	}

	plugin = hid_plugin_try_module_get(id);
	return plugin ?: ERR_PTR(-ENXIO);
}
EXPORT_SYMBOL_GPL(__hid_plugin_get);

int __hid_plugin_register(enum hid_plugin_id id, struct hid_plugin *plugin)
{
	if (NR_HID_PLUGINS <= 0)
		return -ENOENT;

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

	return 0;
}
EXPORT_SYMBOL_GPL(__hid_plugin_register);

void __hid_plugin_unregister(enum hid_plugin_id id, struct hid_plugin *plugin)
{
	if (NR_HID_PLUGINS <= 0)
		return;

	if (WARN_ON(rcu_access_pointer(hid_plugins[id]) != plugin))
		return;

	rcu_assign_pointer(hid_plugins[id], NULL);
	synchronize_rcu();
}
EXPORT_SYMBOL_GPL(__hid_plugin_unregister);
