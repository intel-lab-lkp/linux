// SPDX-License-Identifier: GPL-2.0-only

#include <gcc-plugin.h>
#include <tree.h>
#include <diagnostic.h>
#include <ggc.h>
#include <stringpool.h>
#include <attribs.h>

#include <algorithm>
#include <map>
#include <set>
#include <vector>

#include "pinpoint.h"
#include "target_registry.h"
#include "layout_hash.h"

static std::map<tree, target> validated_targets;

PINPOINT_GC_PRESERVE_CALLBACK()
{
	for (const auto &[t, info] : validated_targets)
		PINPOINT_GC_MARK_TREE(t);
}

using field_callback = std::function<void(tree field_decl)>;

static void iterate_fields(tree type, const field_callback &cb)
{
	type = target::main_variant(type);

	if (!type || !COMPLETE_TYPE_P(type))
		pinpoint_fatal("target::iterate_fields: incomplete target");

	for (tree f = TYPE_FIELDS(type); f; f = DECL_CHAIN(f)) {
		if (TREE_CODE(f) == FIELD_DECL)
			cb(f);
	}
}

/* For bit fields, only the representative containers are randomized.  */
static tree field_layout_decl(tree field)
{
	if (!field || TREE_CODE(field) != FIELD_DECL)
		return NULL_TREE;

	if (!DECL_BIT_FIELD(field))
		return field;

	tree repr = DECL_BIT_FIELD_REPRESENTATIVE(field);
	if (repr)
		return repr;

	/*
	 * An unnamed bit-field may merely reserve bits or impose an
	 * alignment boundary:
	 *
	 *     unsigned int : 3;
	 *     unsigned int : 0;
	 *
	 * It cannot be referenced and therefore needs no field-index entry.
	 */
	if (!DECL_NAME(field))
		return NULL_TREE;

	std::string name = target::field_name(field);
	pinpoint_fatal("bit-field \"%s\" has no representative", name.c_str());
}

static void build_physical_fields(tree type, target &vt)
{
	vt.fields.clear();

	iterate_fields(type, [&](tree field) {
		tree layout_field = field_layout_decl(field);
		if (!layout_field)
			return;

		/* Take name of field itself, not e.g. the representative
		   of a bit field.  */
		std::string name = target::field_name(field);

		auto existing = vt.field_indices.find(layout_field);
		if (existing != vt.field_indices.end()) {
			vt.field_indices[field] = existing->second;

			target::physical_field &cf =
				vt.fields[existing->second];
			cf.name = cf.name + "+" + name;
			return;
		}

		std::size_t off = target::field_offset(layout_field);
		std::size_t sz = target::field_size(layout_field);
		std::size_t align = target::field_alignment(layout_field);

		if (!vt.fields.empty()) {
			const target::physical_field &last = vt.fields.back();

			if (off < last.offset)
				pinpoint_fatal(
					"build_physical_fields: "
					"invalid field order in target \"%s\"",
					target::qualified_name(type).c_str());

			bool overlap = (off < last.offset + last.size);
			bool zero_overlap = (off == last.offset &&
					     (sz == 0 || last.size == 0));

			if (overlap && !zero_overlap)
				pinpoint_fatal(
					"build_physical_fields: "
					"overlapping non-fixed fields in target \"%s\": \"%s\" and \"%s\"",
					target::qualified_name(type).c_str(),
					last.name.c_str(), name.c_str());
		}

		size_t idx = vt.fields.size();

		target::physical_field desc{ .name = name,
					     .offset = off,
					     .size = sz,
					     .alignment = align };

		vt.fields.push_back(desc);

		vt.field_indices[layout_field] = idx;
		vt.field_indices[field] = idx;
	});
}

static void remember_target(tree type)
{
	type = target::main_variant(type);
	if (!type)
		return;

	if (validated_targets.find(type) != validated_targets.end())
		return;

	auto new_vt = validated_targets.emplace(type, target{});
	if (!new_vt.second)
		pinpoint_fatal(
			"remember_target failed to log new validated target");

	target &vt = new_vt.first->second;

	vt.qname = target::qualified_name(type);
	vt.size = target::type_size(type);

	build_physical_fields(type, vt);

	vt.hash = compute_layout_hash(vt.qname, vt.size, vt.fields);
}

