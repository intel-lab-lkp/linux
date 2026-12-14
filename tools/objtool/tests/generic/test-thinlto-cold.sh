#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# A ThinLTO-promoted function which clang split into a hot part and a .cold
# part must not show up as changed when only its translation unit's hash moved.
#
# Clang names the cold part helper.llvm.<hash>.cold and, unlike gcc, does not
# type it as a function.  If its demangled name keeps the hash, any change to
# the TU changes the checksum of its parent, and the cold part fails to
# correlate and looks new.  The livepatch then carries functions the patch
# never touched, and if one of them is notrace, klp diff rejects it.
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

cat > "$workdir/sample.prof" <<EOF
helper:1000:1000
bump:1000:1000
target:1000:1000
other_entry:1000:1000
EOF

build_thinlto()		# $1 output object, $2 extra flags
{
	local t
	for t in "" -DTU_B; do
		$THIN_CC -flto=thin -O2 -ffunction-sections -fdata-sections $FTRACE_CFLAGS \
			-gline-tables-only -fsplit-machine-functions \
			-fprofile-sample-use="$workdir/sample.prof" -fprofile-sample-accurate \
			$2 $t -c "$FIXTURES_DIR/thinlto_cold.c" \
			-o "$workdir/tu$t.o" 2>/dev/null || return 1
	done
	"$THIN_LD" -r --lto-sample-profile="$workdir/sample.prof" \
		-plugin-opt=-split-machine-functions \
		"$workdir/tu.o" "$workdir/tu-DTU_B.o" -o "$1" 2>/dev/null || return 1
	record_mcount "$1"
}

build_thinlto "$workdir/orig.o" "" ||
	probe_skip "ThinLTO build with a sample profile failed ($THIN_CC, $THIN_LD)"
build_thinlto "$workdir/patched.o" -DPATCHED ||
	probe_skip "ThinLTO build with a sample profile failed ($THIN_CC, $THIN_LD)"

# The premise: helper() was promoted and split in both objects, its hash
# differs between them, and the cold part is untyped.  A cold part typed as a
# function is demangled anyway and tests nothing here.
cold_sym() { in_symbols "$1" | awk '$NF ~ /^helper\.llvm\.[0-9]+\.cold$/ { print $4, $NF }'; }
orig_cold="$(cold_sym orig.o)"
new_cold="$(cold_sym patched.o)"

[ -n "$orig_cold" ] && [ -n "$new_cold" ] ||
	probe_skip "$THIN_CC did not split the promoted helper into a .cold part"
[ "${orig_cold%% *}" = NOTYPE ] ||
	probe_skip "$THIN_CC types the cold part as ${orig_cold%% *}"
[ "$orig_cold" != "$new_cold" ] ||
	probe_skip "$THIN_CC gave the same ThinLTO hash for both builds"

run_diff

# With the profile, target() may sit in .text.hot.target.
out_sections | grep -qE '[[:space:]]\.text\.(hot\.)?target[[:space:]]' ||
	fail "target was not cloned"

# Neither part of helper() changed, so neither is cloned, and the cold part
# found its twin.
out_sections | grep -q 'helper\.llvm\.' &&
	fail "helper was cloned: $(diff_log | grep helper | head -2)"
diff_log | grep -q 'no correlation' &&
	fail "$(diff_log | grep 'no correlation' | head -1)"

pass "ThinLTO-promoted .cold part correlated across differing hashes"
