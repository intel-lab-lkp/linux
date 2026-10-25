// SPDX-License-Identifier: GPL-2.0-only

#include <gcc-plugin.h>
#include <tree.h>
#include <gimple.h>
#include <rtl.h>
#include <diagnostic.h>
#include <ggc.h>

#include <cstring>
#include <algorithm>
#include <cinttypes>

#include "pinpoint.h"
#include "ipin_registry.h"
#include "target_registry.h"

#define PINPOINT_IPIN_MARKER "spslr_ipin_marker"
#define PINPOINT_IPIN_SYMBOL_PREFIX "spslr_ipin_" /* suffixed with "<uid>" */
#define PINPOINT_IPIN_WIDTH_SYMBOL_PREFIX \
	"spslr_ipin_width_" /* suffixed with "<uid>" */

static ipin::handle next_ipin_handle = 0;
static std::map<ipin::handle, ipin> ipins;

PINPOINT_GC_PRESERVE_CALLBACK()
{
	for (const auto &[h, pin] : ipins)
		PINPOINT_GC_MARK_TREE(pin.calculator);
}

static ipin *get_pin(ipin::handle pin)
{
	auto it = ipins.find(pin);
	return it == ipins.end() ? nullptr : &it->second;
}

std::size_t ipin::kind_size_bytes(kind patch_kind)
{
	switch (patch_kind) {
	case kind::s8:
	case kind::u8:
		return 1;

	case kind::s16:
	case kind::u16:
		return 2;

	case kind::s32:
	case kind::u32:
		return 4;

	case kind::s64:
	case kind::u64:
		return 8;
	}

	gcc_unreachable();
}

static bool kind_signed_p(ipin::kind patch_kind)
{
	switch (patch_kind) {
	case ipin::kind::s8:
	case ipin::kind::s16:
	case ipin::kind::s32:
	case ipin::kind::s64:
		return true;

	case ipin::kind::u8:
	case ipin::kind::u16:
	case ipin::kind::u32:
	case ipin::kind::u64:
		return false;
	}

	gcc_unreachable();
}

ipin::handle ipin::make_deferred(tree calculator, std::uint64_t initial,
				 kind patch_kind)
{
	if (!calculator || TREE_CODE(calculator) != FUNCTION_DECL)
		pinpoint_fatal("ipin: calculator is not a function");

	const std::size_t width = ipin::kind_size_bytes(patch_kind);

	if (width < sizeof(std::uint64_t)) {
		const unsigned bits = width * 8;
		const std::uint64_t mask = (std::uint64_t{ 1 } << bits) - 1;

		initial &= mask;
	}

	handle h = next_ipin_handle++;

	ipin pin;
	pin.calculator = calculator;
	pin.initial = initial;
	pin.patch_kind = patch_kind;

	ipins.emplace(h, std::move(pin));
	return h;
}

static bool lhs_matches_kind(tree lhs, ipin::kind patch_kind)
{
	if (!lhs)
		return false;

	tree type = TREE_TYPE(lhs);
	if (!type || !INTEGRAL_TYPE_P(type))
		return false;

	const unsigned precision = TYPE_PRECISION(type);
	const unsigned expected_precision =
		ipin::kind_size_bytes(patch_kind) * 8;

	if (precision != expected_precision)
		return false;

	const bool type_signed = !TYPE_UNSIGNED(type);
	return type_signed == kind_signed_p(patch_kind);
}

static tree make_asm_operand(const char *constraint_text, tree operand_tree)
{
	tree constraint_str =
		build_string(strlen(constraint_text) + 1, constraint_text);
	tree inner_list = build_tree_list(NULL_TREE, constraint_str);
	tree outer_list = build_tree_list(inner_list, operand_tree);
	return outer_list;
}

static const char *x86_instruction(ipin::kind patch_kind)
{
	switch (ipin::kind_size_bytes(patch_kind)) {
	case 1:
		return "movb";
	case 2:
		return "movw";
	case 4:
		return "movl";
	case 8:
		return "movabsq";
	default:
		gcc_unreachable();
	}
}

static const char *x86_output_modifier(ipin::kind patch_kind)
{
	switch (ipin::kind_size_bytes(patch_kind)) {
	case 1:
		return "%b0";
	case 2:
		return "%w0";
	case 4:
		return "%k0";
	case 8:
		return "%0";
	default:
		gcc_unreachable();
	}
}

/*
 * The symbol does not denote executable code as a callable function; it denotes
 * the patchable immediate field inside the instruction stream.
 */
static std::string make_final_x86_64_asm(const std::string &field_symbol,
					 const std::string &width_symbol,
					 ipin::kind patch_kind,
					 std::uint64_t imm)
{
	const std::size_t expected_width = ipin::kind_size_bytes(patch_kind);
	const char *insn = x86_instruction(patch_kind);
	const char *output = x86_output_modifier(patch_kind);

	char buf[1024];

	std::snprintf(buf, sizeof(buf),
		      "# %s\n"
		      "%s $fieldlabel(%" PRIu64 ", %s, %s), %s\n"
		      ".if %s != %zu\n"
		      ".error \"SPSLR ipin fieldlabel has unexpected size\"\n"
		      ".endif",
		      PINPOINT_IPIN_MARKER, insn, imm, field_symbol.c_str(),
		      width_symbol.c_str(), output, width_symbol.c_str(),
		      expected_width);

	return std::string(buf);
}

