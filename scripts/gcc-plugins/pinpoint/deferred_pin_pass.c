// SPDX-License-Identifier: GPL-2.0-only

#include <gcc-plugin.h>
#include <tree.h>
#include <stringpool.h>
#include <tree-iterator.h>
#include <tree-pass.h>
#include <gimple.h>
#include <gimplify.h>
#include <gimple-iterator.h>
#include <gimplify-me.h>
#include <cgraph.h>
#include <deferred-cst.h>
#include <function.h>
#include <internal-fn.h>
#include <tree-cfg.h>
#include <diagnostic.h>
#include <ggc.h>
#include <gimple-pretty-print.h>

#include <cstdint>
#include <string>
#include <map>

#include "pinpoint.h"
#include "passes.h"
#include "serialize.h"
#include "rpin_registry.h"
#include "dpin_registry.h"
#include "ipin_registry.h"
#include "target_registry.h"

static const pass_data deferred_pin_pass_data = { SIMPLE_IPA_PASS,
						  "spslr-deferred-pin",
						  OPTGROUP_NONE,
						  TV_NONE,
						  0,
						  0,
						  0,
						  0,
						  0 };

deferred_pin_pass::deferred_pin_pass(gcc::context *ctxt)
	: simple_ipa_opt_pass(deferred_pin_pass_data, ctxt)
{
}

/*
 * Generated calculator/refresh functions are queued here rather than
 * immediately added to the call graph.  They are constructed while the pass
 * is walking existing functions/static initializers, then gimplified and
 * registered with the call graph after all lowering is complete.
 */
static std::vector<tree> pending_generated_functions;

static unsigned HOST_WIDE_INT next_calculator_id;
static unsigned HOST_WIDE_INT next_refresh_id;

static tree const_void_pointer_type = NULL_TREE;
static tree uint64_pointer_type = NULL_TREE;
static tree offset_getter_function_type = NULL_TREE;
static tree offset_getter_pointer_type = NULL_TREE;

static std::map<std::string, tree> target_ref_decls;

PINPOINT_GC_PRESERVE_CALLBACK()
{
	PINPOINT_GC_MARK_TREE(const_void_pointer_type);
	PINPOINT_GC_MARK_TREE(uint64_pointer_type);
	PINPOINT_GC_MARK_TREE(offset_getter_function_type);
	PINPOINT_GC_MARK_TREE(offset_getter_pointer_type);

	for (const auto &[_, decl] : target_ref_decls)
		PINPOINT_GC_MARK_TREE(decl);

	for (tree fn : pending_generated_functions)
		PINPOINT_GC_MARK_TREE(fn);
}

static void ensure_generated_function_abi()
{
	if (offset_getter_pointer_type)
		return;

	tree const_void_type =
		build_qualified_type(void_type_node, TYPE_QUAL_CONST);

	const_void_pointer_type = build_pointer_type(const_void_type);

	uint64_pointer_type = build_pointer_type(uint64_type_node);

	/*
	 * int get_offset(
	 *     const void *target_ref,
	 *     uint64_t field_index,
	 *     uint64_t *offset);
	 */
	offset_getter_function_type = build_function_type_list(
		integer_type_node, const_void_pointer_type, uint64_type_node,
		uint64_pointer_type, NULL_TREE);

	offset_getter_pointer_type =
		build_pointer_type(offset_getter_function_type);
}

static void reset_deferred_function_abi()
{
	const_void_pointer_type = NULL_TREE;
	uint64_pointer_type = NULL_TREE;
	offset_getter_function_type = NULL_TREE;
	offset_getter_pointer_type = NULL_TREE;
	target_ref_decls.clear();
}

/*
 * Create a symbolic reference to the target's runtime descriptor.  The
 * declaration's C type is intentionally irrelevant: generated code never
 * accesses the object itself, only takes its address and passes that address
 * to the runtime offset getter.
 */
static tree target_ref_decl_for_field(tree field)
{
	tree target_type = target::from_field(field);
	const target *target_info = target::inspect(target_type);

	if (!target_info) {
		pinpoint_fatal_loc(DECL_SOURCE_LOCATION(field),
				   "runtime-offset field does not belong "
				   "to a registered target");
	}

	const std::string symbol =
		selfpatch::target_ref_symbol(target_info->hash);

	auto it = target_ref_decls.find(symbol);
	if (it != target_ref_decls.end())
		return it->second;

	/*
	 * Only the address of this declaration is used. GCC does not need
	 * to know the actual struct spslr_target_ref representation.
	 */
	tree decl = build_decl(UNKNOWN_LOCATION, VAR_DECL,
			       get_identifier(symbol.c_str()),
			       unsigned_char_type_node);

	DECL_EXTERNAL(decl) = 1;
	TREE_PUBLIC(decl) = 1;
	DECL_ARTIFICIAL(decl) = 1;
	DECL_IGNORED_P(decl) = 1;
	TREE_USED(decl) = 1;

	SET_DECL_ASSEMBLER_NAME(decl, get_identifier(symbol.c_str()));

	target_ref_decls.emplace(symbol, decl);
	return decl;
}

/*
 * Construction state for a generated calculator/refresh function.
 *
 * Runtime field-offset lowering may append failure checks and introduce
 * addressable offset temporaries, so expression lowering builds the function
 * body incrementally through this object.
 */
struct generated_body {
	tree function = NULL_TREE;
	tree result_decl = NULL_TREE;
	tree getter_parameter = NULL_TREE;

	tree locals = NULL_TREE;
	tree statements = NULL_TREE;
};

static tree make_parameter(tree function, location_t loc, const char *name,
			   tree type)
{
	tree parameter = build_decl(loc, PARM_DECL, get_identifier(name), type);

	DECL_ARG_TYPE(parameter) = type;
	DECL_CONTEXT(parameter) = function;
	DECL_ARTIFICIAL(parameter) = 1;
	DECL_IGNORED_P(parameter) = 1;

	return parameter;
}

