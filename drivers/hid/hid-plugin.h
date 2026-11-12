/* SPDX-License-Identifier: GPL-2.0+ */
/*
 *  HID plugin helpers
 *
 *  Copyright (c) 2026 Rong Zhang <i@rong.moe>
 */

#ifndef __HID_PLUGIN_H
#define __HID_PLUGIN_H

#include <linux/bug.h>
#include <linux/build_bug.h>
#include <linux/compiler.h>
#include <linux/err.h>
#include <linux/kconfig.h>
#include <linux/init.h>
#include <linux/module.h>

enum hid_plugin_id {
	HID_PLUGIN_DISABLED	= -1,

#if IS_ENABLED(CONFIG_HID_HAPTIC)
	HID_PLUGIN_HAPTIC,
#else
#define HID_PLUGIN_HAPTIC	HID_PLUGIN_DISABLED
#endif

	NR_HID_PLUGINS,
};

#if !IS_ENABLED(CONFIG_HID_PLUGIN)
static_assert(NR_HID_PLUGINS == 0);
#endif

struct hid_plugin {
	struct module *owner;
};

struct hid_plugin *__hid_plugin_get(enum hid_plugin_id id);
int __hid_plugin_register(enum hid_plugin_id id, struct hid_plugin *plugin);
void __hid_plugin_unregister(enum hid_plugin_id id, struct hid_plugin *plugin);

/**
 * hid_plugin_enabled() - Check if an HID plugin is enabled.
 * @id: Unique ID of the desired HID plugin
 *
 * Return: boolean.
 */
static __always_inline bool hid_plugin_enabled(enum hid_plugin_id id)
{
	BUILD_BUG_ON(!__builtin_constant_p(id) || id >= NR_HID_PLUGINS || id < HID_PLUGIN_DISABLED);

	return id != HID_PLUGIN_DISABLED;
}

/**
 * hid_plugin_get() - Get an HID plugin and increment its refcount.
 * @id: Unique ID of the desired HID plugin
 *
 * If the plugin is builtin or loaded, a pointer to the plugin is returned with
 * the plugin's module refcount incremented. If the plugin is unloading during
 * the process, ERR_PTR(-ENXIO) is returned.
 *
 * If the plugin is disabled, ERR_PTR(-ENOENT) is returned.
 *
 * Otherwise, try loading the module with request_module() and then increment
 * its refcount. If the plugin fails to load, ERR_PTR(-ENXIO) is returned.
 *
 * Return: The HID plugin corresponding to @id on success, or an ERR_PTR().
 * Never NULL.
 */
static __always_inline struct hid_plugin *hid_plugin_get(enum hid_plugin_id id)
{
	if (hid_plugin_enabled(id))
		return __hid_plugin_get(id);

	return ERR_PTR(-ENOENT);
}

/**
 * hid_plugin_put() - Decrement an HID plugin's refcount.
 * @id: Unique ID of @plugin
 * @plugin: Pointer to the HID plugin
 *
 * Decrement @plugin's refcount, unless it's disabled.
 */
static __always_inline void hid_plugin_put(enum hid_plugin_id id, struct hid_plugin *plugin)
{
	if (hid_plugin_enabled(id) && !IS_ERR_OR_NULL(plugin))
		module_put(plugin->owner);
}

/**
 * hid_plugin_register() - Register an HID plugin.
 * @id: Unique ID of @plugin
 * @plugin: Pointer to the HID plugin
 *
 * Return: 0 on success, or an error.
 */
static __always_inline int hid_plugin_register(enum hid_plugin_id id, struct hid_plugin *plugin)
{
	BUILD_BUG_ON(!hid_plugin_enabled(id));

	return __hid_plugin_register(id, plugin);
}

/**
 * hid_plugin_unregister() - Unregister an HID plugin.
 * @id: Unique ID of @plugin
 * @plugin: Pointer to the HID plugin
 */
static __always_inline void hid_plugin_unregister(enum hid_plugin_id id, struct hid_plugin *plugin)
{
	BUILD_BUG_ON(!hid_plugin_enabled(id));

	__hid_plugin_unregister(id, plugin);
}

/*
 * Usage:
 *
 *	struct foo_plugin {
 *		struct hid_plugin hp;
 *		void (*bar)(struct hid_device *hdev);
 *	};
 *
 *	static struct foo_plugin foo_plugin = {
 *		.hp = {
 *			.owner = THIS_MODULE,
 *		},
 *		.bar = hid_foo_bar,
 *	};
 *	module_hid_plugin(foo, HID_PLUGIN_FOO, &foo_plugin.hp);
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
