#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Shell functions for the klp-build tests.
#
# Each test creates a small source tree, adds some patches, runs
# "klp-build --patch-only" on them and checks the fixed patch it prints.
# Nothing gets compiled, so the source files don't need to build.

export LC_ALL=C

# Kselftest framework requirement - SKIP code is 4
ksft_skip=4

# skip(msg) - testing can't proceed
#	msg - explanation
function skip() {
	echo "SKIP: $1" >&2
	exit $ksft_skip
}

# die(msg) - game over, man
#	msg - dying words
function die() {
	echo "ERROR: $1" >&2
	exit 1
}

TEST_DIR="$(cd "$(dirname "$0")" && pwd)"

# Installed tests have copies of the scripts next to them
if [[ -x "$TEST_DIR/klp-build" ]]; then
	SCRIPT_DIR="$TEST_DIR"
else
	SCRIPT_DIR="$TEST_DIR/../../../../../scripts/livepatch"
fi
[[ -x "$SCRIPT_DIR/klp-build" ]] || skip "klp-build not found"

for cmd in gawk recountdiff; do
	command -v "$cmd" > /dev/null || skip "$cmd not found"
done
patch --version 2> /dev/null | grep -q "GNU patch" || skip "GNU patch not found"

# setup_tree() - create an empty source tree for klp-build to run in
#
# klp-build has to run from the top of the tree it lives in, so link it into
# scripts/livepatch/.  Patches are kept outside the tree.
function setup_tree() {
	WORK_DIR="$(mktemp -d)" || die "mktemp failed"
	trap 'rm -rf "$WORK_DIR"' EXIT

	TREE="$WORK_DIR/tree"
	PATCH_DIR="$WORK_DIR/patches"

	mkdir -p "$TREE/scripts/livepatch" "$PATCH_DIR"
	ln -s "$SCRIPT_DIR/klp-build" "$SCRIPT_DIR/fix-patch-lines" \
		"$TREE/scripts/livepatch/"
}

# add_file(path) - add a source file read from stdin to the tree
#	path - path of the file, relative to the top of the tree
function add_file() {
	mkdir -p "$TREE/$(dirname "$1")"
	cat > "$TREE/$1"
}

# add_patch(name) - add a patch read from stdin
#	name - file name of the patch
function add_patch() {
	cat > "$PATCH_DIR/$1"
}

# start_test(name) - start a test
#	name - what the test checks
function start_test() {
	echo -n "TEST: $1 ... "
}

# not_ok(msg, [file]) - report a failed test and exit
#	msg - what went wrong
#	file - details to show
function not_ok() {
	echo -e "not ok\n"
	echo "$1"
	[[ $# -gt 1 ]] && cat "$2"
	echo
	die "klp-build kselftest(s) failed"
}

# run_klp_build(patch...) - run "klp-build --patch-only", and check that it
# leaves the source tree as it found it
#	patch - name of a patch added with add_patch()
function run_klp_build() {
	local patches=()
	local patch

	for patch in "$@"; do
		patches+=("$PATCH_DIR/$patch")
	done

	rm -rf "$WORK_DIR/orig"
	cp -a "$TREE" "$WORK_DIR/orig"

	STATUS=0
	(cd "$TREE" && ./scripts/livepatch/klp-build --patch-only "${patches[@]}") \
		> "$WORK_DIR/stdout" 2> "$WORK_DIR/stderr" || STATUS=$?

	diff -ru "$WORK_DIR/orig" "$TREE" > "$WORK_DIR/tree.diff" ||
		not_ok "klp-build left the source tree modified:" "$WORK_DIR/tree.diff"
}

# expect_patch() - check that klp-build succeeded without warnings, and printed
# the patch read from stdin
#
# Only what the patch changes is compared.  Trailing whitespace is ignored, so
# blank context lines can be written as empty lines, and so are "diff" lines
# and timestamps.  A file diffed against an epoch timestamp counts as
# /dev/null.
function expect_patch() {
	local expected="$WORK_DIR/expected"
	local result="$WORK_DIR/result"
	local normalize=(sed -E
		-e '/^diff /d'
		-e 's/^(---|\+\+\+) [^\t]*\t(1969-12-31|1970-01-01) .*/\1 \/dev\/null/'
		-e 's/^((---|\+\+\+) [^\t]*)\t.*/\1/'
		-e 's/[[:space:]]*$//')

	[[ $STATUS -eq 0 ]] || not_ok "klp-build failed:" "$WORK_DIR/stderr"
	[[ -s "$WORK_DIR/stderr" ]] && not_ok "klp-build warned:" "$WORK_DIR/stderr"

	"${normalize[@]}" > "$expected"
	"${normalize[@]}" "$WORK_DIR/stdout" > "$result"

	diff -u --label expected --label result "$expected" "$result" > "$WORK_DIR/result.diff" ||
		not_ok "unexpected patch:" "$WORK_DIR/result.diff"

	echo "ok"
}

# expect_error(msg) - check that klp-build failed with an error message
#	msg - the message, without the "error: klp-build: " prefix
function expect_error() {
	[[ $STATUS -ne 0 ]] || not_ok "klp-build succeeded unexpectedly:" "$WORK_DIR/stdout"
	[[ -s "$WORK_DIR/stdout" ]] && not_ok "klp-build printed a patch:" "$WORK_DIR/stdout"

	grep -qxF "error: klp-build: $1" "$WORK_DIR/stderr" ||
		not_ok "klp-build didn't fail with \"$1\":" "$WORK_DIR/stderr"

	echo "ok"
}