static tree make_status_return(location_t loc, tree result_decl, int status)
{
	tree assignment = build2_loc(loc, MODIFY_EXPR, integer_type_node,
				     result_decl,
				     build_int_cst(integer_type_node, status));

	return build1_loc(loc, RETURN_EXPR, void_type_node, assignment);
}

static tree add_uint64_local(generated_body *body, location_t loc,
			     const char *name)
{
	tree local = build_decl(loc, VAR_DECL, get_identifier(name),
				uint64_type_node);

	DECL_CONTEXT(local) = body->function;
	DECL_ARTIFICIAL(local) = 1;
	DECL_IGNORED_P(local) = 1;
	TREE_USED(local) = 1;
	TREE_ADDRESSABLE(local) = 1;

	TREE_CHAIN(local) = body->locals;
	body->locals = local;

	return local;
}

/*
 * Lower a deferred field offset inside a generated function.
 *
 * Emit:
 *
 *     uint64_t offset;
 *     if (get_offset(&target_ref, field_index, &offset) != 0)
 *         return -1;
 *
 * and return OFFSET converted to RESULT_TYPE for use in the expression
 * currently being constructed.
 */
static tree build_runtime_field_offset(location_t loc, tree field,
				       tree result_type, generated_body *body)
{
	if (!body || !body->getter_parameter)
		pinpoint_fatal_loc(loc, "runtime field-offset lowering has "
					"no offset getter");

	tree target_ref_decl = target_ref_decl_for_field(field);

	tree target_ref_address = build_fold_addr_expr(target_ref_decl);

	target_ref_address = fold_convert_loc(loc, const_void_pointer_type,
					      target_ref_address);

	tree field_index =
		build_int_cst(uint64_type_node, target::field_index(field));

	tree offset = add_uint64_local(body, loc, "spslr_runtime_offset");

	tree offset_address = build_fold_addr_expr(offset);

	tree arguments[] = {
		target_ref_address,
		field_index,
		offset_address,
	};

	tree call = build_call_array_loc(loc, integer_type_node,
					 body->getter_parameter, 3, arguments);

	/*
	 * if (get_offset(...) != 0)
	 *     return -1;
	 */
	tree failed = build2_loc(loc, NE_EXPR, boolean_type_node, call,
				 build_int_cst(integer_type_node, 0));

	tree failure_return = make_status_return(loc, body->result_decl, -1);

	tree check = build3_loc(loc, COND_EXPR, void_type_node, failed,
				failure_return, build_empty_stmt(loc));

	append_to_statement_list(check, &body->statements);

	return fold_convert_loc(loc, result_type, offset);
}

static bool integer_pin_type_p(tree type)
{
	if (!type || !INTEGRAL_TYPE_P(type))
		return false;

	switch (TYPE_PRECISION(type)) {
	case 8:
	case 16:
	case 32:
	case 64:
		return true;
	default:
		return false;
	}
}

static ipin::kind ipin_kind_for_type(tree type)
{
	if (!integer_pin_type_p(type))
		pinpoint_fatal("cannot create ipin for unsupported type");

	const bool is_unsigned = TYPE_UNSIGNED(type);

	switch (TYPE_PRECISION(type)) {
	case 8:
		return is_unsigned ? ipin::kind::u8 : ipin::kind::s8;
	case 16:
		return is_unsigned ? ipin::kind::u16 : ipin::kind::s16;
	case 32:
		return is_unsigned ? ipin::kind::u32 : ipin::kind::s32;
	case 64:
		return is_unsigned ? ipin::kind::u64 : ipin::kind::s64;
	default:
		gcc_unreachable();
	}
}

/*
 * These helpers may only be used while processing the contents of a known
 * DEFERRED_CST_EXPR.
 */
static bool field_offset_call_p(tree expr)
{
	return expr && TREE_CODE(expr) == CALL_EXPR &&
	       CALL_EXPR_IFN(expr) == IFN_DEFERRED_CST_FIELD_OFFSET;
}

static tree field_from_offset_call(tree call)
{
	if (!field_offset_call_p(call) || call_expr_nargs(call) != 1) {
		pinpoint_fatal_loc(
			EXPR_LOCATION(call),
			"malformed deferred field-offset expression");
	}

	tree field =
		deferred_cst_ifn_field_offset_field(CALL_EXPR_ARG(call, 0));

	if (!field || TREE_CODE(field) != FIELD_DECL) {
		pinpoint_fatal_loc(EXPR_LOCATION(call),
				   "deferred field-offset token has no field");
	}

	return field;
}

enum class substitute_mode { initial, runtime };

/*
 * EXPR is known to be inside a DEFERRED_CST_EXPR.
 *
 * In initial mode, replace each field-offset IFN with the original
 * compile-time byte offset.
 *
 * In runtime mode, replace each field-offset IFN with a load from the
 * target's runtime-offset array.
 */
static tree substitute_field_offsets(tree expr, substitute_mode mode,
				     generated_body *body = nullptr)
{
	if (!expr)
		return NULL_TREE;

	if (CONSTANT_CLASS_P(expr))
		return expr;

	if (TREE_CODE(expr) == DEFERRED_CST_EXPR) {
		pinpoint_fatal_loc(EXPR_LOCATION(expr),
				   "nested DEFERRED_CST_EXPR");
	}

	if (field_offset_call_p(expr)) {
		tree field = field_from_offset_call(expr);

		if (mode == substitute_mode::initial) {
			return fold_convert_loc(EXPR_LOCATION(expr),
						TREE_TYPE(expr),
						byte_position(field));
		}

		return build_runtime_field_offset(EXPR_LOCATION(expr), field,
						  TREE_TYPE(expr), body);
	}

	if (!deferred_cst_operator_p(TREE_CODE(expr))) {
		pinpoint_fatal_loc(EXPR_LOCATION(expr),
				   "unsupported operation %qs inside "
				   "DEFERRED_CST_EXPR",
				   get_tree_code_name(TREE_CODE(expr)));
	}

	tree copy = copy_node(expr);

	for (int i = 0; i < TREE_OPERAND_LENGTH(expr); ++i) {
		TREE_OPERAND(copy, i) = substitute_field_offsets(
			TREE_OPERAND(expr, i), mode, body);
	}

	return mode == substitute_mode::initial ? fold(copy) : copy;
}

