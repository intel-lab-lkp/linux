#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# A constant in a .rodata.cst* pool travels with the function that loads it.
#
# The compiler reaches the constant through a local label that has no size.
# klp diff clones that label with its data, but __clone_symbol() used to copy
# data only for a symbol with a size, so for such a label it copied nothing
# and placed the label at the current end of the output section.  The patched
# function then loads whatever lands there when the module is linked: the
# module builds, loads and patches without a warning, and computes with the
# wrong constant.
#
# The label's name depends on the compiler (.LC0 for gcc, .LCPI0_0 for
# clang), so the test finds it by section, type and size, and checks the bytes
# rather than the name.  The section is .rodata.cst8 under both compilers.

. "$(dirname "$0")/../lib.sh"

POOL=.rodata.cst8

# pool_labels <object>
#
# The values of the sizeless, untyped symbols defined in $POOL: the labels the
# compiler uses for pool entries.  Section symbols are type SECTION, so they
# are not included.
pool_labels()
{
	local idx

	idx="$($READELF -S -W "$1" 2>/dev/null |
	       sed -n "s/^ *\[ *\([0-9]*\)\] $(re_quote "$POOL") .*/\1/p" | head -1)"
	[ -n "$idx" ] || return 0

	$READELF -s -W "$1" 2>/dev/null |
		awk -v i="$idx" '$4 == "NOTYPE" && $3 == "0" && $7 == i { print $2 }'
}

# pool_bytes <object>
#
# The contents of $POOL as one hex string, two digits per byte.
pool_bytes()
{
	$OBJCOPY -O binary --only-section="$POOL" "$1" "$workdir/pool.bin" 2>/dev/null &&
		od -An -v -tx1 "$workdir/pool.bin" | tr -d ' \n'
}

setup
build_pair constant_pool.c

# The premise: the patched function loads a constant from the pool through a
# sizeless label.  Without it the rest passes whether or not the bug is there.
assert_input_section "$POOL"
labels="$(pool_labels "$workdir/$patched_obj")"
[ -n "$labels" ] || fail "no sizeless label in $POOL of $patched_obj"

# The eight bytes the patched function expects: the entry at its label.
label="$(echo "$labels" | head -1)"
in_pool="$(pool_bytes "$workdir/$patched_obj")" || fail "cannot read $POOL of $patched_obj"
off=$((16#$label))
want="${in_pool:$((off * 2)):16}"
[ "${#want}" = 16 ] || fail "label at $label lies outside $POOL of $patched_obj"

run_diff

assert_patched     changed
assert_not_patched untouched

# The result: the output pool holds that entry, and every label in it points
# at an entry inside the section rather than at its end.
assert_section "$POOL"
out_pool="$(pool_bytes "$workdir/out.o")" || fail "cannot read $POOL of out.o"

case "$out_pool" in
*"$want"*) ;;
*)	fail "the constant ($want) was not copied into $POOL of out.o" \
	     "(contents: ${out_pool:-empty})" ;;
esac

out_labels="$(pool_labels "$workdir/out.o")"
for l in $out_labels; do
	o=$((16#$l))
	got="${out_pool:$((o * 2)):16}"
	[ "${#got}" = 16 ] ||
		fail "label at $l points past the end of $POOL in out.o" \
		     "($(( ${#out_pool} / 2 )) bytes)"
	[ "$got" = "$want" ] ||
		fail "label at $l in out.o names $got, expected $want"
done

pass "constant pool entry copied with its sizeless label"
