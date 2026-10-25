// SPDX-License-Identifier: GPL-2.0-only

#include <gcc-plugin.h>
#include <tree.h>
#include <tree-pass.h>
#include <diagnostic.h>
#include <ggc.h>
#include <stringpool.h>
#include <attribs.h>

#include "pinpoint.h"
#include "passes.h"

static tree check_spslr_attribute(tree *node, tree name, tree args, int flags,
				  bool *no_add_attrs)
{
	if (!node || !*node || TREE_CODE(*node) != RECORD_TYPE) {
		*no_add_attrs = true;
		pinpoint_debug(SPSLR_ATTRIBUTE
			       " attribute only applies to record types");
	}

	return NULL_TREE;
}

/*
 * __attribute__((spslr)) marks a record type as a randomization target.
 */

static struct attribute_spec spslr_attribute = {
	SPSLR_ATTRIBUTE,       0,   0, false, false, false, false,
	check_spslr_attribute, NULL
};

static tree check_no_spslr_attribute(tree *node, tree name, tree args,
				     int flags, bool *no_add_attrs)
{
	if (!node || !*node || TREE_CODE(*node) != RECORD_TYPE) {
		*no_add_attrs = true;
		pinpoint_debug(NO_SPSLR_ATTRIBUTE
			       " attribute only applies to record types");
	}

	return NULL_TREE;
}

/*
 * __attribute__((no_spslr)) marks a record type to not be a
 * randomization target.
 */

static struct attribute_spec no_spslr_attribute = {
	NO_SPSLR_ATTRIBUTE,	  0,   0, false, false, false, false,
	check_no_spslr_attribute, NULL
};

void on_register_attributes(void *plugin_data, void *user_data)
{
	register_attribute(&spslr_attribute);
	register_attribute(&no_spslr_attribute);
}