/*
 * Return whether EXPR, which is known to be inside a
 * DEFERRED_CST_EXPR, depends on at least one deferred field offset.
 */
static bool deferred_inner_depends_p(tree expr)
{
	if (!expr || CONSTANT_CLASS_P(expr))
		return false;

	if (TREE_CODE(expr) == DEFERRED_CST_EXPR) {
		pinpoint_fatal_loc(EXPR_LOCATION(expr),
				   "nested DEFERRED_CST_EXPR");
	}

	if (field_offset_call_p(expr))
		return true;

	if (!deferred_cst_operator_p(TREE_CODE(expr))) {
		pinpoint_fatal_loc(EXPR_LOCATION(expr),
				   "unsupported operation %qs inside "
				   "DEFERRED_CST_EXPR",
				   get_tree_code_name(TREE_CODE(expr)));
	}

	for (int i = 0; i < TREE_OPERAND_LENGTH(expr); ++i) {
		if (deferred_inner_depends_p(TREE_OPERAND(expr, i))) {
			return true;
		}
	}

	return false;
}

static void set_local_function_assembler_name(tree function,
					      const std::string &name)
{
	gcc_assert(function);
	gcc_assert(TREE_CODE(function) == FUNCTION_DECL);

	/*
	 * GNU as normally removes symbols whose names begin with ".L".
	 * References from SPSLR metadata are resolved to the containing
	 * section symbol plus the function's section-relative offset.
	 */
	std::string assembler_name = ".L" + name;

	SET_DECL_ASSEMBLER_NAME(function,
				get_identifier(assembler_name.c_str()));
}

/*
 * Build the runtime calculator associated with one deferred instruction pin.
 *
 * The calculator reconstructs the original expression using runtime field
 * offsets and writes the resulting value through RESULT.  Thus, the patcher
 * can call the calculator to produce a patch-site's value.
 */
static tree make_calculator(tree expression)
{
	location_t loc = EXPR_LOCATION(expression);

	ensure_generated_function_abi();

	std::string name = "__spslr_deferred_calculator_" +
			   std::to_string(next_calculator_id++);

	/*
	 * int calculator(
	 *     spslr_offset_getter get_offset,
	 *     uint64_t *result);
	 */
	tree fn_type = build_function_type_list(integer_type_node,
						offset_getter_pointer_type,
						uint64_pointer_type, NULL_TREE);

	tree fn = build_fn_decl(name.c_str(), fn_type);

	set_local_function_assembler_name(fn, name);

	TREE_PUBLIC(fn) = 0;
	DECL_EXTERNAL(fn) = 0;
	DECL_ARTIFICIAL(fn) = 1;
	DECL_IGNORED_P(fn) = 1;
	TREE_USED(fn) = 1;
	DECL_PRESERVE_P(fn) = 1;
	DECL_UNINLINABLE(fn) = 1;
	DECL_CONTEXT(fn) = NULL_TREE;

	set_decl_section_name(fn, ".spslr.calc.text");

	tree getter_parameter = make_parameter(fn, loc, "get_offset",
					       offset_getter_pointer_type);

	tree output_parameter =
		make_parameter(fn, loc, "result", uint64_pointer_type);

	TREE_CHAIN(getter_parameter) = output_parameter;
	DECL_ARGUMENTS(fn) = getter_parameter;

	tree result_decl =
		build_decl(loc, RESULT_DECL, NULL_TREE, integer_type_node);

	DECL_ARTIFICIAL(result_decl) = 1;
	DECL_IGNORED_P(result_decl) = 1;
	DECL_CONTEXT(result_decl) = fn;
	DECL_RESULT(fn) = result_decl;

	generated_body body;
	body.function = fn;
	body.result_decl = result_decl;
	body.getter_parameter = getter_parameter;
	body.statements = alloc_stmt_list();

	tree value = substitute_field_offsets(expression,
					      substitute_mode::runtime, &body);

	value = fold_convert_loc(loc, uint64_type_node, value);

	tree output = build_simple_mem_ref(output_parameter);

	TREE_TYPE(output) = uint64_type_node;

	tree store =
		build2_loc(loc, MODIFY_EXPR, uint64_type_node, output, value);

	append_to_statement_list(store, &body.statements);
	append_to_statement_list(make_status_return(loc, result_decl, 0),
				 &body.statements);

	tree block = make_node(BLOCK);
	TREE_USED(block) = 1;
	BLOCK_SUPERCONTEXT(block) = fn;
	DECL_INITIAL(fn) = block;

	DECL_SAVED_TREE(fn) = build3_loc(loc, BIND_EXPR, void_type_node,
					 body.locals, body.statements, block);

	pending_generated_functions.push_back(fn);
	return fn;
}

static void materialize_pending_generated_functions()
{
	for (tree fn : pending_generated_functions) {
		push_struct_function(fn, false);
		pop_cfun();

		gcc_assert(cfun == NULL);
		gcc_assert(current_function_decl == NULL_TREE);
		gcc_assert(DECL_STRUCT_FUNCTION(fn));

		gimplify_function_tree(fn);
		cgraph_node::add_new_function(fn, false);
	}

	pending_generated_functions.clear();
}

