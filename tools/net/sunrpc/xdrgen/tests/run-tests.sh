#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# NAME.x with a NAME.err file must fail, and the first two lines of its
# diagnostic must match NAME.err. A bad-*.x file must fail without a
# traceback. Any other NAME.x is a positive case: the output of each
# subcommand must match the recorded NAME.*.out file.
#
# --update rewrites the .out files from the current tool. Review the
# diff before committing it.
#
# The test.*.out files are a snapshot of unreviewed output, and parts
# of them do not compile. A generator fix can change them.

set -u
export TZ=UTC

here=$(cd "$(dirname "$0")" && pwd)
tool="$here/../xdrgen"
update=0
if [ "${1:-}" = "--update" ]; then
	update=1
fi

work=$(mktemp -d) || exit 1
trap 'rm -rf "$work"' EXIT

fails=0
x=""
name=""

fail() {
	echo "FAIL: $x: $*"
	fails=$((fails + 1))
}

compare() {
	local suffix=$1
	shift

	if ! "$tool" "$@" > "$work/out" 2>&1; then
		fail "$* exited non-zero"
		head -n 20 "$work/out"
		return
	fi
	if [ $update -eq 1 ]; then
		cp "$work/out" "$here/$name.$suffix.out" ||
			fail "cannot update $name.$suffix.out"
		return
	fi
	if ! cmp -s "$work/out" "$here/$name.$suffix.out"; then
		fail "$suffix output differs"
		diff -u "$here/$name.$suffix.out" "$work/out" | head -n 40
	fi
}

cp "$here"/*.x "$work"/ || exit 1
# Generated files embed the .x modification time.
touch -d '2026-01-01T00:00:00Z' "$work"/*.x
cd "$work" || exit 1

for x in *.x; do
	name=${x%.x}

	case $name in
	bad-*)
		if "$tool" definitions "$x" > /dev/null 2> err; then
			fail "accepted a negative case"
		elif grep -q Traceback err; then
			fail "traceback"
		fi
		continue
		;;
	esac

	if [ -f "$here/$name.err" ]; then
		if "$tool" definitions "$x" > /dev/null 2> err; then
			fail "accepted a negative case"
			continue
		fi
		head -n 2 err > actual
		if ! cmp -s actual "$here/$name.err"; then
			fail "diagnostic differs"
			diff -u "$here/$name.err" actual
		fi
		continue
	fi

	compare definitions definitions "$x"
	compare declarations declarations "$x"
	compare source-server source --peer server "$x"
	compare source-client source --peer client "$x"
done

if [ $fails -eq 0 ]; then
	echo "all xdrgen cases passed"
fi
exit $((fails > 0))
