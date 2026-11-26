#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# What a function's checksum has to cover beyond its instruction bytes.
#
# checksum_update_insn() hashes the raw bytes, and then what any relocation on
# the instruction refers to: a string section contributes the byte offset
# within the string and its full contents, anything else the target symbol's
# name and the adjusted addend, with a reference to a static resolved back
# through its section symbol first.
#
# None of these show up in the bytes.  A rel32 operand is zero in the object
# and supplied by the relocation, so every change below leaves the encoded
# instruction byte-identical.  A checksum stopping at the bytes reports the
# function unchanged, klp diff omits it, and the patch silently does not
# contain the fix.
#
# test-checksum-position is the other half of this: it covers what must *not*
# change the checksum when a function merely moves.
#
# Covers the same ground as corpus/x86_64/checksum-reloc-sym,
# checksum-pc-relative-addend, checksum-string-reloc and
# checksum-sec-sym-resolve in Joe Lawrence's klp-build unit test corpus.

. "$(dirname "$0")/../lib.sh"

setup

# check <flag> <what it changes>
check()
{
	build_pair checksum_insn.c "-D$1"
	run_checksum

	# The premise for all of them: the operand is a relocation, not bytes.
	assert_checksum_differs target
}

check WHICH_CALL    # relocation target name
check STR_CONTENT   # contents of a string the code passes
check WHICH_SLOT    # addend, same target symbol
check WHICH_PRIV    # addend via a static's section symbol

# The converse: rebuilding identical source leaves it alone, so the above is
# not just "any rebuild moves the checksum".
build_pair checksum_insn.c
run_checksum
assert_checksum_matches target

# The wide character changes while its low byte stays zero.
build_pair checksum_insn.c -DWIDE_STRING -fno-pic
assert_checksum_differs wide_string
run_diff
for obj in patched out; do
	$OBJCOPY -O binary --only-section='*.str2.*' "$workdir/$obj.o" \
		"$workdir/$obj.bin" || fail "cannot extract wide string from $obj.o"
done
[ -s "$workdir/patched.bin" ] || fail "fixture produced no two-byte string section"
cmp -s "$workdir/patched.bin" "$workdir/out.bin" ||
	fail "wide string was copied incorrectly"

# The x86-64 RIP-relative load needs a string label with addend -4.
if $READELF -h "$workdir/patched.o" | grep -q 'Machine:.*X86-64'; then
	section_relocs .text.wide_string | grep -Eq 'R_X86_64_PC32.* \.L[^ ]* - 4$' ||
		fail "wide_string() lost its PC-relative string reference"
fi

# Place MESSAGE after "[range " to catch hashing the next literal at the loop bound.
string_flags=(-fno-pic -fno-data-sections)
build_pair checksum_insn.c -DSTRING_END -DSTR_CONTENT "${string_flags[@]}"
assert_checksum_matches range_string

# Move the bound from the terminating NUL to one past it.
build_pair checksum_insn.c -DSTRING_END -DMOVE_END "${string_flags[@]}"
assert_checksum_differs range_string
run_diff
section_relocs .text.range_string | awk '
	$5 ~ /^\.L/ && $6 == "+" { base[$7] = $4 " " $5 }
	END { exit !(0 in base && 8 in base && base[0] == base[8]) }' ||
	fail "range_string() lost the common base of its two references"

pass "instruction checksums cover reloc targets, addends and string contents"