static std::uint64_t initial_integer_value(tree expression)
{
	tree initial =
		substitute_field_offsets(expression, substitute_mode::initial);

	initial = fold(initial);

	/*
	 * Require an actual integer constant, rather than accepting any
	 * CONSTANT_CLASS_P node.
	 */
	if (!initial || TREE_CODE(initial) != INTEGER_CST) {
		pinpoint_fatal_loc(EXPR_LOCATION(expression),
				   "deferred instruction pin did not "
				   "evaluate to an integer");
	}

	initial = fold_convert(size_type_node, initial);

	if (!initial || TREE_CODE(initial) != INTEGER_CST) {
		pinpoint_fatal_loc(EXPR_LOCATION(expression),
				   "could not normalize deferred "
				   "instruction pin");
	}

	return static_cast<std::uint64_t>(tree_to_uhwi(initial));
}

static tree materialize_integer_pin(tree expression, gimple_stmt_iterator *gsi)
{
	tree expression_type = TREE_TYPE(expression);

	if (!integer_pin_type_p(expression_type)) {
		pinpoint_fatal_loc(
			EXPR_LOCATION(expression),
			"instruction pin must have a signed or "
			"unsigned 8, 16, 32, or 64-bit integer type");
	}

	ipin::kind patch_kind = ipin_kind_for_type(expression_type);
	tree calculator = make_calculator(expression);
	std::uint64_t initial = initial_integer_value(expression);

	ipin::handle handle =
		ipin::make_deferred(calculator, initial, patch_kind);

	/*
	 * The output temporary retains the expression's exact signedness and
	 * width. GCC will insert any required extension or conversion at its
	 * use sites.
	 */
	tree value = create_tmp_var(expression_type, "spslr_deferred_value");

	gimple *pin_stmt = ipin::make_gimple_pin(value, handle);

	if (!pin_stmt) {
		pinpoint_fatal_loc(EXPR_LOCATION(expression),
				   "failed to construct instruction pin");
	}

	gsi_insert_before(gsi, pin_stmt, GSI_SAME_STMT);
	return value;
}

struct lowered_expr {
	tree value;
	bool deferred;
};

/*
 * Lower one subtree inside a known DEFERRED_CST_EXPR.
 *
 * A maximal integral subtree that depends on a deferred field offset becomes
 * one ipin. Non-integral operations are rebuilt as ordinary runtime
 * operations.
 *
 * If an integral subtree itself contains floating-point operations, those
 * operations remain inside its calculator.
 */
static lowered_expr lower_deferred_inner(tree expr, gimple_stmt_iterator *gsi)
{
	if (!expr)
		return { NULL_TREE, false };

	if (TREE_CODE(expr) == DEFERRED_CST_EXPR) {
		pinpoint_fatal_loc(EXPR_LOCATION(expr),
				   "nested DEFERRED_CST_EXPR");
	}

	if (!deferred_inner_depends_p(expr)) {
		return { expr, false };
	}

	/*
	 * This is the maximal integral deferred subtree. Do not descend into
	 * it: the entire expression belongs in one calculator.
	 */
	if (integer_pin_type_p(TREE_TYPE(expr))) {
		return { materialize_integer_pin(expr, gsi), true };
	}

	/*
	 * Field-offset IFNs have sizetype, so reaching this condition would
	 * indicate a malformed deferred expression.
	 */
	if (field_offset_call_p(expr)) {
		pinpoint_fatal_loc(EXPR_LOCATION(expr),
				   "deferred field-offset IFN has "
				   "non-integral type");
	}

	if (!deferred_cst_operator_p(TREE_CODE(expr))) {
		pinpoint_fatal_loc(EXPR_LOCATION(expr),
				   "unsupported non-integral operation %qs "
				   "inside DEFERRED_CST_EXPR",
				   get_tree_code_name(TREE_CODE(expr)));
	}

	tree copy = copy_node(expr);
	bool deferred = false;

	for (int i = 0; i < TREE_OPERAND_LENGTH(expr); ++i) {
		lowered_expr operand =
			lower_deferred_inner(TREE_OPERAND(expr, i), gsi);

		TREE_OPERAND(copy, i) = operand.value;

		deferred |= operand.deferred;
	}

	if (!deferred) {
		pinpoint_fatal_loc(EXPR_LOCATION(expr),
				   "lost deferred dependency while lowering "
				   "DEFERRED_CST_EXPR");
	}

	return { copy, true };
}

/*
 * This is the sole entry point into deferred-expression lowering.
 */
static tree lower_deferred_wrapper(tree wrapper, gimple_stmt_iterator *gsi)
{
	if (!wrapper || TREE_CODE(wrapper) != DEFERRED_CST_EXPR) {
		pinpoint_fatal("lower_deferred_wrapper called without "
			       "DEFERRED_CST_EXPR");
	}

	tree inner = TREE_OPERAND(wrapper, 0);

	if (!deferred_inner_depends_p(inner)) {
		pinpoint_fatal_loc(EXPR_LOCATION(wrapper),
				   "DEFERRED_CST_EXPR contains no "
				   "deferred field offset");
	}

	lowered_expr lowered = lower_deferred_inner(inner, gsi);

	if (!lowered.deferred) {
		pinpoint_fatal_loc(EXPR_LOCATION(wrapper),
				   "failed to lower DEFERRED_CST_EXPR");
	}

	/*
	 * The result can contain ordinary runtime floating-point operations or
	 * conversions from normalized 64-bit ipin values.
	 */
	return lowered.value;
}

/* Breaks a DEFERRED_CST_COMPONENT_REF REF apart into pointer
   arithmetic.  The field offset in the resulting expression is
   represented by a call to IFN_DEFERRED_CST_FIELD_OFFSET.  That
   call is additionally wrapped in a DEFERRED_CST_EXPR.  For bit-
   fields, the expression is represented by a BIT_FIELD_REF
   around the pointer arithmetic that accesses the field's
   representative.  The base of REF must be addressable.  */
