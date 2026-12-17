#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# An STT_FILE symbol whose name contains ".cold" must not be reclassified as a
# cold STT_FUNC subfunction.  Guards "objtool: Do not classify STT_FILE symbols
# as cold subfunctions".
#
# elf_add_symbol() rewrites non-klp, non-section symbols containing ".cold" to
# STT_FUNC so Clang's untyped cold subfunctions work with the rest of objtool.
# Without excluding STT_FILE, compiling a translation unit whose filename
# contains ".cold" turns its FILE symbol into a cold function, causing
# read_symbols() to fail with "can't find parent function" (and preventing
# objtool from processing the object at all).
#
# Copy basic.c to foo.cold.c inside $workdir so the compiler emits an STT_FILE
# symbol containing ".cold" without adding a ".cold" source file to the tree.

. "$(dirname "$0")/../lib.sh"

setup

cp "$FIXTURES_DIR/basic.c" "$workdir/foo.cold.c" ||
	fail "cannot copy basic.c to foo.cold.c"

compile_cold_file()	# $1 output object, [cflags...]
{
	local out="$1"; shift

	# shellcheck disable=SC2086
	$CC -c $FIXTURE_CFLAGS "$@" -o "$workdir/$out" "$workdir/foo.cold.c" \
		2>"$workdir/cc.log" ||
		fail "foo.cold.c ($out) does not build: $(tail -1 "$workdir/cc.log")"

	in_symbols "$out" | awk '$4 == "FILE" && $NF ~ /(^|\/)foo\.cold\.c$/' | grep -q . ||
		fail "premise failed: $out has no STT_FILE symbol named foo.cold.c"

	record_mcount "$workdir/$out"
}

compile_cold_file orig.o
compile_cold_file patched.o -DPATCHED

run_diff

assert_patched     changed
assert_not_patched untouched

pass "STT_FILE symbol containing .cold not treated as cold subfunction"
