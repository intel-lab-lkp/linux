#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Livepatch looks up symbols in kallsyms (and module_kallsyms) by name alone,
# regardless of ELF binding or type.  When an STB_GLOBAL or STB_WEAK symbol
# shares a name with an STB_LOCAL symbol in another translation unit (for
# example, trace_export.c's global event_function object colliding with
# kernel/events/core.c's static event_function() function), emitting sympos 0
# causes klp_find_object_symbol() to fail at patch load time with
# "unresolvable ambiguity".
#
# Nothing fails at build time when sympos is 0, so cover:
#   1. Linked vmlinux (default visibility, section reordering makes address
#      order disagree with symbol table order, both non-local and local halves).
#   2. Linked vmlinux with -fvisibility=hidden (standing in for
#      CONFIG_LTO_CLANG_THIN and arm64 -shared -Bsymbolic, where the linker
#      demotes hidden globals/weaks to STB_LOCAL in vmlinux so .klp.symid is
#      required for colliding non-locals and unique globals must not fail).
#   3. Module path (symbol table order, both non-local and local halves,
#      SHN_UNDEF and .init.* symbols not counted as duplicates, and
#      cross-module exports).

. "$(dirname "$0")/../lib.sh"

# Read the 64-bit little-endian sympos field of a klp_func_ext entry in
# .init.klp_funcs, located via the relocation for its new_func pointer (at
# offset 8, immediately preceding the 8-byte sympos field at offset 16).
klp_func_sympos()
{
	local sym="$1" off

	off="$(section_relocs .init.klp_funcs |
	       awk -v s="$sym" '$5 == s { print $1; exit }')"
	[ -n "$off" ] || return 1

	$OBJCOPY -O binary --only-section=.init.klp_funcs \
		"$workdir/out.o" "$workdir/klp_funcs.bin" 2>/dev/null || return 1

	dd if="$workdir/klp_funcs.bin" bs=1 skip=$((16#$off + 8)) count=8 \
		status=none | od -An -tu8 | tr -d ' \n'
}

# Match the name against $NF rather than $8: readelf may print an extra
# visibility annotation token (e.g. "[VARIANT_PCS]" on arm64) before the name.
has_in_sym() # $1 object, $2 bind, $3 type, $4 name
{
	in_symbols "$1" |
		awk -v b="$2" -v t="$3" -v n="$4" \
			'$5 == b && $4 == t && $NF == n' | grep -q .
}

vmlinux_sym_addr() # $1 bind, $2 name
{
	in_symbols vmlinux |
		awk -v b="$1" -v n="$2" '$5 == b && $NF == n { print $2; exit }'
}

# Assert that in vmlinux, <lo_bind>'s copy of <sym> was placed at a strictly
# lower address than <hi_bind>'s copy.
require_addr_lt() # $1 lo_bind, $2 hi_bind, $3 sym
{
	local lo hi

	lo="$(vmlinux_sym_addr "$1" "$3")"
	hi="$(vmlinux_sym_addr "$2" "$3")"
	[ -n "$lo" ] && [ -n "$hi" ] || fail "missing $3 in vmlinux"
	[ "$lo" \< "$hi" ] ||
		probe_skip "linker did not place $1 $3 below $2 $3"
}

# Link vmlinux with -shared -Bsymbolic -z notext (matching arm64's
# LDFLAGS_vmlinux and forcing both ld.bfd and ld.lld to demote STV_HIDDEN
# globals/weaks to STB_LOCAL).
link_hidden_vmlinux()
{
	local out="$1" lds="$workdir/sort.lds"; shift

	echo 'SECTIONS { .data : { *(SORT_BY_NAME(.data.*)) } }' > "$lds"

	$LD -shared -Bsymbolic -z notext -T "$lds" -o "$out" "$@" 2>/dev/null ||
		$CC -shared -nostdlib -Wl,-Bsymbolic -Wl,-z,notext \
			-Wl,-T,"$lds" -o "$out" "$@" 2>/dev/null ||
		$CC -shared -nostdlib -fuse-ld=lld -Wl,-Bsymbolic \
			-Wl,-z,notext -Wl,-T,"$lds" -o "$out" "$@" 2>/dev/null
}

# --- Segment 1: linked vmlinux (default visibility, address order) ---

setup
# EXPORT_SYMBOL_FOR_MODULES ("module:...") is load-bearing: a plain vmlinux
# EXPORT_SYMBOL uses a normal relocation and never enters clone_reloc_klp().
add_exports_ns vmlinux module:kvm dup_export

build_one sympos_global_local.c local.o \
	-DTU_LOCAL -DMODNAME='"vmlinux"'
build_one sympos_global_local.c orig_global.o
build_one sympos_global_local.c patched_global.o -DPATCHED

# Pass orig_global.o before local.o so global .text.dup_target links at a lower
# address (sympos 1) than local .text.dup_target (sympos 2), disagreeing with
# ELF symbol table order where STB_LOCAL always precedes STB_GLOBAL.
make_vmlinux_pair "$workdir/orig_global.o" "$workdir/local.o" \
	       -- "$workdir/patched_global.o" "$workdir/local.o"

# Premises: both bindings exist in vmlinux.o and link_vmlinux() reordered them
# so address order disagrees with symbol table order (LOCAL < GLOBAL/WEAK).
has_in_sym vmlinux.o LOCAL  OBJECT dup_global || fail "no LOCAL dup_global in vmlinux.o"
has_in_sym vmlinux.o GLOBAL OBJECT dup_global || fail "no GLOBAL dup_global in vmlinux.o"
has_in_sym vmlinux.o LOCAL  OBJECT dup_second || fail "no LOCAL dup_second in vmlinux.o"
has_in_sym vmlinux.o GLOBAL OBJECT dup_second || fail "no GLOBAL dup_second in vmlinux.o"
has_in_sym vmlinux.o LOCAL  OBJECT dup_weak   || fail "no LOCAL dup_weak in vmlinux.o"
has_in_sym vmlinux.o WEAK   OBJECT dup_weak   || fail "no WEAK dup_weak in vmlinux.o"
has_in_sym vmlinux.o LOCAL  OBJECT dup_export || fail "no LOCAL dup_export in vmlinux.o"
has_in_sym vmlinux.o GLOBAL OBJECT dup_export || fail "no GLOBAL dup_export in vmlinux.o"
has_in_sym vmlinux.o LOCAL  FUNC   event_fn   || fail "no LOCAL FUNC event_fn in vmlinux.o"
has_in_sym vmlinux.o GLOBAL OBJECT event_fn   || fail "no GLOBAL OBJECT event_fn in vmlinux.o"
has_in_sym vmlinux.o LOCAL  FUNC   dup_target || fail "no LOCAL FUNC dup_target in vmlinux.o"
has_in_sym vmlinux.o GLOBAL FUNC   dup_target || fail "no GLOBAL FUNC dup_target in vmlinux.o"

require_addr_lt GLOBAL LOCAL  dup_global
require_addr_lt LOCAL  GLOBAL dup_second
require_addr_lt WEAK   LOCAL  dup_weak
require_addr_lt GLOBAL LOCAL  dup_export
require_addr_lt GLOBAL LOCAL  dup_target

ev_g="$(vmlinux_sym_addr GLOBAL event_fn)"
ev_l="$(vmlinux_sym_addr LOCAL  event_fn)"
[ -n "$ev_g" ] && [ -n "$ev_l" ] || fail "missing event_fn in vmlinux"
[ "$ev_g" != "$ev_l" ] || fail "event_fn GLOBAL and LOCAL share an address"
if [ "$ev_g" \< "$ev_l" ]; then
	expect_event_fn=1
else
	expect_event_fn=2
fi

run_diff

# Address order gives 1 for dup_global/dup_weak/dup_export/dup_target (symtab
# order would give 2) and 2 for dup_second.  Unique global stays 0.
assert_klp_sympos dup_global 1
assert_klp_sympos dup_second 2
assert_klp_sympos dup_weak 1
assert_klp_sympos dup_export 1
assert_klp_sympos event_fn "$expect_event_fn"
assert_klp_sympos unique_global 0

# Assert the opposite positions were not emitted either.
for pair in "dup_global,2" "dup_second,1" "dup_weak,2" "dup_export,2"; do
	out_symbols | grep -qE "\.klp\.sym\.[^.]+\.$pair([[:space:]]|\$)" &&
		fail "vmlinux: wrong sympos emitted ($pair)"
done

for s in dup_global dup_second dup_weak dup_export event_fn; do
	out_symbols | grep -qE "\.klp\.sym\.[^.]+\.$s,0([[:space:]]|\$)" &&
		fail "vmlinux: sympos 0 emitted for duplicated non-local '$s'"
done

got_sympos="$(klp_func_sympos dup_target)" ||
	fail "vmlinux: could not read sympos for dup_target in .init.klp_funcs"
[ "$got_sympos" = 1 ] ||
	fail "vmlinux: expected dup_target klp_func sympos 1, got $got_sympos"

# Also check the local half of the same vmlinux collision: local_tu_entry()
# references the STB_LOCAL copies, which must get the complementary positions
# via .klp.symid (2 for dup_global/dup_weak/dup_export, 1 for dup_second).
build_one sympos_global_local.c patched_local.o \
	-DTU_LOCAL -DPATCH_LOCAL_TU -DMODNAME='"vmlinux"' -DPATCHED
make_vmlinux_pair "$workdir/orig_global.o" "$workdir/local.o" \
	       -- "$workdir/orig_global.o" "$workdir/patched_local.o"
run_diff

assert_klp_sympos dup_global 2
assert_klp_sympos dup_second 1
assert_klp_sympos dup_weak 2
assert_klp_sympos dup_export 2

for pair in "dup_global,1" "dup_second,2" "dup_weak,1" "dup_export,1"; do
	out_symbols | grep -qE "\.klp\.sym\.[^.]+\.$pair([[:space:]]|\$)" &&
		fail "vmlinux (local side): wrong sympos emitted ($pair)"
done

# --- Segment 2: linked vmlinux with -fvisibility=hidden ---
#
# Stands in for CONFIG_LTO_CLANG_THIN (Makefile sets -fvisibility=hidden) and
# arm64's -shared -Bsymbolic vmlinux link, where the linker demotes STV_HIDDEN
# STB_GLOBAL/STB_WEAK symbols to STB_LOCAL in vmlinux.  .klp.symid must
# disambiguate colliding non-locals even after localization, and unique
# localized globals must stay at sympos 0 without a binding-mismatch error.

cleanup
setup
add_exports_ns vmlinux module:kvm dup_export

build_one sympos_global_local.c local.o \
	-DTU_LOCAL -DMODNAME='"vmlinux"' -fvisibility=hidden
build_one sympos_global_local.c orig_global.o -fvisibility=hidden
build_one sympos_global_local.c patched_global.o -fvisibility=hidden -DPATCHED

partial_link "$workdir/vmlinux.o" \
	"$workdir/orig_global.o" "$workdir/local.o" ||
	probe_skip "partial link unavailable"
partial_link "$workdir/patched.o" \
	"$workdir/patched_global.o" "$workdir/local.o" ||
	probe_skip "partial link unavailable"

"$OBJTOOL" --klp-symids --link "$workdir/vmlinux.o" ||
	fail "hidden vmlinux: objtool --klp-symids failed"

link_hidden_vmlinux "$workdir/vmlinux" "$workdir/vmlinux.o" ||
	probe_skip "cannot link -shared -Bsymbolic vmlinux here"

orig_obj=vmlinux.o
patched_obj=patched.o

# Premise: every STV_HIDDEN non-local was actually demoted to STB_LOCAL in
# vmlinux, and two LOCAL copies of each colliding name exist.
for s in dup_global dup_second dup_weak dup_export unique_global; do
	in_symbols vmlinux |
		awk -v n="$s" '$5 != "LOCAL" && $NF == n' | grep -q . &&
		probe_skip "linker did not localize hidden symbol '$s' in vmlinux"
done
[ "$(count_input_symbols vmlinux dup_global)" = 2 ] ||
	fail "hidden vmlinux: expected 2 dup_global symbols in vmlinux"

run_diff

assert_klp_sympos dup_global 1
assert_klp_sympos dup_second 2
assert_klp_sympos dup_weak 1
assert_klp_sympos dup_export 1
assert_klp_sympos unique_global 0

for pair in "dup_global,0" "dup_global,2" "dup_second,0" "dup_second,1" \
	    "dup_weak,0" "dup_weak,2" "dup_export,0" "dup_export,2"; do
	out_symbols | grep -qE "\.klp\.sym\.[^.]+\.$pair([[:space:]]|\$)" &&
		fail "hidden vmlinux: wrong sympos emitted ($pair)"
done

got_sympos="$(klp_func_sympos dup_target)" ||
	fail "hidden vmlinux: could not read sympos for dup_target in .init.klp_funcs"
[ "$got_sympos" = 1 ] ||
	fail "hidden vmlinux: expected dup_target klp_func sympos 1, got $got_sympos"

# --- Segment 3: module (symbol table order: LOCAL precedes GLOBAL/WEAK) ---

cleanup
setup
add_exports klp_testmod dup_export
add_exports other_mod ext_export

# make_vmlinux_pair() / Segment 2 left orig_obj=vmlinux.o; reset for module diff.
orig_obj=orig.o
patched_obj=patched.o

build_one sympos_global_local.c orig_local.o \
	-DTU_LOCAL -DTEST_MODULE_EXTRA -DMODNAME='"klp_testmod"'
build_one sympos_global_local.c orig_global.o -DTEST_MODULE_EXTRA
build_one sympos_global_local.c patched_global.o -DTEST_MODULE_EXTRA -DPATCHED

partial_link "$workdir/orig.o" "$workdir/orig_local.o" "$workdir/orig_global.o" ||
	probe_skip "partial link unavailable"
partial_link "$workdir/patched.o" "$workdir/orig_local.o" "$workdir/patched_global.o" ||
	probe_skip "partial link unavailable"

has_in_sym orig.o LOCAL  OBJECT dup_global     || fail "module: no LOCAL dup_global"
has_in_sym orig.o GLOBAL OBJECT dup_global     || fail "module: no GLOBAL dup_global"
has_in_sym orig.o LOCAL  OBJECT dup_second     || fail "module: no LOCAL dup_second"
has_in_sym orig.o GLOBAL OBJECT dup_second     || fail "module: no GLOBAL dup_second"
has_in_sym orig.o LOCAL  OBJECT dup_weak       || fail "module: no LOCAL dup_weak"
has_in_sym orig.o WEAK   OBJECT dup_weak       || fail "module: no WEAK dup_weak"
has_in_sym orig.o LOCAL  OBJECT dup_export     || fail "module: no LOCAL dup_export"
has_in_sym orig.o GLOBAL OBJECT dup_export     || fail "module: no GLOBAL dup_export"
has_in_sym orig.o LOCAL  FUNC   event_fn       || fail "module: no LOCAL FUNC event_fn"
has_in_sym orig.o GLOBAL OBJECT event_fn       || fail "module: no GLOBAL OBJECT event_fn"
has_in_sym orig.o LOCAL  FUNC   dup_target     || fail "module: no LOCAL FUNC dup_target"
has_in_sym orig.o GLOBAL FUNC   dup_target     || fail "module: no GLOBAL FUNC dup_target"
has_in_sym orig.o LOCAL  OBJECT ext_export     || fail "module: no LOCAL ext_export"
in_symbols orig.o | awk '$7 == "UND" && $NF == "ext_export"' | grep -q . ||
	fail "module: no SHN_UNDEF ext_export"
has_in_sym orig.o LOCAL  OBJECT local_vs_undef || fail "module: no LOCAL local_vs_undef"
in_symbols orig.o | awk '$7 == "UND" && $NF == "local_vs_undef"' | grep -q . ||
	fail "module: no SHN_UNDEF local_vs_undef"
has_in_sym orig.o LOCAL  OBJECT global_vs_init || fail "module: no LOCAL .init.data global_vs_init"
has_in_sym orig.o GLOBAL OBJECT global_vs_init || fail "module: no GLOBAL global_vs_init"
has_input_section orig.o .init.data || fail "module: no .init.data section"

run_diff

# ELF places all STB_LOCAL symbols before STB_GLOBAL/STB_WEAK, so every
# colliding non-local is at sympos 2 in the module symtab.  Cross-module
# ext_export belongs to other_mod (not klp_testmod), so it must stay at 0.
# global_vs_init only collides with an .init.data local dropped from
# core_kallsyms, so it must also stay at 0.
assert_klp_sympos dup_global 2
assert_klp_sympos dup_second 2
assert_klp_sympos dup_weak 2
assert_klp_sympos dup_export 2
assert_klp_sympos event_fn 2
assert_klp_sympos unique_global 0
assert_klp_sympos global_vs_init 0
assert_klp_sym ext_export other_mod
assert_klp_sympos ext_export 0
assert_no_klp_sym ext_export klp_testmod

for s in dup_global dup_second dup_weak dup_export event_fn; do
	out_symbols | grep -qE "\.klp\.sym\.[^.]+\.$s,[01]([[:space:]]|\$)" &&
		fail "module: wrong sympos (0 or 1) emitted for duplicated non-local '$s'"
done

got_sympos="$(klp_func_sympos dup_target)" ||
	fail "module: could not read sympos for dup_target in .init.klp_funcs"
[ "$got_sympos" = 2 ] ||
	fail "module: expected dup_target klp_func sympos 2, got $got_sympos"

# Also check the local half in the module: STB_LOCAL copies precede STB_GLOBAL
# and must get sympos 1, while local_vs_undef and local ext_export (whose only
# same-named peers in orig.o are SHN_UNDEF) must stay unique at sympos 0.
build_one sympos_global_local.c patched_local.o \
	-DTU_LOCAL -DPATCH_LOCAL_TU -DTEST_MODULE_EXTRA \
	-DMODNAME='"klp_testmod"' -DPATCHED
partial_link "$workdir/orig.o" "$workdir/orig_local.o" "$workdir/orig_global.o" ||
	probe_skip "partial link unavailable"
partial_link "$workdir/patched.o" "$workdir/patched_local.o" "$workdir/orig_global.o" ||
	probe_skip "partial link unavailable"

run_diff

assert_klp_sympos dup_global 1
assert_klp_sympos dup_second 1
assert_klp_sympos dup_weak 1
assert_klp_sympos dup_export 1
assert_klp_sympos local_vs_undef 0
assert_klp_sym ext_export klp_testmod
assert_klp_sympos ext_export 0

for s in dup_global dup_second dup_weak dup_export; do
	out_symbols | grep -qE "\.klp\.sym\.[^.]+\.$s,[02]([[:space:]]|\$)" &&
		fail "module (local side): wrong sympos (0 or 2) emitted for '$s'"
done

pass "sympos computed for global and weak symbols colliding with locals in vmlinux and modules"
