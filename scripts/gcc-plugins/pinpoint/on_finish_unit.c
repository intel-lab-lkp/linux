// SPDX-License-Identifier: GPL-2.0-only

#include <gcc-plugin.h>
#include <tree.h>
#include <tree-pass.h>
#include <output.h>
#include <gimple.h>
#include <diagnostic.h>
#include <ggc.h>

#include <string>
#include <filesystem>
#include <vector>
#include <algorithm>
#include <unordered_map>
#include <unordered_set>

#include "pinpoint.h"
#include "passes.h"
#include "ipin_registry.h"
#include "dpin_registry.h"
#include "rpin_registry.h"
#include "serialize.h"
#include "target_registry.h"

/*
 * Finish-unit emits the per-compilation-unit metadata into the object asm.
 *
 * Only information that survived all earlier filtering should be dumped here:
 * target layouts, data/refresh pins for static objects, and live instruction pins
 * whose immediates exist in the final object.
 */

static std::string add_offset_expr(const std::string &symbol, std::size_t off)
{
	if (off == 0)
		return symbol;

	return symbol + " + " + std::to_string(off);
}

static void emit_targets(FILE *out)
{
	/* Identical anonymous types can occur in multiple places and
	   cause symbol redefinition errors if emitted twice.  */
	std::unordered_set<std::string> emitted_hashes;

	for (const auto &[_, ut] : target::inspect()) {
		if (!emitted_hashes.insert(ut.hash).second) {
			pinpoint_debug(
				"finish-unit: target \"%s\" with hash %s "
				"was already emitted",
				ut.qname.c_str(), ut.hash.c_str());
			continue;
		}

		const std::string target_sym =
			selfpatch::target_symbol(ut.hash);
		const std::string layout_sym =
			selfpatch::target_layout_symbol(ut.hash);
		const std::string fields_sym =
			selfpatch::make_local_label("target_fields");

		const std::string target_name =
			selfpatch::emit_strtab_entry(out, ut.qname);
		const std::string target_hash =
			selfpatch::emit_strtab_entry(out, ut.hash);

		selfpatch::emit_targets_section(out, ut.hash);
		selfpatch::emit_hidden_global_label(out, target_sym);

		selfpatch::target_desc target_desc{
			.hash_label = target_hash,
			.name_label = target_name,
			.layout_symbol = layout_sym,
		};

		selfpatch::emit_target(out, target_desc);
		selfpatch::emit_pop_section(out);

		selfpatch::emit_target_layouts_section(out, ut.hash);
		selfpatch::emit_hidden_global_label(out, layout_sym);

		selfpatch::target_layout_desc layout_desc{
			.size = ut.size,
			.field_cnt = ut.fields.size(),
			.fields_symbol = fields_sym,
		};

		selfpatch::emit_target_layout(out, layout_desc);

		selfpatch::emit_label(out, fields_sym);

		for (const target::physical_field &field : ut.fields) {
			const std::string field_name =
				selfpatch::emit_strtab_entry(out, field.name);

			selfpatch::target_field_desc field_desc{
				.name_label = field_name,
				.size = field.size,
				.offset = field.offset,
				.alignment = field.alignment,
			};

			selfpatch::emit_target_field(out, field_desc);
		}

		selfpatch::emit_pop_section(out);

		selfpatch::emit_target_refs_section(out, ut.hash);
		selfpatch::emit_target_ref(out, ut.hash);
		selfpatch::emit_pop_section(out);
	}
}

static void emit_ipins(FILE *out)
{
	selfpatch::emit_ipins_section(out);

	for (const auto &[h, pin] : ipin::inspect()) {
		if (pin.status != ipin::state::live)
			continue;

		if (pin.symbol.empty())
			pinpoint_fatal(
				"finish-unit: live ipin is missing field symbol");

		tree asm_name = DECL_ASSEMBLER_NAME(pin.calculator);

		if (!asm_name || TREE_CODE(asm_name) != IDENTIFIER_NODE)
			pinpoint_fatal(
				"finish-unit: calculator has no assembler name");

		selfpatch::ipin_desc desc{
			.addr_expr = pin.symbol,
			.size = ipin::kind_size_bytes(pin.patch_kind),
			.calculator_symbol = IDENTIFIER_POINTER(asm_name),
		};

		selfpatch::emit_ipin(out, desc);
	}

	selfpatch::emit_pop_section(out);
}

static void emit_dpins(FILE *out)
{
	selfpatch::emit_dpins_section(out);

	for (const dpin &pin : dpin::inspect()) {
		if (pin.symbol.empty())
			pinpoint_fatal(
				"finish-unit: data pin has empty symbol");

		std::vector<dpin::component> components(pin.components.begin(),
							pin.components.end());

		/*
		 * Data pins with deeper nesting level must be patched first.
		 */
		std::sort(components.begin(), components.end(),
			  [](const dpin::component &a,
			     const dpin::component &b) {
				  return a.level > b.level;
			  });

		for (const dpin::component &c : components) {
			const target *t = target::inspect(c.target);
			if (!t)
				pinpoint_fatal(
					"finish-unit: data pin does not refer to target type");

			selfpatch::dpin_desc desc{
				.addr_expr =
					add_offset_expr(pin.symbol, c.offset),
				.target_ref_symbol =
					selfpatch::target_ref_symbol(t->hash),
			};

			selfpatch::emit_dpin(out, desc);
		}
	}

	selfpatch::emit_pop_section(out);
}

static void emit_rpins(FILE *out)
{
	selfpatch::emit_rpins_section(out);

	for (const rpin &pin : rpin::inspect()) {
		tree name = DECL_ASSEMBLER_NAME(pin.refresh_function);

		if (!name || TREE_CODE(name) != IDENTIFIER_NODE)
			pinpoint_fatal(
				"finish-unit: refresh function has no assembler name");

		selfpatch::rpin_desc desc{
			.addr_expr = add_offset_expr(pin.object_symbol,
						     pin.original_offset),
			.size = pin.patch_size,
			.refresh_symbol = IDENTIFIER_POINTER(name),
		};

		selfpatch::emit_rpin(out, desc);
	}

	selfpatch::emit_pop_section(out);
}

void on_finish_unit(void *plugin_data, void *user_data)
{
	FILE *out = asm_out_file;

	selfpatch::emit_comment(out, "SPSLR runtime metadata");

	emit_targets(out);
	emit_ipins(out);
	emit_dpins(out);
	emit_rpins(out);
}
