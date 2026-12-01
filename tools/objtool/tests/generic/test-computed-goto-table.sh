#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# A computed-goto table travels with the function it belongs to.
#
# ___bpf_prog_run() dispatches through a static local table of label
# addresses.  Those addresses point into the function itself, so the table
# describes one build of the code; it is not state to share with the running
# kernel.  klp diff correlates it like any other static local, and that goes
# wrong in two ways:
#
#   - When the patch leaves every label where it was, the table's contents
#     are unchanged, the patched function is pointed at the running kernel's
#     copy, and every dispatch lands in the original handlers.  The module
#     builds, loads and reports "patching complete", but the fix never runs.
#   - When the patch moves a label, the correlated table has changed, and klp
#     diff rejects the patch with "changed data".  No fix to such a function
#     can be built.
#
# A correct patch carries the table with the function, its entries pointing
# into the new code, in both cases.  Nothing fails at build or load time in the
# first, so only a test notices.
#
# Report: https://lore.kernel.org/live-patching/CAJATrkz6CgsaAFjeGT_1TuUTxrpVYEo=9rGuobnhpU-LPxv_dA@mail.gmail.com/
#
# Load-bearing in the fixture: the table is filled with a default first so
# that every entry has a relocation into interp(); the SAME_SIZE change is in
# the last block, because an edit to an earlier handler moved the labels after
# it under Clang although it looked the same size; and the table is named
# jumptable, as in the kernel.  Both directions are checked: an ordinary
# static local of the same function must still be correlated, and a table of
# an unchanged function must not be pulled in.

. "$(dirname "$0")/../lib.sh"

# gcc names a static local <var>.<id>, Clang <func>.<var>.
local_sym()
{
	in_symbols orig.o | awk -v v="$1" -v f="$2" '
		$4 == "OBJECT" && ($NF ~ ("^" v "[.][0-9]+$") || $NF == f "." v) {
			print $NF
			exit
		}'
}

# The section a symbol of out.o is defined in.
out_sym_section()
{
	local ndx

	ndx="$(out_symbols | awk -v n="$1" '$NF == n && $7 ~ /^[0-9]+$/ { print $7; exit }')"
	[ -n "$ndx" ] || return 0
	out_sections | sed 's/^ *\[ *//; s/\]//' | awk -v i="$ndx" '$1 == i { print $2; exit }'
}

# check [cflags...]: one build of the fixture, judged on both sides.
check()
{
	local same_size= table runs other_table sec

	case " $* " in *" -DSAME_SIZE "*) same_size=1 ;; esac

	# -Wno-override-init stands in for kernel/bpf/Makefile, which builds
	# core.o with it: the table is filled with a default and then
	# overridden per opcode, which Clang warns about by default.
	setup
	if [ -n "${MODULE:-}" ]; then
		build_module_pair computed_goto_table.c "$MODULE" -Wno-override-init "$@"
	else
		build_pair computed_goto_table.c -Wno-override-init "$@"
	fi
	run_checksum

	table="$(local_sym jumptable interp)"
	runs="$(local_sym runs interp)"
	other_table="$(local_sym table other)"
	[ -n "$table" ] && [ -n "$runs" ] && [ -n "$other_table" ] ||
		fail "[$*] fixture produced no static local symbols" \
		     "(jumptable '$table', runs '$runs', table '$other_table')"
	assert_input_symbol "$table"

	# The premise: the table's entries are relocations into interp's own
	# text, and the build pair differs the way this segment needs.  Not
	# every configuration keeps a table of code addresses: with retpolines
	# Clang lowers the computed goto to a switch, and the table holds no
	# address at all, so there is nothing for this test to check.
	in_relocs orig.o |
		awk '/^Relocation section/ { p = 0 } p; /^Relocation section/ && /data/ { p = 1 }' |
		grep -q '[[:space:]]\.text\.interp[[:space:]]' ||
		probe_skip "[$*] this compiler built the table without code addresses" \
			   "(Clang does with retpolines)"
	[ "$(checksum_of orig.o interp)" != "$(checksum_of patched.o interp)" ] ||
		fail "[$*] the patch did not change interp"
	if [ -n "$same_size" ]; then
		[ "$(checksum_of orig.o "$table")" = "$(checksum_of patched.o "$table")" ] ||
			probe_skip "[$*] the SAME_SIZE patch moved a label under this compiler"
	else
		[ "$(checksum_of orig.o "$table")" != "$(checksum_of patched.o "$table")" ] ||
			fail "[$*] the patch moved no label, so the table did not change"
	fi

	run_diff

	assert_patched interp
	assert_not_patched other

	# The table is the patch's own copy, pointing into the new interp
	# (klp diff names it by the function symbol, interp + <offset>).
	assert_no_klp_sym "$table"
	assert_symbol "$table"
	sec="$(out_sym_section "$table")"
	[ -n "$sec" ] || fail "[$*] '$table' is not defined in the output"
	section_relocs "$sec" | awk '$5 == "interp" || $5 == ".text.interp"' | grep -q . ||
		fail "[$*] '$table' in the output does not point into the patched interp"

	# The other direction: state is still shared, and the table of a
	# function the patch does not change stays out.
	assert_klp_sym "$runs" "${MODULE:-vmlinux}"
	assert_no_symbol "$other_table"

	cleanup
}

# Labels move: rejected as "changed data" today.  Unconditional, so the test
# can never skip as a whole.
check
check -DANNOTATE

# Labels stay: the silent case.  Built last, since a compiler which moves a
# label anyway can only skip it.
check -DSAME_SIZE
check -DANNOTATE -DSAME_SIZE

# The same in a module: the state it shares is the module's.
MODULE=klp_test_mod check -DANNOTATE -DSAME_SIZE

pass "computed-goto table carried with its function, whether or not its labels move"