static tree deferred_cst_lower_component_ref(tree ref,
					     gimple_stmt_iterator *gsi)
{
	gcc_assert(ref);
	gcc_assert(TREE_CODE(ref) == DEFERRED_CST_COMPONENT_REF);

	location_t loc = EXPR_LOCATION(ref);
	tree type = TREE_TYPE(ref);
	tree base = TREE_OPERAND(ref, 0);
	tree field = TREE_OPERAND(ref, 1);

	gcc_assert(field);
	gcc_assert(TREE_CODE(field) == FIELD_DECL);

	tree randomized_field = NULL_TREE;
	if (DECL_BIT_FIELD(field))
		randomized_field = DECL_BIT_FIELD_REPRESENTATIVE(field);
	else
		randomized_field = field;

	gcc_assert(randomized_field);
	gcc_assert(TREE_CODE(randomized_field) == FIELD_DECL);
	gcc_assert(!DECL_BIT_FIELD(randomized_field));

	tree randomized_field_type = TREE_TYPE(randomized_field);
	tree randomized_field_ptr_type =
		build_pointer_type(randomized_field_type);

	tree base_ptr = build_fold_addr_expr(base);
	tree offset = deferred_cst_build_expr(
		deferred_cst_call_ifn_field_offset(loc, randomized_field));

	tree randomized_field_ptr =
		fold_build_pointer_plus_loc(loc, base_ptr, offset);
	randomized_field_ptr = fold_convert_loc(loc, randomized_field_ptr_type,
						randomized_field_ptr);

	/*
	 * Materialize the computed address immediately.  This keeps the
	 * replacement MEM_REF itself in GIMPLE form instead of embedding
	 * pointer arithmetic underneath it.
	 */
	tree address_tmp = create_tmp_var(randomized_field_ptr_type,
					  "spslr_deferred_addr");

	gimple *address_stmt =
		gimple_build_assign(address_tmp, randomized_field_ptr);
	gimple_set_location(address_stmt, loc);
	gsi_insert_before(gsi, address_stmt, GSI_SAME_STMT);

	tree randomized_field_ref = build_simple_mem_ref(address_tmp);
	SET_EXPR_LOCATION(randomized_field_ref, loc);

	TREE_READONLY(randomized_field_ref) = TREE_READONLY(ref);
	TREE_THIS_VOLATILE(randomized_field_ref) = TREE_THIS_VOLATILE(ref);
	TREE_SIDE_EFFECTS(randomized_field_ref) = TREE_SIDE_EFFECTS(ref);

	if (!DECL_BIT_FIELD(field)) {
		TREE_TYPE(randomized_field_ref) = type;
		return randomized_field_ref;
	}

	/* Reconstruct the bit-field over the representative storage.
	   Operand 2 of BIT_FIELD_REF is the field width in bits; operand
	   3 is its bit position relative to operand 0.  */
	tree field_position = bit_position(field);
	tree representative_position = bit_position(randomized_field);

	gcc_assert(field_position);
	gcc_assert(representative_position);
	gcc_assert(TREE_CODE(field_position) == INTEGER_CST);
	gcc_assert(TREE_CODE(representative_position) == INTEGER_CST);
	gcc_assert(tree_fits_uhwi_p(field_position));
	gcc_assert(tree_fits_uhwi_p(representative_position));

	unsigned HOST_WIDE_INT field_bit_position =
		tree_to_uhwi(field_position);
	unsigned HOST_WIDE_INT representative_bit_position =
		tree_to_uhwi(representative_position);

	gcc_assert(field_bit_position >= representative_bit_position);

	unsigned HOST_WIDE_INT relative_bit_position =
		field_bit_position - representative_bit_position;

	tree bit_size = DECL_SIZE(field);

	gcc_assert(bit_size);
	gcc_assert(TREE_CODE(bit_size) == INTEGER_CST);

	tree bit_ref = build3_loc(loc, BIT_FIELD_REF, type,
				  randomized_field_ref, bit_size,
				  bitsize_int(relative_bit_position));

	TREE_READONLY(bit_ref) = TREE_READONLY(ref);
	TREE_THIS_VOLATILE(bit_ref) = TREE_THIS_VOLATILE(ref);
	TREE_SIDE_EFFECTS(bit_ref) = TREE_SIDE_EFFECTS(ref);

	return bit_ref;
}

struct lowering_walk_context {
	gimple_stmt_iterator *gsi;
	bool changed;
};

/*
 * Phase one: lower only DEFERRED_CST_COMPONENT_REF.
 *
 * This callback does not inspect or lower DEFERRED_CST_EXPR nodes. The
 * component-ref helper may introduce such nodes around field-offset IFNs;
 * those wrappers are left for phase two.
 */

static tree lower_component_ref_tree(tree *tp, int *walk_subtrees, void *data)
{
	tree node = *tp;

	if (!node)
		return NULL_TREE;

	if (TYPE_P(node) || DECL_P(node)) {
		*walk_subtrees = 0;
		return NULL_TREE;
	}

	/*
	 * Phase one must not enter a deferred constant boundary.  Any
	 * DEFERRED_CST_COMPONENT_REF below this wrapper belongs to the
	 * expression represented by the wrapper and is handled in the
	 * next phase.
	 */
	if (TREE_CODE(node) == DEFERRED_CST_EXPR) {
		*walk_subtrees = 0;
		return NULL_TREE;
	}

	auto *context = static_cast<lowering_walk_context *>(data);

	if (TREE_CODE(node) != DEFERRED_CST_COMPONENT_REF)
		return NULL_TREE;

	/* Lower nested component accesses before lowering the current access. */
	*walk_subtrees = 0;

	walk_tree(&TREE_OPERAND(node, 0), lower_component_ref_tree, context,
		  NULL);

	/*
	 * The base is now free of deferred component references, so it is safe
	 * to construct its address and lower the current access.
	 */
	*tp = deferred_cst_lower_component_ref(node, context->gsi);
	context->changed = true;
	return NULL_TREE;
}

