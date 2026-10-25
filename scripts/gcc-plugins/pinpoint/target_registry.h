/* SPDX-License-Identifier: GPL-2.0 */

#ifndef PINPOINT_TARGET_REGISTRY_H
#define PINPOINT_TARGET_REGISTRY_H

#include <cstddef>
#include <functional>
#include <string>
#include <vector>
#include <map>
#include <array>

struct target {
	struct physical_field {
		std::string name{};
		std::size_t offset{};
		std::size_t size{};
		std::size_t alignment{};
	};

	std::string qname; // includes context
	std::size_t size;
	std::vector<physical_field> fields{};
	std::map<tree, std::size_t> field_indices{};
	std::string hash{};

	static tree main_variant(tree type);
	static tree from_field(tree field_decl);
	static std::size_t field_index(tree field_decl);

	static bool is_target(tree type);

	static std::string name(tree type);
	static std::vector<std::string> context_chain(tree type);
	static std::string qualified_name(tree type);

	static std::size_t type_size(tree type);

	static std::string field_name(tree field_decl);
	static std::size_t field_offset(tree field_decl);
	static bool field_has_size(tree field_decl);
	static std::size_t field_size(tree field_decl);
	static std::size_t field_alignment(tree field_decl);
	static bool field_is_bitfield(tree field_decl);

	static bool component_ref(tree ref, tree *field_decl);

	static void validate(tree type);

	static bool is_validated_target(tree type);

	/* Inspect the state of one or more targets */
	static const std::map<tree, target> &inspect();
	static const target *inspect(tree t);

	static void reset();
};

#endif
