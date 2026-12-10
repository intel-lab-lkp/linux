/* SPDX-License-Identifier: GPL-2.0+ */
/*
 *  HID plugin helpers
 *
 *  Copyright (c) 2026 Rong Zhang <i@rong.moe>
 */

#ifndef __HID_PLUGIN_H
#define __HID_PLUGIN_H

#include <linux/build_bug.h>
#include <linux/compiler.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/hid.h>
#include <linux/init.h>
#include <linux/module.h>

/**
 * struct hid_plugin - HID plugin
 *
 * @owner:	Plugin's owner module
 * @connect:	Called on plugin connection to allocate and initialize the
 *		plugin's resources and private data. Usually the private data
 *		stores a pointer to the plugin itself to expose plugin-specific
 *		methods. Devres-managed allocation against hdev is not allowed.
 *		Context: process context during driver probe.
 * @disconnect:	Called on plugin disconnection to release all allocated
 *		resources. Must be safe to call no matter the plugin is
 *		currently bound or not. Context: process context during driver
 *		probe or removal.
 * @bound:	Called when driver probe is about to finish. Return true if the
 *		plugin has bound something to the HID device, otherwise the
 *		plugin framework will automatically disconnect the plugin.
 *		Context: process context during driver probe.
 */
struct hid_plugin {
	struct module *owner;
	void *(*connect)(struct hid_device *hdev);
	void (*disconnect)(struct hid_device *hdev, void *priv);
	bool (*bound)(struct hid_device *hdev, void *priv);
};

void *__hid_plugin_connect(struct hid_device *hdev, enum hid_plugin_id id);
void __hid_plugin_disconnect(struct hid_device *hdev, enum hid_plugin_id id);
void __hid_plugin_prune(struct hid_device *hdev);
void __hid_plugin_cleanup(struct hid_device *hdev);
int __hid_plugin_register(enum hid_plugin_id id, const struct hid_plugin *plugin);
void __hid_plugin_unregister(enum hid_plugin_id id, const struct hid_plugin *plugin);
void __hid_plugin_exit(void);

/**
 * hid_plugin_is_enabled() - Check if a plugin is enabled
 * @id: Unique ID of the desired HID plugin, must be a constant expression
 *
 * Return: Boolean.
 */
static __always_inline bool hid_plugin_is_enabled(enum hid_plugin_id id)
{
	BUILD_BUG_ON(!__builtin_constant_p(id) || id >= NR_HID_PLUGINS || id < HID_PLUGIN_DISABLED);

	return id != HID_PLUGIN_DISABLED;
}

/**
 * hid_plugin_to_priv() - Retrieve a plugin's private data
 * @hdev: HID device
 * @id: Unique ID of the HID plugin
 *
 * Retrieve the private data of a connected HID plugin.
 *
 * Context: Any context. Concurrent calls to hid_plugin_connect() or
 * hid_plugin_disconnect() are forbidden, see also the said methods' context.
 *
 * Return: Pointer to the private data of the HID plugin. NULL if the plugin has
 * not been connected. ERR_PTR() if the plugin is disabled, disconnected early,
 * failed to connect, or is just requested.
 */
static __always_inline void *hid_plugin_to_priv(struct hid_device *hdev, enum hid_plugin_id id)
{
	if (!hid_plugin_is_enabled(id))
		return ERR_PTR(-EOPNOTSUPP);

	return hdev->plugins[id];
}

/**
 * hid_plugin_connect() - Connect a plugin to an HID device
 * @hdev: HID device
 * @id: Unique ID of the HID plugin
 *
 * Connect the plugin to @hdev with the plugin's module refcount incremented.
 * If the plugin's module is not loaded yet, it is requested asynchronously and
 * the device continues to probe without the plugin. The device is reprobed once
 * the plugin registers, at which point the plugin is connected.
 *
 * Must call hid_plugin_to_priv() in prior to try retrieving the plugin's
 * private data, and only call this when it turns out to be not connected.
 *
 * Context: Process context during driver probe. HID input report handling must
 * be disabled.
 *
 * Return: Pointer to the private data of the HID plugin, or ERR_PTR(). In the
 * latter case, subsequent calls to hid_plugin_to_priv() also returns ERR_PTR()
 * to prevent further connection attempts.
 */
static __always_inline void *hid_plugin_connect(struct hid_device *hdev, enum hid_plugin_id id)
{
	if (!hid_plugin_is_enabled(id))
		return ERR_PTR(-EOPNOTSUPP);

	return __hid_plugin_connect(hdev, id);
}