/*
 * Phase two: find only complete DEFERRED_CST_EXPR wrappers.
 *
 * Outside such a wrapper, this callback does not recognize field-offset IFNs
 * or component references.
 */
static tree lower_deferred_expr_tree(tree *tp, int *walk_subtrees, void *data)
{
	tree node = *tp;

	if (!node)
		return NULL_TREE;

	if (TYPE_P(node) || DECL_P(node)) {
		*walk_subtrees = 0;
		return NULL_TREE;
	}

	if (TREE_CODE(node) != DEFERRED_CST_EXPR)
		return NULL_TREE;

	auto *context = static_cast<lowering_walk_context *>(data);

	*tp = lower_deferred_wrapper(node, context->gsi);

	/*
	 * The complete deferred boundary has been consumed. Do not enter the
	 * original expression or the generated replacement through the generic
	 * walker.
	 */
	*walk_subtrees = 0;
	context->changed = true;

	return NULL_TREE;
}

static void walk_gimple_trees_in_function(function *fn,
					  tree (*callback)(tree *, int *,
							   void *))
{
	basic_block bb;

	FOR_EACH_BB_FN(bb, fn)
	{
		for (gimple_stmt_iterator gsi = gsi_start_bb(bb);
		     !gsi_end_p(gsi); gsi_next(&gsi)) {
			gimple *stmt = gsi_stmt(gsi);

			lowering_walk_context context{ .gsi = &gsi,
						       .changed = false };

			for (unsigned i = 0; i < gimple_num_ops(stmt); ++i) {
				tree *operand = gimple_op_ptr(stmt, i);

				if (!operand || !*operand)
					continue;

				walk_tree(operand, callback, &context, NULL);
			}

			if (context.changed)
				gimple_regimplify_operands(stmt, &gsi);
		}
	}
}

static bool initializer_has_deferred(tree expr)
{
	if (!expr || DECL_P(expr) || TYPE_P(expr))
		return false;

	if (TREE_CODE(expr) == DEFERRED_CST_EXPR ||
	    TREE_CODE(expr) == DEFERRED_CST_COMPONENT_REF)
		return true;

	if (TREE_CODE(expr) == CONSTRUCTOR) {
		unsigned HOST_WIDE_INT i;
		tree index, value;

		FOR_EACH_CONSTRUCTOR_ELT(CONSTRUCTOR_ELTS(expr), i, index,
					 value)
		{
			if (initializer_has_deferred(value))
				return true;
		}

		return false;
	}

	for (int i = 0; i < TREE_OPERAND_LENGTH(expr); ++i) {
		if (initializer_has_deferred(TREE_OPERAND(expr, i)))
			return true;
	}

	return false;
}

enum class initializer_mode { initial, runtime };

static tree transform_initializer_expr(tree expr, initializer_mode mode,
				       generated_body *body = nullptr)
{
	if (!expr || DECL_P(expr) || TYPE_P(expr) || CONSTANT_CLASS_P(expr))
		return expr;

	location_t loc = EXPR_LOCATION(expr);

	if (TREE_CODE(expr) == DEFERRED_CST_EXPR) {
		tree value = substitute_field_offsets(
			TREE_OPERAND(expr, 0),
			mode == initializer_mode::initial ?
				substitute_mode::initial :
				substitute_mode::runtime,
			body);

		return mode == initializer_mode::initial ? fold(value) : value;
	}

	if (TREE_CODE(expr) == DEFERRED_CST_COMPONENT_REF) {
		tree base = transform_initializer_expr(TREE_OPERAND(expr, 0),
						       mode, body);
		tree field = TREE_OPERAND(expr, 1);

		if (mode == initializer_mode::initial) {
			tree ref = build3_loc(loc, COMPONENT_REF,
					      TREE_TYPE(expr), base, field,
					      NULL_TREE);

			TREE_READONLY(ref) = TREE_READONLY(expr);
			TREE_THIS_VOLATILE(ref) = TREE_THIS_VOLATILE(expr);
			TREE_SIDE_EFFECTS(ref) = TREE_SIDE_EFFECTS(expr);
			return ref;
		}

		if (DECL_BIT_FIELD(field)) {
			pinpoint_fatal_loc(
				loc, "cannot take the address of a deferred "
				     "bit-field in a static initializer");
		}

		tree base_address = build_fold_addr_expr(base);
		tree offset = build_runtime_field_offset(loc, field,
							 size_type_node, body);

		tree address =
			fold_build_pointer_plus_loc(loc, base_address, offset);
		address = fold_convert_loc(
			loc, build_pointer_type(TREE_TYPE(expr)), address);

		tree ref = build_simple_mem_ref(address);
		TREE_TYPE(ref) = TREE_TYPE(expr);
		TREE_READONLY(ref) = TREE_READONLY(expr);
		TREE_THIS_VOLATILE(ref) = TREE_THIS_VOLATILE(expr);
		return ref;
	}

	if (TREE_CODE(expr) == CONSTRUCTOR) {
		pinpoint_fatal_loc(
			loc, "nested aggregate expression must be handled "
			     "as constructor elements");
	}

	if (!initializer_has_deferred(expr))
		return expr;

	tree copy = copy_node(expr);

	for (int i = 0; i < TREE_OPERAND_LENGTH(expr); ++i) {
		TREE_OPERAND(copy, i) = transform_initializer_expr(
			TREE_OPERAND(expr, i), mode, body);
	}

	return mode == initializer_mode::initial ? fold(copy) : copy;
}

