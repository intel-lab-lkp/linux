/* SPDX-License-Identifier: GPL-2.0 */

#ifndef PINPOINT_RPIN_REGISTRY_H
#define PINPOINT_RPIN_REGISTRY_H

#include <cstddef>
#include <list>
#include <string>

struct rpin {
	tree refresh_function = NULL_TREE;
	std::string object_symbol;
	std::size_t original_offset = 0;
	std::size_t patch_size = 0;

	static void add(tree function, tree object, std::size_t offset,
			std::size_t size);
	static const std::list<rpin> &inspect();
	static void reset();
};

#endif
