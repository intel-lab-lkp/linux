#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# Standalone runner for tlob selftests

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
BINDIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
FTRACETEST="$(cd "$SCRIPT_DIR/../../../ftrace" && pwd)/ftracetest"

# The VM has no compiler: build the helper on the host first
# (make -C "$BINDIR" tlob_target).
if [ ! -x "$BINDIR/tlob_target" ]; then
	echo "ERROR: tlob_target not built in $BINDIR" >&2
	echo "       build it on the host: make -C $BINDIR tlob_target" >&2
	exit 1
fi

# A git checkout can bump the source mtime: warn, do not fail.
if [ -f "$BINDIR/tlob_target.c" ] &&
   [ "$BINDIR/tlob_target" -ot "$BINDIR/tlob_target.c" ]; then
	echo "WARNING: $BINDIR/tlob_target is older than $BINDIR/tlob_target.c;" >&2
	echo "         rebuild on the host to test the current source" >&2
fi

export VERIFICATIONTEST_BINDIR="$BINDIR"

exec "$FTRACETEST" -K --rv "$SCRIPT_DIR" "$@"
