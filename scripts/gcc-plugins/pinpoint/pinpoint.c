// SPDX-License-Identifier: GPL-2.0-only

#include <gcc-plugin.h>
#include <plugin-version.h>
#include <tree.h>
#include <tree-pass.h>
#include <gimple.h>
#include <diagnostic.h>
#include <ggc.h>

#include <string>

#include "pinpoint.h"
#include "passes.h"

int plugin_is_GPL_compatible;

bool pinpoint_verbose_enabled;

void pinpoint_gc_preserve(void *, void *)
{
	for (pinpoint_gc_preserve_fn *p = PINPOINT_GC_SECTION_START;
	     p != PINPOINT_GC_SECTION_END; ++p) {
		if (*p)
			(*p)();
	}
}

int plugin_init(struct plugin_name_args *plugin_info,
		struct plugin_gcc_version *version)
{
	if (!plugin_default_version_check(version, &gcc_version)) {
		plugin_print_early_error(
			"incompatible GCC/plugin versions: plugin built for GCC %s, loaded by GCC %s",
			gcc_version.basever, version->basever);
		return 1;
	}

	pinpoint_verbose_enabled = false;

	for (int i = 0; i < plugin_info->argc; ++i) {
		if (!strcmp(plugin_info->argv[i].key, "verbose"))
			pinpoint_verbose_enabled = true;
	}

	register_callback(plugin_info->base_name, PLUGIN_START_UNIT,
			  on_start_unit, NULL);
	register_callback(plugin_info->base_name, PLUGIN_ATTRIBUTES,
			  on_register_attributes, NULL);
	register_callback(plugin_info->base_name, PLUGIN_FINISH_TYPE,
			  on_finish_type, NULL);
	register_callback(plugin_info->base_name, PLUGIN_GGC_MARKING,
			  pinpoint_gc_preserve, NULL);
	register_callback(plugin_info->base_name, PLUGIN_FINISH_UNIT,
			  on_finish_unit, NULL);

	struct register_pass_info deferred_pin_pass_info;
	deferred_pin_pass_info.pass = new deferred_pin_pass(nullptr);
	deferred_pin_pass_info.ref_pass_instance_number = 1;
	deferred_pin_pass_info.reference_pass_name = "deferred-cst-barrier";
	deferred_pin_pass_info.pos_op = PASS_POS_INSERT_BEFORE;
	register_callback(plugin_info->base_name, PLUGIN_PASS_MANAGER_SETUP,
			  nullptr, &deferred_pin_pass_info);

	struct register_pass_info rtl_ipin_survival_scan_pass_info;
	rtl_ipin_survival_scan_pass_info.pass =
		new rtl_ipin_survival_scan_pass(nullptr);
	rtl_ipin_survival_scan_pass_info.ref_pass_instance_number = 1;
	rtl_ipin_survival_scan_pass_info.reference_pass_name = "final";
	rtl_ipin_survival_scan_pass_info.pos_op = PASS_POS_INSERT_BEFORE;
	register_callback(plugin_info->base_name, PLUGIN_PASS_MANAGER_SETUP,
			  nullptr, &rtl_ipin_survival_scan_pass_info);

	return 0;
}