bool target::is_validated_target(tree type)
{
	type = main_variant(type);
	return type && validated_targets.find(type) != validated_targets.end();
}

tree target::main_variant(tree type)
{
	if (!type || TREE_CODE(type) != RECORD_TYPE)
		return NULL_TREE;

	return TYPE_MAIN_VARIANT(type);
}

tree target::from_field(tree field_decl)
{
	if (!field_decl || TREE_CODE(field_decl) != FIELD_DECL)
		return NULL_TREE;

	return main_variant(DECL_CONTEXT(field_decl));
}

std::size_t target::field_index(tree field_decl)
{
	tree layout_field = field_layout_decl(field_decl);
	tree type = from_field(layout_field);
	const target *info = inspect(type);

	if (!info)
		pinpoint_fatal(
			"target::field_index: field target was not registered");

	auto it = info->field_indices.find(layout_field);
	if (it == info->field_indices.end())
		pinpoint_fatal("target::field_index: field was not registered");

	return it->second;
}

static bool is_function_pointer(tree type)
{
	if (!type || TREE_CODE(type) != POINTER_TYPE)
		return false;

	tree pointee_type = TREE_TYPE(type);

	/* If expanded to C++ later, may need to consider METHOD_TYPE.  */
	return pointee_type && TREE_CODE(pointee_type) == FUNCTION_TYPE;
}

static bool is_function_pointer_only_record(tree type)
{
	type = target::main_variant(type);

	if (!type || !COMPLETE_TYPE_P(type))
		return false;

	bool saw_field = false;

	for (tree field = TYPE_FIELDS(type); field; field = DECL_CHAIN(field)) {
		if (TREE_CODE(field) != FIELD_DECL)
			continue;

		saw_field = true;

		/* Technically, pure-ops structs may have members that
		   are themselves pure-ops structs. However, handling
		   those correctly may require further attention, so
		   do not make them targets yet.  */

		if (!is_function_pointer(TREE_TYPE(field)))
			return false;
	}

	/* Don't classify an empty struct as an SPSLR target. */
	return saw_field;
}

bool target::is_target(tree type)
{
	type = main_variant(type);

	if (!type || TREE_CODE(type) != RECORD_TYPE)
		return false;

	tree attrs = TYPE_ATTRIBUTES(type);

	/* Explicit opt-out always wins. */
	if (lookup_attribute(NO_SPSLR_ATTRIBUTE, attrs))
		return false;

	/* Explicit opt-in. */
	if (lookup_attribute(SPSLR_ATTRIBUTE, attrs))
		return true;

	/* Structs consisting only of function pointers are implicit
	   targets.  */
	if (is_function_pointer_only_record(type))
		return true;

	return false;
}

std::string target::field_name(tree field_decl)
{
	if (!field_decl || TREE_CODE(field_decl) != FIELD_DECL)
		return "<error>";

	tree name = DECL_NAME(field_decl);
	if (!name)
		return "<anonymous>";

	return IDENTIFIER_POINTER(name);
}

std::string target::name(tree type)
{
	type = main_variant(type);
	if (!type)
		return "<error>";

	tree name_tree = TYPE_NAME(type);
	if (!name_tree)
		return "<anonymous>";

	if (TREE_CODE(name_tree) == TYPE_DECL && DECL_NAME(name_tree))
		return IDENTIFIER_POINTER(DECL_NAME(name_tree));

	if (TREE_CODE(name_tree) == IDENTIFIER_NODE)
		return IDENTIFIER_POINTER(name_tree);

	return "<anonymous>";
}

static std::string decl_context_name(tree decl)
{
	if (!decl)
		return "<anonymous>";

	tree name = DECL_NAME(decl);
	if (!name)
		return "<anonymous>";

	return IDENTIFIER_POINTER(name);
}

