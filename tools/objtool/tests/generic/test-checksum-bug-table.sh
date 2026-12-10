#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# __bug_table entry metadata counts towards the owning function's checksum.
# Guards "objtool/klp: Checksum __bug_table entries".
#
# A patch that changes WARN_ON_ONCE() to WARN_ON() or updates a bug_entry
# format string leaves the function's .text instructions byte-identical and
# modifies only __bug_table.  Without hashing __bug_table entries into their
# owning instruction's function checksum, klp diff treats the function as
# unchanged and silently drops it from the livepatch module.
#
# Conversely, shifting a function's .text offset, its __bug_table entry offset,
# or its .rodata.str string offset due to edits in another function must not
# change an untouched function's checksum, or unchanged functions are dragged
# into the patch unnecessarily.

. "$(dirname "$0")/../lib.sh"

assert_sec_bytes_equal()
{
	local sec="$1"

	assert_input_section "$sec"
	$OBJCOPY -O binary --only-section="$sec" \
		"$workdir/$orig_obj" "$workdir/orig.bin" ||
		fail "objcopy failed on $orig_obj ($sec)"
	$OBJCOPY -O binary --only-section="$sec" \
		"$workdir/$patched_obj" "$workdir/patched.bin" ||
		fail "objcopy failed on $patched_obj ($sec)"
	cmp -s "$workdir/orig.bin" "$workdir/patched.bin" ||
		fail "premise failed: '$sec' bytes changed unexpectedly"
}

# 1) Flags-only change with ANNOTATE_DATA_SPECIAL (WARN_ON_ONCE -> WARN_ON).
setup
build_pair checksum_bug_table.c -DBUG_FLAGS
assert_input_section __bug_table
assert_input_section .discard.annotate_data
assert_sec_bytes_equal .text.target
run_diff

assert_checksum_differs target
assert_checksum_matches other
assert_patched target
assert_not_patched other
assert_section __bug_table
assert_reloc_sym __bug_table target
assert_no_reloc_sym __bug_table other
cleanup

# 2) Format-string-only change (HAVE_ARCH_BUG_FORMAT / BUGVERBOSE_DETAILED).
# Both .text.target and raw __bug_table bytes stay identical; the string also
# changes length so other()'s .rodata.str1.1 offset shifts without changing
# other()'s checksum.
setup
build_pair checksum_bug_table.c -DBUG_FORMAT
assert_input_section __bug_table
assert_input_section .discard.annotate_data
assert_input_section .rodata.str1.1
assert_sec_bytes_equal .text.target
assert_sec_bytes_equal __bug_table
run_diff

assert_checksum_differs target
assert_checksum_matches other
assert_patched target
assert_not_patched other
assert_section __bug_table
assert_reloc_sym __bug_table target
assert_no_reloc_sym __bug_table other
cleanup

# 3) Non-verbose layout (!CONFIG_DEBUG_BUGVERBOSE: bug_addr + flags + pad).
setup
build_pair checksum_bug_table.c -DBUG_NONVERBOSE -DBUG_FLAGS
assert_input_section __bug_table
assert_input_section .discard.annotate_data
assert_sec_bytes_equal .text.target
run_diff

assert_checksum_differs target
assert_checksum_matches other
assert_patched target
assert_not_patched other
assert_section __bug_table
assert_reloc_sym __bug_table target
assert_no_reloc_sym __bug_table other
cleanup

# 4) sh_entsize-framed __bug_table without ANNOTATE_DATA_SPECIAL.
setup
build_pair checksum_bug_table.c -DBUG_ENTSIZE -DBUG_FLAGS
assert_input_section __bug_table
has_input_section orig.o .discard.annotate_data &&
	fail "premise failed: .discard.annotate_data present under -DBUG_ENTSIZE"
has_input_section patched.o .discard.annotate_data &&
	fail "premise failed: .discard.annotate_data present under -DBUG_ENTSIZE"
in_sections orig.o | awk '$2 == "__bug_table" || $3 == "__bug_table" {
	for (i = 1; i <= NF; i++) if ($i == "__bug_table") { print $(i+5); exit }
}' | grep -qxE '0*c' ||
	fail "premise failed: __bug_table sh_entsize is not 12 under -DBUG_ENTSIZE"
assert_sec_bytes_equal .text.target
run_diff

assert_checksum_differs target
assert_checksum_matches other
assert_patched target
assert_not_patched other
assert_section __bug_table
assert_reloc_sym __bug_table target
assert_no_reloc_sym __bug_table other
cleanup

# 5) 64-bit absolute pointer layout (!CONFIG_GENERIC_BUG_RELATIVE_POINTERS).
setup
build_pair checksum_bug_table.c -DBUG_ABS64 -DBUG_FLAGS
assert_input_section __bug_table
assert_input_section .discard.annotate_data
assert_sec_bytes_equal .text.target
run_diff