gimple *ipin::make_gimple_pin(tree lhs, ipin::handle pin)
{
	if (!lhs)
		return nullptr;

	ipin *p = get_pin(pin);
	if (!p)
		pinpoint_fatal("ipin: unknown pin in make_gimple_pin");

	if (!lhs_matches_kind(lhs, p->patch_kind))
		pinpoint_fatal("ipin: output type does not match ipin kind");

	/*
	 * Do not emit the final label here. GCC may duplicate this asm later.
	 * The original pin id is carried only as an input operand.
	 */
	std::string asm_str = "# " PINPOINT_IPIN_MARKER;

	tree arg0 = build_int_cst(size_type_node, pin);

	vec<tree, va_gc> *outputs = NULL;
	vec<tree, va_gc> *inputs = NULL;

	vec_safe_push(outputs, make_asm_operand("=r", lhs));
	vec_safe_push(inputs, make_asm_operand("i", arg0));

	gasm *new_gasm = gimple_build_asm_vec(ggc_strdup(asm_str.c_str()),
					      inputs, outputs, NULL, NULL);
	if (!new_gasm)
		return nullptr;

	/*
	 * Non-volatile is intentional: unused field-offset computations should die
	 * normally. Only offsets that survive optimization become instruction pins.
	 */
	gimple_asm_set_volatile(new_gasm, false);

	p->status = state::pin;
	return new_gasm;
}

static bool extract_asm_operands(rtx x, rtx &asm_out)
{
	if (!x)
		return false;

	if (GET_CODE(x) == ASM_OPERANDS) {
		asm_out = x;
		return true;
	}

	if (GET_CODE(x) == SET)
		return extract_asm_operands(SET_SRC(x), asm_out);

	if (GET_CODE(x) == PARALLEL) {
		for (int i = 0; i < XVECLEN(x, 0); ++i) {
			if (extract_asm_operands(XVECEXP(x, 0, i), asm_out))
				return true;
		}
	}

	return false;
}

ipin::handle ipin::identify_rtl_pin(rtx x)
{
	rtx asm_rtx = nullptr;
	if (!extract_asm_operands(x, asm_rtx))
		return invalid;

	if (!asm_rtx || GET_CODE(asm_rtx) != ASM_OPERANDS)
		return invalid;

	const char *templ = ASM_OPERANDS_TEMPLATE(asm_rtx);
	if (!templ || !std::strstr(templ, PINPOINT_IPIN_MARKER))
		return invalid;

	if (ASM_OPERANDS_INPUT_LENGTH(asm_rtx) != 1)
		pinpoint_fatal(
			"ipin: RTL pin asm has invalid number of inputs");

	rtx in0 = ASM_OPERANDS_INPUT(asm_rtx, 0);
	if (!CONST_INT_P(in0))
		pinpoint_fatal("ipin: RTL ipin id is not CONST_INT");

	return static_cast<handle>(INTVAL(in0));
}

void ipin::mark_live(ipin::handle pin, rtx at)
{
	ipin::handle found = identify_rtl_pin(at);

	if (found != pin) {
		pinpoint_fatal(
			"ipin: mark_live called with mismatching RTL pin");
	}

	rtx asm_rtx = nullptr;

	if (!extract_asm_operands(at, asm_rtx) || !asm_rtx ||
	    GET_CODE(asm_rtx) != ASM_OPERANDS) {
		pinpoint_fatal(
			"ipin: mark_live could not recover ASM_OPERANDS");
	}

	ipin *p = get_pin(pin);
	if (!p) {
		pinpoint_fatal("ipin: tried to mark unknown pin live");
	}

	ipin::handle live_handle = pin;
	ipin *live_pin = p;

	if (p->status == state::live) {
		live_handle = next_ipin_handle++;

		ipin clone = *p;
		clone.status = state::pin;
		clone.symbol.clear();

		auto inserted = ipins.emplace(live_handle, std::move(clone));
		live_pin = &inserted.first->second;
	}

	live_pin->status = state::live;

	const std::string handle_suffix = std::to_string(live_handle);

	live_pin->symbol =
		".L" + std::string(PINPOINT_IPIN_SYMBOL_PREFIX) + handle_suffix;

	const std::string width_symbol =
		".L" + std::string(PINPOINT_IPIN_WIDTH_SYMBOL_PREFIX) +
		handle_suffix;

	std::string final_asm =
		make_final_x86_64_asm(live_pin->symbol, width_symbol,
				      live_pin->patch_kind, live_pin->initial);

	XSTR(asm_rtx, 0) = ggc_strdup(final_asm.c_str());
}

std::size_t ipin::live_count()
{
	std::size_t n = 0;

	for (const auto &[h, pin] : ipins) {
		if (pin.status == state::live)
			++n;
	}

	return n;
}

const std::map<ipin::handle, ipin> &ipin::inspect()
{
	return ipins;
}

const ipin *ipin::inspect(ipin::handle pin)
{
	return get_pin(pin);
}

void ipin::reset()
{
	ipins.clear();
	next_ipin_handle = 0;
}
