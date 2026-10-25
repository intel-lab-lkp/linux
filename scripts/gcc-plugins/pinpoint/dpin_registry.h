/* SPDX-License-Identifier: GPL-2.0 */

#ifndef PINPOINT_DPIN_REGISTRY_H
#define PINPOINT_DPIN_REGISTRY_H

#include <cstddef>
#include <list>
#include <string>

struct dpin {
	struct component {
		std::size_t offset = 0;
		std::size_t level = 0;
		tree target = NULL_TREE;
	};

	std::string symbol;
	std::list<component> components;

	static void consider_static_var(tree var);
	static void reset();
	static const std::list<dpin> &inspect();
};

#endif