std::vector<std::string> target::context_chain(tree type)
{
	std::vector<std::string> out;

	type = main_variant(type);
	if (!type)
		return out;

	tree type_name = TYPE_NAME(type);
	tree ctx = NULL_TREE;

	if (type_name && TREE_CODE(type_name) == TYPE_DECL)
		ctx = DECL_CONTEXT(type_name);

	if (!ctx)
		ctx = TYPE_CONTEXT(type);

	for (; ctx;) {
		if (TREE_CODE(ctx) == TRANSLATION_UNIT_DECL)
			break;

		if (TREE_CODE(ctx) == RECORD_TYPE) {
			out.push_back(name(ctx));
			ctx = TYPE_CONTEXT(ctx);
			continue;
		}

		if (DECL_P(ctx)) {
			out.push_back(decl_context_name(ctx));
			ctx = DECL_CONTEXT(ctx);
			continue;
		}

		if (TYPE_P(ctx)) {
			out.push_back(name(ctx));
			ctx = TYPE_CONTEXT(ctx);
			continue;
		}

		break;
	}

	std::reverse(out.begin(), out.end());
	return out;
}

std::string target::qualified_name(tree type)
{
	std::string out;

	for (const std::string &ctx : context_chain(type)) {
		if (!out.empty())
			out += "::";
		out += ctx;
	}

	if (!out.empty())
		out += "::";

	out += name(type);
	return out;
}

std::size_t target::type_size(tree type)
{
	type = main_variant(type);

	tree size_tree = type ? TYPE_SIZE(type) : NULL_TREE;
	if (!size_tree || TREE_CODE(size_tree) != INTEGER_CST)
		pinpoint_fatal("target::size: non-constant target size");

	HOST_WIDE_INT bits = tree_to_uhwi(size_tree);
	if (bits < 0 || bits % BITS_PER_UNIT)
		pinpoint_fatal("target::size: target size is not byte-aligned");

	return static_cast<std::size_t>(bits / BITS_PER_UNIT);
}

std::size_t target::field_offset(tree field_decl)
{
	if (!field_decl || TREE_CODE(field_decl) != FIELD_DECL)
		pinpoint_fatal(
			"target::field_offset can only be applied to FIELD_DECL trees");

	tree field_byte_offset_tree = DECL_FIELD_OFFSET(field_decl);
	tree field_bit_offset_tree = DECL_FIELD_BIT_OFFSET(field_decl);

	if (!field_byte_offset_tree ||
	    TREE_CODE(field_byte_offset_tree) != INTEGER_CST)
		pinpoint_fatal(
			"target::field_offset was unable to fetch byte offset");

	if (!field_bit_offset_tree ||
	    TREE_CODE(field_bit_offset_tree) != INTEGER_CST)
		pinpoint_fatal(
			"target::field_offset was unable to fetch bit offset");

	HOST_WIDE_INT byte_offset = tree_to_uhwi(field_byte_offset_tree);
	HOST_WIDE_INT bit_offset = tree_to_uhwi(field_bit_offset_tree);
	HOST_WIDE_INT bit_offset_bytes = bit_offset / BITS_PER_UNIT;

	return byte_offset + bit_offset_bytes;
}

bool target::field_has_size(tree field_decl)
{
	if (!field_decl || TREE_CODE(field_decl) != FIELD_DECL)
		return false;

	tree bit_offset = DECL_FIELD_BIT_OFFSET(field_decl);
	tree bit_size = DECL_SIZE(field_decl);

	return bit_offset && TREE_CODE(bit_offset) == INTEGER_CST && bit_size &&
	       TREE_CODE(bit_size) == INTEGER_CST;
}