/**
 * hid_plugin_disconnect() - Disconnect a plugin from an HID device early
 * @hdev: HID device
 * @id: Unique ID of the HID plugin
 *
 * Disconnect a connected HID plugin from @hdev, and decrement the plugin's
 * module refcount. Calling this when the plugin is not currently connected is a
 * no-op, except that ERR_PTR(-EIDRM) is still propagated (see below).
 *
 * Usually plugins are automatically disconnected by the HID core. This is
 * provided to disconnect a plugin early to prevent further use of the plugin.
 * After disconnection, the plugin's private data is freed and any subsequent
 * calls to hid_plugin_to_priv() will return ERR_PTR(-EIDRM).
 *
 * Context: Process context outside the plugin module, during driver probe or
 * removal. HID input report handling must be disabled.
 */
static __always_inline void hid_plugin_disconnect(struct hid_device *hdev, enum hid_plugin_id id)
{
	if (!hid_plugin_is_enabled(id))
		return;

	__hid_plugin_disconnect(hdev, id);
}

/**
 * hid_plugin_prune() - Disconnect unbound plugins from an HID device
 * @hdev: HID device
 *
 * Disconnect all unbound HID plugins from @hdev. Similar to calling
 * hid_plugin_disconnect() on every connected but unbound plugin. IOW, this does
 * not affect any plugin that is not currently connected.
 *
 * Context: Process context when driver probe is about to finish. Plugins should
 * use hid_plugin_disconnect() instead.
 */
static __always_inline void hid_plugin_prune(struct hid_device *hdev)
{
	if (!NR_HID_PLUGINS)
		return;

	__hid_plugin_prune(hdev);
}

/**
 * hid_plugin_cleanup() - Disconnect all plugins from an HID device
 * @hdev: HID device
 *
 * Disconnect all connected HID plugins from @hdev. Unlike
 * hid_plugin_disconnect(), this permits (or reenables) further connection
 * attempts.
 *
 * Context: Process context during driver removal or probe failure teardown.
 * Plugins should use hid_plugin_disconnect() instead.
 */
static __always_inline void hid_plugin_cleanup(struct hid_device *hdev)
{
	if (!NR_HID_PLUGINS)
		return;

	__hid_plugin_cleanup(hdev);
}

/**
 * hid_plugin_register() - Register a plugin
 * @id: Unique ID of @plugin
 * @plugin: Pointer to the HID plugin
 *
 * This also reprobes all HID devices that have requested the plugin, so that
 * they can connect to it.
 *
 * Context: Any context.
 *
 * Return: 0 on success, or an error.
 */
static __always_inline int hid_plugin_register(enum hid_plugin_id id,
					       const struct hid_plugin *plugin)
{
	BUILD_BUG_ON(!hid_plugin_is_enabled(id));

	return __hid_plugin_register(id, plugin);
}

/**
 * hid_plugin_unregister() - Unregister a plugin
 * @id: Unique ID of @plugin
 * @plugin: Pointer to the HID plugin
 *
 * Context: Process context.
 */
static __always_inline void hid_plugin_unregister(enum hid_plugin_id id,
						  const struct hid_plugin *plugin)
{
	BUILD_BUG_ON(!hid_plugin_is_enabled(id));

	__hid_plugin_unregister(id, plugin);
}

/**
 * hid_plugin_exit() - Disable device reprobe on plugin registration
 *
 * Context: Process context right before HID bus removal.
 */
static __always_inline void hid_plugin_exit(void)
{
	if (!NR_HID_PLUGINS)
		return;

	__hid_plugin_exit();
}

/*
 * Usage:
 *
 *	struct hid_foo_plugin {
 *		struct hid_plugin hp;
 *		void (*bar)(struct hid_device *hdev);
 *	};
 *
 *	static const struct hid_foo_plugin hid_foo_plugin = {
 *		.hp = {
 *			.owner = THIS_MODULE,
 *			.connect = foo_plugin_connect,
 *			.disconnect = foo_plugin_disconnect,
 *			.bound = foo_plugin_bound,
 *		},
 *		.bar = hid_foo_bar,
 *	};
 *	module_hid_plugin(hid_foo, HID_PLUGIN_FOO, &hid_foo_plugin.hp);
 *
 * Must also update hid_plugin_id and hid_plugin_mod_names.
 */
#define module_hid_plugin(_name, _id, _plugin)		\
static int __init hid_plugin_##_name##_init(void)	\
{							\
	return hid_plugin_register(_id, _plugin);	\
}							\
subsys_initcall(hid_plugin_##_name##_init);		\
static void __exit hid_plugin_##_name##_exit(void)	\
{							\
	hid_plugin_unregister(_id, _plugin);		\
}							\
module_exit(hid_plugin_##_name##_exit)

#endif /* __HID_PLUGIN_H */
