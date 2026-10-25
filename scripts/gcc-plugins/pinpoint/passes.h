/* SPDX-License-Identifier: GPL-2.0 */

#ifndef PINPOINT_PASSES_H
#define PINPOINT_PASSES_H

void on_register_attributes(void *plugin_data, void *user_data);
void on_finish_type(void *plugin_data, void *user_data);
void on_start_unit(void *plugin_data, void *user_data);
void on_finish_unit(void *plugin_data, void *user_data);

struct deferred_pin_pass : simple_ipa_opt_pass {
	deferred_pin_pass(gcc::context *);
	unsigned int execute(function *) override;
};

struct rtl_ipin_survival_scan_pass : rtl_opt_pass {
	rtl_ipin_survival_scan_pass(gcc::context *ctxt);
	unsigned int execute(function *fn) override;
};

#endif
