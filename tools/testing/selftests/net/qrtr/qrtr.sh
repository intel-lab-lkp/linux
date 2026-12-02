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
# Only failure is propagated. kselftest_harness exits KSFT_PASS even when
# every test skipped, so a skip cannot be detected from the exit status here.

modprobe -q qrtr 2>/dev/null
modprobe -q qrtr-tun 2>/dev/null

ret=0

for t in qrtr_sock qrtr_endpoint; do
	echo "# $t"
	./"$t" || ret=$?
done

exit $ret