assert_checksum_differs target
assert_checksum_matches other
assert_patched target
assert_not_patched other
assert_section __bug_table
assert_reloc_sym __bug_table target
assert_no_reloc_sym __bug_table other
cleanup

# 6) Out-of-order ANNOTATE_DATA_SPECIAL entries with a leading sparse
# un-relocated .discard.annotate_data record (r_offset != reloc_idx * 8).
setup
build_pair checksum_bug_table.c -DBUG_UNSORTED -DBUG_FLAGS
assert_input_section __bug_table
assert_input_section .discard.annotate_data
ann_size_hex="$(in_sections orig.o | awk '{
	for (i = 1; i <= NF; i++) if ($i == ".discard.annotate_data") { print $(i+4); exit }
}')"
ann_relocs="$(in_relocs orig.o |
	awk '/rela\.discard\.annotate_data/,/^$/' |
	grep -cE '^[0-9a-f]{8,}')"
[ -n "$ann_size_hex" ] && [ "$((16#$ann_size_hex / 8))" -gt "$ann_relocs" ] ||
	fail "premise failed: annotate_data not sparse (0x$ann_size_hex vs $ann_relocs)"
assert_sec_bytes_equal .text.target
run_checksum

assert_checksum_differs target
assert_checksum_matches other
cleanup

# 7) Position independence: shifting .text, __bug_table, and .rodata.str
# offsets in spacer() must not perturb untouched functions' checksums.
# -fno-function-sections puts spacer(), target(), and other() in one .text
# section so growing spacer() shifts target() and other()'s .text offsets.
setup
build_pair checksum_bug_table.c -DBUG_SHIFT -fno-function-sections
assert_input_section __bug_table

sym_range()
{
	in_symbols "$1" | awk -v n="$2" '$NF == n { print $2, $3; exit }'
}

# Return "<bug_entry_r_offset> <fmt_str_offset>" for the __bug_table entry
# whose bug_addr relocation falls inside symbol $2's [start, start+size) range.
bug_entry_loc()
{
	local obj="$1" sym="$2" start size
	read -r start size <<EOF
$(sym_range "$obj" "$sym")
EOF
	[ -n "$start" ] && [ -n "$size" ] || return 1

	in_relocs "$obj" | awk -v s="$((16#$start))" -v sz="$((size))" -v sym="$sym" '
		function hex(x,    i, c, v) {
			sub(/^0[xX]/, "", x)
			v = 0
			for (i = 1; i <= length(x); i++) {
				c = index("0123456789abcdef", tolower(substr(x, i, 1))) - 1
				if (c < 0)
					return v
				v = v * 16 + c
			}
			return v
		}
		/rela__bug_table/,/^$/ {
			if ($1 !~ /^[0-9a-f]{8,}$/)
				next
			roff = hex($1)
			add = ($(NF-1) == "+") ? hex($NF) : 0
			if (found) {
				if (roff == entry_off + 4) {
					printf "%x %x\n", entry_off, hex($4) + add
					exit
				}
				next
			}
			if ($5 == ".text" || $5 == sym) {
				target = hex($4) + add
				if (target >= s && target < s + sz) {
					found = 1
					entry_off = roff
				}
			}
		}'
}

read -r orig_other_off _ <<EOF
$(sym_range orig.o other)
EOF
read -r patched_other_off _ <<EOF
$(sym_range patched.o other)
EOF
[ -n "$orig_other_off" ] && [ -n "$patched_other_off" ] ||
	fail "missing symbol 'other' in orig.o or patched.o"
[ "$orig_other_off" != "$patched_other_off" ] ||
	fail "premise failed: other() did not move in .text ($orig_other_off)"

read -r orig_bug_off orig_str_off <<EOF
$(bug_entry_loc orig.o other)
EOF
read -r patched_bug_off patched_str_off <<EOF
$(bug_entry_loc patched.o other)
EOF
[ -n "$orig_bug_off" ] && [ -n "$patched_bug_off" ] ||
	fail "premise failed: could not locate other()'s __bug_table entry"
[ "$orig_bug_off" != "$patched_bug_off" ] ||
	fail "premise failed: other()'s __bug_table entry offset did not shift ($orig_bug_off)"
[ "$orig_str_off" != "$patched_str_off" ] ||
	fail "premise failed: other()'s .rodata.str1.1 offset did not shift ($orig_str_off)"

run_diff
assert_checksum_differs spacer
assert_checksum_matches target
assert_checksum_matches other
assert_symbol spacer
assert_no_symbol target
assert_no_symbol other

pass "__bug_table metadata changes move function checksums without position false positives"
