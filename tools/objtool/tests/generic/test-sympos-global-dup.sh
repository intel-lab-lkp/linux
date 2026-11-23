#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# A defined STB_GLOBAL symbol in one translation unit can share its name with a
# static (STB_LOCAL) symbol in another translation unit (for example,
# cgroup_storage_lookup in kernel/bpf/local_storage.c vs
# kernel/bpf/bpf_cgrp_storage.c).
#
# At runtime, kallsyms_on_each_match_symbol() and
# module_kallsyms_on_each_symbol() count both local and global symbols of that
# name, so emitting sympos 0 for the global reference fails module load with
# "unresolvable ambiguity for symbol". Both the module path (symtab order) and
# the vmlinux path (.klp.symid address order) must disambiguate the global
# symbol with its 1-based position while still emitting 0 when the global name
# is unique.

. "$(dirname "$0")/../lib.sh"

# 1. Unique non-exported global: sympos must remain 0.
setup
build_one sympos_vmlinux.c def_g.o     -DFUNC_NAME=def_g -DGLOBAL_DUP
build_one sympos_vmlinux.c use_orig.o  -DFUNC_NAME=caller -DEXTERN_DUP -DNO_MODINFO
build_one sympos_vmlinux.c use_patch.o -DFUNC_NAME=caller -DEXTERN_DUP -DNO_MODINFO \
	-DPATCHED

partial_link "$workdir/orig.o"    "$workdir/def_g.o" "$workdir/use_orig.o" ||
	probe_skip "partial link unavailable"
partial_link "$workdir/patched.o" "$workdir/def_g.o" "$workdir/use_patch.o" ||
	probe_skip "partial link unavailable"

run_diff
assert_klp_sympos dup_counter 0
cleanup

# 2. Module path: STB_LOCAL in first TU + non-exported STB_GLOBAL in second TU.
#    In ELF .symtab, STB_LOCAL symbols precede STB_GLOBAL symbols, so the local
#    is position 1 and the global is position 2.
setup
for p in "" "-DPATCHED"; do
	# shellcheck disable=SC2086
	build_one sympos_vmlinux.c "loc$p.o" -DFUNC_NAME=use_local $p
	# shellcheck disable=SC2086
	build_one sympos_vmlinux.c "glob$p.o" -DFUNC_NAME=use_global \
		-DGLOBAL_DUP -DNO_MODINFO $p
done

partial_link "$workdir/orig.o"    "$workdir/loc.o"         "$workdir/glob.o" ||
	probe_skip "partial link unavailable"
partial_link "$workdir/patched.o" "$workdir/loc-DPATCHED.o" "$workdir/glob-DPATCHED.o" ||
	probe_skip "partial link unavailable"

[ "$(count_input_symbols orig.o dup_counter)" = 2 ] ||
	fail "fixture did not produce two dup_counter symbols"

run_diff
assert_klp_sympos dup_counter 1
assert_klp_sympos dup_counter 2
out_symbols | grep -qE '\.klp\.sym\.[^.]+\.dup_counter,0([[:space:]]|$)' &&
	fail "sympos 0 emitted for global symbol colliding with local symbol"
cleanup

# 3. vmlinux path (.klp.symid): with -fdata-sections the STB_GLOBAL lands in
#    .data.dup_counter (lower address) while the STB_LOCAL lands in .data.zzz
#    (higher address), opposite to ELF .symtab order where locals come first.
#    Patching only the global caller must emit sympos 1 (address order).
setup
build_one sympos_vmlinux.c loc.o -DFUNC_NAME=use_local -DVARSEC='".data.zzz"'
build_one sympos_vmlinux.c glob_orig.o -DFUNC_NAME=use_global -DGLOBAL_DUP \
	-DNO_MODINFO
build_one sympos_vmlinux.c glob_patch.o -DFUNC_NAME=use_global -DGLOBAL_DUP \
	-DNO_MODINFO -DPATCHED

make_vmlinux_pair "$workdir/loc.o" "$workdir/glob_orig.o" \
	       -- "$workdir/loc.o" "$workdir/glob_patch.o"

[ "$(count_input_symbols vmlinux.o dup_counter)" = 2 ] ||
	fail "vmlinux fixture did not produce two dup_counter symbols"

# Premise: in ELF .symtab the local comes first (higher address .data.zzz),
# while in address order the global comes first (.data.aaa).
first_addr="$(in_symbols vmlinux | awk '$8 == "dup_counter" { print $2; exit }')"
low_addr="$(in_symbols vmlinux | awk '$8 == "dup_counter" { print $2 }' | sort | head -1)"
[ "$first_addr" != "$low_addr" ] ||
	probe_skip "linker did not place global before local in address order"

run_diff
assert_klp_sympos dup_counter 1
out_symbols | grep -qE '\.klp\.sym\.[^.]+\.dup_counter,(0|2)([[:space:]]|$)' &&
	fail "wrong sympos emitted for vmlinux global colliding with higher-addr local"

# 4. Same vmlinux collision when the global uses EXPORT_SYMBOL_FOR_MODULES(),
#    which takes the export branch in clone_reloc_klp().
add_exports_ns vmlinux "module:other" dup_counter
run_diff
assert_klp_sympos dup_counter 1
out_symbols | grep -qE '\.klp\.sym\.[^.]+\.dup_counter,(0|2)([[:space:]]|$)' &&
	fail "wrong sympos emitted for module-restricted export colliding with local"

pass "global symbol colliding with static local gets disambiguated sympos"
