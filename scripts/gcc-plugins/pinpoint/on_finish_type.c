// SPDX-License-Identifier: GPL-2.0-only

#include <gcc-plugin.h>
#include <tree.h>
#include <tree-pass.h>
#include <stringpool.h>
#include <attribs.h>

#include "passes.h"
#include "target_registry.h"

static void add_deferred_cst_access(tree type)
{
	if (!lookup_attribute("deferred_cst_access", TYPE_ATTRIBUTES(type))) {
		TYPE_ATTRIBUTES(type) =
			tree_cons(get_identifier("deferred_cst_access"),
				  NULL_TREE, TYPE_ATTRIBUTES(type));
	}
}

void on_finish_type(void *plugin_data, void *user_data)
{
	tree t = target::main_variant((tree)plugin_data);

	if (!target::is_target(t))
		return;

	/* All spslr targets require deferred cst accesses.  */
	add_deferred_cst_access(t);

	target::validate(t);
}
