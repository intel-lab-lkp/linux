#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# The cold part of a ThinLTO-promoted function must keep a name of its own,
# with no hash in it, so that both parts correlate.
#
# Clang splits helper() into helper.llvm.<hash> and helper.llvm.<hash>.cold
# and, unlike gcc, does not type the cold part as a function.  Three cases:
#
#   - Only the TU's hash moved.  If the cold part's demangled name keeps the
#     hash, the parent's checksum changes and the cold part looks new.  The
#     livepatch then carries functions the patch never touched, and if one of
#     them is notrace, klp diff rejects it.
#
#   - helper() changed and is no longer split, or changed and is promoted only
#     in the patched build.  If the cold part demangles to its parent's name,
#     the parent pairs with the cold part or with nothing, and is reported as
#     new.  It gets no klp_funcs entry and is silently not patched.
#
# -fsplit-machine-functions and the sample profile stand in for
# CONFIG_AUTOFDO_CLANG with CONFIG_LTO_CLANG_THIN; scripts/Makefile.autofdo
# passes them to the compiler and to the link.  -fprofile-sample-accurate is
# the fixture's own: with it, code the profile has no samples for is cold, so
# a profile of entry counts alone splits helper().  A profile with line
# offsets would tie the test to the fixture's layout.

. "$(dirname "$0")/../lib.sh"

setup
clang_only "ThinLTO requires clang"

find_thinlto_toolchain ||
	probe_skip "no matching clang/lld pair for a ThinLTO link; set THIN_LD to one"

# lld renamed -split-machine-functions to -function-splitting=all; try the new
# name first, as scripts/Makefile.autofdo does.
for opt in -function-splitting=all -split-machine-functions; do
	"$THIN_LD" -r "-plugin-opt=$opt" "$workdir/probe.o" \
		-o "$workdir/probe.elf" 2>/dev/null && THIN_SPLIT="$opt" && break
done
[ -n "${THIN_SPLIT:-}" ] ||
	probe_skip "$THIN_LD takes neither name of the machine function splitting option"

build_thinlto()		# $1 output object, $2... extra flags
{
	local out="$1" t
	shift

	# As in build_one(): a fresh object needs its checksums taken again.
	rm -f "$workdir/.checksummed"

	for t in "" -DTU_B; do
		$THIN_CC -flto=thin -O2 -ffunction-sections -fdata-sections $FTRACE_CFLAGS \
			-gline-tables-only -fsplit-machine-functions \
			-fprofile-sample-use="$workdir/sample.prof" -fprofile-sample-accurate \
			"$@" $t -c "$FIXTURES_DIR/thinlto_cold.c" \
			-o "$workdir/tu$t.o" 2>/dev/null || return 1
	done
	"$THIN_LD" -r --lto-sample-profile="$workdir/sample.prof" \
		"-plugin-opt=$THIN_SPLIT" \
		"$workdir/tu.o" "$workdir/tu-DTU_B.o" -o "$out" 2>/dev/null || return 1
	record_mcount "$out"
}

# helper_sym <object> <suffix regex>: the helper symbol with that suffix
helper_sym() { in_symbols "$1" | awk -v re="^helper$2\$" '$NF ~ re { print $NF }'; }

# check <variant flags>: build the pair and name helper()'s parts in it
check()
{
	cleanup
	setup

	cat > "$workdir/sample.prof" <<-EOF
	helper:1000:1000
	bump:1000:1000
	target:1000:1000
	other_entry:1000:1000
	EOF

	build_thinlto "$workdir/orig.o" "$@" ||
		probe_skip "ThinLTO build with a sample profile failed ($THIN_CC, $THIN_LD)"
	build_thinlto "$workdir/patched.o" "$@" -DPATCHED ||
		probe_skip "ThinLTO build with a sample profile failed ($THIN_CC, $THIN_LD)"

	orig_cold="$(helper_sym orig.o '([.]llvm[.][0-9]+)?[.]cold')"
	patched_cold="$(helper_sym patched.o '[.]llvm[.][0-9]+[.]cold')"
	patched_helper="$(helper_sym patched.o '[.]llvm[.][0-9]+')"

	[ -n "$orig_cold" ] ||
		probe_skip "$THIN_CC did not split helper() in orig.o"
	[ -n "$patched_helper" ] ||
		fail "helper() was not promoted in patched.o; the fixture tests nothing"
}

orig_promoted() { [ "${orig_cold#helper.llvm.}" != "$orig_cold" ]; }

no_correlation_warning()
{
	diff_log | grep -q 'no correlation' &&
		fail "$(diff_log | grep 'no correlation' | head -1)"
	return 0
}

# The changed helper() is listed for patching and not taken for a new function.
helper_patched()
{
	assert_reloc_sym .init.klp_funcs "$patched_helper"
	diff_log | grep -q 'new function: helper' &&
		fail "$(diff_log | grep 'new function: helper' | head -1)"
	return 0
}

# Only the hash moved: neither part of helper() is cloned, and the cold part
# finds its twin.
check
orig_promoted ||
	fail "helper() was not promoted in orig.o; the fixture tests nothing"
[ -n "$patched_cold" ] ||
	probe_skip "$THIN_CC did not split helper() in patched.o"
[ "${orig_cold%.cold}" != "${patched_cold%.cold}" ] ||
	probe_skip "$THIN_CC gave the same ThinLTO hash for both builds"
run_diff
# With the profile, target() may sit in .text.hot.target.
out_sections | grep -qE '[[:space:]]\.text\.(hot\.)?target[[:space:]]' ||
	fail "target was not cloned"
out_sections | grep -q 'helper\.llvm\.' &&
	fail "helper was cloned: $(diff_log | grep helper | head -2)"
no_correlation_warning

# helper() changed and lost its cold part.
check -DUNSPLIT
orig_promoted ||
	fail "helper() was not promoted in orig.o; the fixture tests nothing"
[ -z "$patched_cold" ] ||
	fail "helper() is still split in patched.o; the fixture tests nothing"
run_diff
helper_patched

# helper() changed and was promoted only in the patched build.  Both parts
# find their twins.
check -DLATE_PROMOTE -DCHANGE_HELPER
orig_promoted &&
	fail "helper() was promoted in orig.o; the fixture tests nothing"
[ -n "$patched_cold" ] ||
	probe_skip "$THIN_CC did not split helper() in patched.o"
run_diff
helper_patched
no_correlation_warning

pass "ThinLTO-promoted function and its .cold part correlated"
