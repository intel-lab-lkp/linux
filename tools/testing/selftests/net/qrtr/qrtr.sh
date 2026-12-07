#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# Run the QRTR selftests.
#
# CONFIG_QRTR and CONFIG_QRTR_TUN are modules in this directory's config, so
# load them before running: a test that skips because a module was not loaded
# reports the same "not run" as a test with nothing to check, which hides a
# regression instead of showing it. Both modprobes are quiet and their failure
# is ignored, so a built-in or absent QRTR still reaches the tests, which skip
# on their own if the socket family or /dev/qrtr-tun really is unavailable.
#
# kselftest_harness exits KSFT_PASS even when every test skipped, so the exit
# status cannot tell a skip from a pass. Read each program's Totals line
# instead: if neither program passed a single test, exit KSFT_SKIP. A failure
# in either program always wins.

ksft_skip=4

cd "$(dirname "$0")" || exit 1

modprobe -q qrtr 2>/dev/null
modprobe -q qrtr-tun 2>/dev/null

tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT

ret=0
ran=0

for t in qrtr_sock qrtr_endpoint; do
	echo "# $t"
	{ ./"$t" 2>&1; echo $? >"$tmp/rc"; } | tee "$tmp/out"
	[ "$(cat "$tmp/rc")" = 0 ] || ret=1
	grep -q '^# Totals: pass:0 ' "$tmp/out" || ran=1
done

if [ $ret -eq 0 ] && [ $ran -eq 0 ]; then
	echo "# no QRTR test ran"
	exit $ksft_skip
fi

exit $ret
