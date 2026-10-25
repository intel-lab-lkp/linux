// SPDX-License-Identifier: GPL-2.0-only

#include <gcc-plugin.h>
#include <tree.h>
#include <diagnostic.h>
#include <ggc.h>

#include "pinpoint.h"
#include "rpin_registry.h"

static std::list<rpin> rpins;

PINPOINT_GC_PRESERVE_CALLBACK()
{
	for (const rpin &pin : rpins)
		PINPOINT_GC_MARK_TREE(pin.refresh_function);
}

void rpin::reset()
{
	rpins.clear();
}

const std::list<rpin> &rpin::inspect()
{
	return rpins;
}

void rpin::add(tree function, tree object, std::size_t offset, std::size_t size)
{
	tree name = DECL_ASSEMBLER_NAME(object);

	if (!name || TREE_CODE(name) != IDENTIFIER_NODE)
		pinpoint_fatal("rpin: static object has no assembler name");

	if (!size)
		pinpoint_fatal("rpin: refresh destination has zero size");

	DECL_PRESERVE_P(object) = 1;

	rpins.push_back(rpin{ .refresh_function = function,
			      .object_symbol = IDENTIFIER_POINTER(name),
			      .original_offset = offset,
			      .patch_size = size });
}