std::size_t target::field_size(tree field_decl)
{
	if (!field_decl || TREE_CODE(field_decl) != FIELD_DECL)
		pinpoint_fatal(
			"target::field_size can only be applied to FIELD_DECL trees");

	std::string sname = qualified_name(DECL_CONTEXT(field_decl));
	std::string fname = field_name(field_decl);

	tree field_bit_offset_tree = DECL_FIELD_BIT_OFFSET(field_decl);
	tree field_bit_size_tree = DECL_SIZE(field_decl);

	if (!field_bit_offset_tree ||
	    TREE_CODE(field_bit_offset_tree) != INTEGER_CST)
		pinpoint_fatal(
			"target::field_size was unable to fetch bit offset");

	if (!field_bit_size_tree ||
	    TREE_CODE(field_bit_size_tree) != INTEGER_CST)
		pinpoint_fatal(
			"target::field_size was unable to fetch bit size of \"%s.%s\"",
			sname.c_str(), fname.c_str());

	HOST_WIDE_INT bit_offset =
		tree_to_uhwi(field_bit_offset_tree) % BITS_PER_UNIT;
	HOST_WIDE_INT bit_size = tree_to_uhwi(field_bit_size_tree) + bit_offset;

	HOST_WIDE_INT bit_overhang = bit_size % BITS_PER_UNIT;
	if (bit_overhang != 0)
		bit_size += (8 - bit_overhang);

	return static_cast<std::size_t>(bit_size / BITS_PER_UNIT);
}

std::size_t target::field_alignment(tree field_decl)
{
	if (!field_decl || TREE_CODE(field_decl) != FIELD_DECL)
		pinpoint_fatal(
			"target::field_alignment can only be applied to FIELD_DECL trees");

	HOST_WIDE_INT alignment_bits = DECL_ALIGN(field_decl);
	if (alignment_bits <= 0 && TREE_TYPE(field_decl))
		alignment_bits = TYPE_ALIGN(TREE_TYPE(field_decl));
	if (alignment_bits <= 0)
		alignment_bits = BITS_PER_UNIT;

	std::size_t alignment = static_cast<std::size_t>(
		(alignment_bits + BITS_PER_UNIT - 1) / BITS_PER_UNIT);
	if (alignment == 0)
		alignment = 1;

	return alignment;
}

bool target::field_is_bitfield(tree field_decl)
{
	if (!field_decl || TREE_CODE(field_decl) != FIELD_DECL)
		pinpoint_fatal(
			"target::field_is_bitfield can only be applied to FIELD_DECL trees");

	tree field_bit_offset_tree = DECL_FIELD_BIT_OFFSET(field_decl);
	tree field_bit_size_tree = DECL_SIZE(field_decl);

	if (!field_bit_offset_tree ||
	    TREE_CODE(field_bit_offset_tree) != INTEGER_CST)
		pinpoint_fatal(
			"target::field_is_bitfield was unable to fetch bit offset");

	if (!field_bit_size_tree ||
	    TREE_CODE(field_bit_size_tree) != INTEGER_CST)
		pinpoint_fatal(
			"target::field_is_bitfield was unable to fetch bit size");

	HOST_WIDE_INT bit_offset =
		tree_to_uhwi(field_bit_offset_tree) % BITS_PER_UNIT;
	HOST_WIDE_INT bit_size = tree_to_uhwi(field_bit_size_tree);

	bool decl_bitfield = DECL_BIT_FIELD_TYPE(field_decl) != NULL_TREE;
	bool extra_bitfield = bit_size % 8 != 0 || bit_offset != 0;

	return decl_bitfield || extra_bitfield;
}

void target::validate(tree type)
{
	type = main_variant(type);
	remember_target(type);
}

bool target::component_ref(tree ref, tree *field_decl)
{
	if (!ref || TREE_CODE(ref) != COMPONENT_REF)
		return false;

	tree field = TREE_OPERAND(ref, 1);
	if (!field || TREE_CODE(field) != FIELD_DECL)
		return false;

	tree type = from_field(field);
	if (!is_target(type))
		return false;

	if (field_decl)
		*field_decl = field;

	return true;
}

const std::map<tree, target> &target::inspect()
{
	return validated_targets;
}

const target *target::inspect(tree t)
{
	auto it = validated_targets.find(t);
	return it == validated_targets.end() ? nullptr : &it->second;
}

void target::reset()
{
	validated_targets.clear();
}