static tree make_refresh_function(tree object, tree destination_type,
				  std::size_t original_offset,
				  tree original_value)
{
	location_t loc = DECL_SOURCE_LOCATION(object);

	ensure_generated_function_abi();

	std::string name =
		"__spslr_refresh_" + std::to_string(next_refresh_id++);

	/*
	 * int refresh(spslr_offset_getter get_offset);
	 */
	tree fn_type = build_function_type_list(
		integer_type_node, offset_getter_pointer_type, NULL_TREE);

	tree fn = build_fn_decl(name.c_str(), fn_type);

	set_local_function_assembler_name(fn, name);

	TREE_PUBLIC(fn) = 0;
	DECL_EXTERNAL(fn) = 0;
	DECL_ARTIFICIAL(fn) = 1;
	DECL_IGNORED_P(fn) = 1;
	TREE_USED(fn) = 1;
	DECL_PRESERVE_P(fn) = 1;
	DECL_UNINLINABLE(fn) = 1;
	DECL_CONTEXT(fn) = NULL_TREE;

	set_decl_section_name(fn, ".spslr.calc.text");

	tree getter_parameter = make_parameter(fn, loc, "get_offset",
					       offset_getter_pointer_type);

	DECL_ARGUMENTS(fn) = getter_parameter;

	tree result_decl =
		build_decl(loc, RESULT_DECL, NULL_TREE, integer_type_node);

	DECL_ARTIFICIAL(result_decl) = 1;
	DECL_IGNORED_P(result_decl) = 1;
	DECL_CONTEXT(result_decl) = fn;
	DECL_RESULT(fn) = result_decl;

	generated_body body;
	body.function = fn;
	body.result_decl = result_decl;
	body.getter_parameter = getter_parameter;
	body.statements = alloc_stmt_list();

	tree value = transform_initializer_expr(
		original_value, initializer_mode::runtime, &body);

	tree object_address = build_fold_addr_expr(object);

	tree byte_address = fold_build_pointer_plus_loc(
		loc, object_address, size_int(original_offset));

	tree writable_type = build_qualified_type(
		TYPE_MAIN_VARIANT(destination_type), TYPE_QUAL_VOLATILE);

	tree pointer_type = build_pointer_type(writable_type);

	tree typed_address = fold_convert_loc(loc, pointer_type, byte_address);

	tree destination = build_simple_mem_ref(typed_address);

	TREE_TYPE(destination) = writable_type;

	TREE_THIS_VOLATILE(destination) = 1;

	value = fold_convert_loc(loc, TYPE_MAIN_VARIANT(destination_type),
				 value);

	tree store = build2_loc(loc, MODIFY_EXPR, TREE_TYPE(destination),
				destination, value);

	append_to_statement_list(store, &body.statements);
	append_to_statement_list(make_status_return(loc, result_decl, 0),
				 &body.statements);

	tree block = make_node(BLOCK);
	TREE_USED(block) = 1;
	BLOCK_SUPERCONTEXT(block) = fn;
	DECL_INITIAL(fn) = block;

	DECL_SAVED_TREE(fn) = build3_loc(loc, BIND_EXPR, void_type_node,
					 body.locals, body.statements, block);

	pending_generated_functions.push_back(fn);
	return fn;
}

static std::size_t constant_size(tree type)
{
	tree size = TYPE_SIZE_UNIT(type);

	if (!size || TREE_CODE(size) != INTEGER_CST || !tree_fits_uhwi_p(size))
		pinpoint_fatal("rpin: destination has no constant byte size");

	return tree_to_uhwi(size);
}

static std::size_t constructor_element_offset(tree container_type, tree index)
{
	if (!container_type)
		pinpoint_fatal("rpin: constructor has no container type");

	if (TREE_CODE(container_type) == RECORD_TYPE) {
		if (!index || TREE_CODE(index) != FIELD_DECL)
			pinpoint_fatal(
				"rpin: unsupported record constructor index");

		if (DECL_BIT_FIELD(index))
			pinpoint_fatal("rpin: deferred bit-field initializer "
				       "cannot be refreshed with a byte store");

		return target::field_offset(index);
	}

	if (TREE_CODE(container_type) == UNION_TYPE ||
	    TREE_CODE(container_type) == QUAL_UNION_TYPE) {
		if (!index || TREE_CODE(index) != FIELD_DECL)
			pinpoint_fatal(
				"rpin: unsupported union constructor index");

		if (DECL_BIT_FIELD(index))
			pinpoint_fatal_loc(
				DECL_SOURCE_LOCATION(index),
				"rpin: deferred union bit-field initializer "
				"cannot be refreshed with a byte store");

		/*
		 * Every union member starts at the beginning of the union.
		 * The containing constructor's original_offset already locates
		 * the union itself.
		 */
		return 0;
	}

	if (TREE_CODE(container_type) == ARRAY_TYPE) {
		if (!index || TREE_CODE(index) != INTEGER_CST)
			pinpoint_fatal(
				"rpin: unsupported array constructor index");

		tree domain = TYPE_DOMAIN(container_type);
		tree lower = domain ? TYPE_MIN_VALUE(domain) : NULL_TREE;

		if (!lower || TREE_CODE(lower) != INTEGER_CST)
			pinpoint_fatal(
				"rpin: array has no constant lower bound");

		tree difference = fold_build2(MINUS_EXPR, sizetype,
					      fold_convert(sizetype, index),
					      fold_convert(sizetype, lower));

		if (TREE_CODE(difference) != INTEGER_CST ||
		    !tree_fits_uhwi_p(difference))
			pinpoint_fatal("rpin: array index is not constant");

		return tree_to_uhwi(difference) *
		       constant_size(TREE_TYPE(container_type));
	}

	pinpoint_fatal("rpin: unsupported constructor type");
}

static bool record_or_union_type_p(tree type)
{
	if (!type)
		return false;

	switch (TREE_CODE(type)) {
	case RECORD_TYPE:
	case UNION_TYPE:
	case QUAL_UNION_TYPE:
		return true;
	default:
		return false;
	}
}

