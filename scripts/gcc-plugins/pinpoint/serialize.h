/* SPDX-License-Identifier: GPL-2.0 */

#ifndef PINPOINT_SERIALIZE_H
#define PINPOINT_SERIALIZE_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace selfpatch
{

/*
 * Entry point is:
 *   __start_spslr_targets
 *   __stop_spslr_targets
 *   __start_spslr_target_refs
 *   __stop_spslr_target_refs
 *   __start_spslr_ipins
 *   __stop_spslr_ipins
 *   __start_spslr_dpins
 *   __stop_spslr_dpins
 *   __start_spslr_rpins
 *   __stop_spslr_rpins
 */

struct target_desc {
	std::string hash_label;
	std::string name_label;
	std::string layout_symbol;
};

struct target_ref_desc {
	std::string ref_label;
	std::string target_label;
};

struct target_layout_desc {
	std::size_t size = 0;
	std::size_t field_cnt = 0;
	std::string fields_symbol;
};

struct target_field_desc {
	std::string name_label;
	std::size_t size = 0;
	std::size_t offset = 0;
	std::size_t alignment = 0;
};

struct ipin_desc {
	std::string addr_expr;
	std::size_t size = 0;
	std::string calculator_symbol;
};

struct dpin_desc {
	std::string addr_expr;
	std::string target_ref_symbol;
};

struct rpin_desc {
	std::string addr_expr;
	std::size_t size = 0;
	std::string refresh_symbol;
};

void emit_comment(FILE *out, std::string_view text);

void emit_push_section(FILE *out, std::string_view name);
void emit_push_comdat_section(FILE *out, std::string_view name,
			      std::string_view group_symbol);
void emit_pop_section(FILE *out);

void emit_targets_section(FILE *out, const std::string &hash);
void emit_target_refs_section(FILE *out, const std::string &hash);
void emit_target_layouts_section(FILE *out, const std::string &hash);
void emit_ipins_section(FILE *out);
void emit_dpins_section(FILE *out);
void emit_rpins_section(FILE *out);
void emit_strtab_section(FILE *out);

void emit_label(FILE *out, std::string_view label);
void emit_hidden_global_label(FILE *out, std::string_view label);

std::string make_local_label(std::string_view stem);
std::string emit_strtab_entry(FILE *out, std::string_view value);

void emit_target(FILE *out, const target_desc &target);
void emit_target_ref(FILE *out, const std::string &hash);
void emit_target_layout(FILE *out, const target_layout_desc &layout);
void emit_target_field(FILE *out, const target_field_desc &field);
void emit_ipin(FILE *out, const ipin_desc &ipin);
void emit_dpin(FILE *out, const dpin_desc &dpin);
void emit_rpin(FILE *out, const rpin_desc &rpin);

void emit_quad(FILE *out, std::size_t value);
void emit_quad_symbol(FILE *out, std::string_view symbol);
void emit_quad_expr(FILE *out, std::string_view expr);
void emit_bytes(FILE *out, const void *data, std::size_t size);
void emit_c_string(FILE *out, std::string_view value);

std::string comdat_target_symbol(const std::string &hash);
std::string comdat_target_ref_symbol(const std::string &hash);
std::string target_symbol(const std::string &hash);
std::string target_ref_symbol(const std::string &hash);
std::string target_layout_symbol(const std::string &hash);

} // namespace selfpatch

#endif
