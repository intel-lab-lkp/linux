#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Generate synthetic console logs and run parse-console.sh on each one.
# Usage: parse-console-progress-test.sh [parse-console.sh [result-directory]]
# If a result directory is given, keep each run in a new subdirectory.
#
# Author: Kunwu Chan <kunwu.chan@gmail.com>

set -u

bindir="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)" || exit 1
parser="${1:-$bindir/parse-console.sh}"
if ! test -f "$parser"
then
	parser="$(type -P -- "$parser" || PATH="$bindir" type -P -- "$parser")" || exit 1
fi
case "$parser" in
/*) ;;
*) parser="$PWD/$parser" ;;
esac
if test "$#" -gt 1
then
	mkdir -p -- "$2" || exit 1
	t="$(mktemp -d -- "$2/parse-console-progress-test.XXXXXX")" || exit 1
else
	t="$(mktemp -d -- "${TMPDIR:-/tmp}/parse-console-progress-test.XXXXXX")" || exit 1
	trap 'rm -rf -- "$t"' EXIT
fi
CDPATH= cd -- "$t" || exit 1
t=$PWD
mkdir -- tmp || exit 1
if test "$#" -gt 1
then
	printf '# Results: %s\n' "$t"
fi
nchecks=0
nfailed=0

stats () {
	printf '[   %s] srcud-torture: rtc: ffff888012345678 ver: %s tfle: 0 %s\n' \
		"${3:-5.000000}" "$1" "$2"
}

check () {
	local name="$1" expected="$2" pattern="${3:-.}" actual status
	local dir="$name"

	mkdir -- "$dir" || exit 1
	cat > "$dir/console.log" || exit 1
	printf 'srcud-torture: End of test: SUCCESS\n' >> "$dir/console.log" || exit 1
	# The parser reports these console failures through its diagnostics.
	TORTURE_SUITE=rcu LC_ALL=C TMPDIR=tmp PATH="$bindir:$PATH" \
		bash -- "$parser" "$dir/console.log" "$name" > "$dir/output" 2>&1
	status=$?
	printf '%s\n' "$status" > "$dir/exit-status" || exit 1
	actual=pass
	if test -s "$dir/console.log.diags"
	then
		actual=fail
	fi
	nchecks=$((nchecks + 1))
	if test "$status" -eq 0 && test "$actual" = "$expected" &&
	   { test "$expected" = pass || grep -Eq "$pattern" "$dir/console.log.diags"; }
	then
		echo "ok $nchecks - $name"
	else
		echo "not ok $nchecks - $name (parser exit $status, $actual, expected $expected)"
		cat "$dir/output"
		if test -f "$dir/console.log.diags"
		then
			cat "$dir/console.log.diags"
		fi
		nfailed=$((nfailed + 1))
	fi
}

check legacy-progress pass < <(stats 106 ''; stats 107 '')
check legacy-stall fail 'GP HANG' < <(stats 106 ''; stats 106 '')
check legacy-regression fail 'BAD SEQ' < <(stats 107 ''; stats 106 '')
check legacy-nonnumeric fail 'BAD SEQ' < <(stats 106 ''; stats broken '')
check legacy-initial-zero fail 'BAD SEQ|GP HANG' < <(stats 0 ''; stats 1 '')

# Adjacent integers across awk's double-precision boundary.
check double-adjacent-progress pass < <(stats 9007199254740992 ''; stats 9007199254740993 '')
check double-adjacent-regression fail 'BAD SEQ' < <(
	stats 9007199254740993 ''
	stats 9007199254740992 ''
)
check legacy-truncated-version fail 'BAD SEQ' < <(
	stats 0 ''
	printf 'srcud-torture: rtc: ffff888012345678 ver: \n'
)
check digit-growth-progress pass < <(stats 9 ''; stats 10 '')
check large-version-regression fail 'BAD SEQ' < <(
	stats 18446744073709551615 'wgps: 1'
	stats 18446744073709551614 'wgps: 2'
)

echo "1..$nchecks"
test "$nfailed" -eq 0