/*
 * Remove deferred expressions from a static initializer.
 *
 * Aggregate constructors are recursively rebuilt while ORIGINAL_OFFSET tracks
 * each element's byte offset within OBJECT.  A scalar element containing a
 * deferred expression gets a refresh function/rpin for its storage range and
 * is replaced in the static initializer by its compile-time initial value.
 */
static tree process_initializer(tree object, tree value, tree value_type,
				std::size_t original_offset)
{
	if (!value)
		return value;

	if (TREE_CODE(value) == CONSTRUCTOR) {
		vec<constructor_elt, va_gc> *elements = NULL;
		unsigned HOST_WIDE_INT i;
		tree index, element;

		FOR_EACH_CONSTRUCTOR_ELT(CONSTRUCTOR_ELTS(value), i, index,
					 element)
		{
			if (index && TREE_CODE(index) == RANGE_EXPR &&
			    initializer_has_deferred(element))
				pinpoint_fatal_loc(
					DECL_SOURCE_LOCATION(object),
					"deferred constructor ranges "
					"are unsupported");

			tree element_type;

			if (record_or_union_type_p(value_type)) {
				if (!index || TREE_CODE(index) != FIELD_DECL)
					pinpoint_fatal_loc(
						DECL_SOURCE_LOCATION(object),
						"rpin: record or union constructor has "
						"a non-field index");

				element_type = TREE_TYPE(index);
			} else if (TREE_CODE(value_type) == ARRAY_TYPE) {
				element_type = TREE_TYPE(value_type);
			} else {
				pinpoint_fatal(
					"rpin: unsupported initializer constructor");
			}

			std::size_t offset = original_offset;

			if (initializer_has_deferred(element))
				offset += constructor_element_offset(value_type,
								     index);

			tree clean = process_initializer(object, element,
							 element_type, offset);

			CONSTRUCTOR_APPEND_ELT(elements, index, clean);
		}

		tree clean = build_constructor(value_type, elements);
		TREE_CONSTANT(clean) = TREE_CONSTANT(value);
		TREE_STATIC(clean) = TREE_STATIC(value);
		return clean;
	}

	if (!initializer_has_deferred(value))
		return value;

	if (TREE_CODE(value_type) == RECORD_TYPE ||
	    TREE_CODE(value_type) == ARRAY_TYPE ||
	    TREE_CODE(value_type) == UNION_TYPE ||
	    TREE_CODE(value_type) == QUAL_UNION_TYPE)
		pinpoint_fatal_loc(DECL_SOURCE_LOCATION(object),
				   "deferred aggregate initializer needs "
				   "individual constructor elements");

	std::size_t size = constant_size(value_type);
	tree refresh = make_refresh_function(object, value_type,
					     original_offset, value);

	rpin::add(refresh, object, original_offset, size);

	return transform_initializer_expr(value, initializer_mode::initial);
}

static void make_deferred_static_mutable(tree decl)
{
	gcc_assert(decl && TREE_CODE(decl) == VAR_DECL);

	/*
	 * Although this object may have been declared const in the source,
	 * the deferred-constant runtime can rewrite its contents.
	 *
	 * Do not let later optimization passes treat loads from it as
	 * invariant or replace them with DECL_INITIAL. Propagation of the
	 * initial value after deferred cst extraction would produce
	 * unpatched users.
	 */
	TREE_READONLY(decl) = 0;
}

static void process_static_variables()
{
	varpool_node *vnode;

	FOR_EACH_VARIABLE(vnode)
	{
		tree decl = vnode->decl;

		if (!decl || TREE_CODE(decl) != VAR_DECL ||
		    DECL_EXTERNAL(decl) || !TREE_STATIC(decl))
			continue;

		tree init = DECL_INITIAL(decl);

		if (init && initializer_has_deferred(init)) {
			make_deferred_static_mutable(decl);

			tree clean = process_initializer(decl, init,
							 TREE_TYPE(decl), 0);

			DECL_INITIAL(decl) = clean;

			if (initializer_has_deferred(clean))
				pinpoint_fatal_loc(
					DECL_SOURCE_LOCATION(decl),
					"deferred node remains in static initializer");
		}

		dpin::consider_static_var(decl);
	}
}

unsigned int deferred_pin_pass::execute(function *fn)
{
	(void)fn;

	reset_deferred_function_abi();

	process_static_variables();

	/*
	 * Phase one: lower deferred component lvalues. This phase may introduce
	 * DEFERRED_CST_EXPR nodes containing field-offset IFNs.
	 */
	cgraph_node *node;

	FOR_EACH_FUNCTION_WITH_GIMPLE_BODY(node)
	{
		function *body = DECL_STRUCT_FUNCTION(node->decl);

		if (!body)
			continue;

		push_cfun(body);
		walk_gimple_trees_in_function(body, lower_component_ref_tree);
		pop_cfun();
	}

	/*
	 * Phase two: consume complete DEFERRED_CST_EXPR boundaries. Only the
	 * helpers reached through such a wrapper may inspect a deferred
	 * field-offset IFN.
	 */
	FOR_EACH_FUNCTION_WITH_GIMPLE_BODY(node)
	{
		function *body = DECL_STRUCT_FUNCTION(node->decl);

		if (!body)
			continue;

		push_cfun(body);
		walk_gimple_trees_in_function(body, lower_deferred_expr_tree);
		pop_cfun();
	}

	/* Sanity check: is everything valid gimple? */
	FOR_EACH_FUNCTION_WITH_GIMPLE_BODY(node)
	{
		function *body = DECL_STRUCT_FUNCTION(node->decl);

		if (!body)
			continue;

		push_cfun(body);
		verify_gimple_in_cfg(body, true);
		pop_cfun();
	}

	materialize_pending_generated_functions();

	return 0;
}
