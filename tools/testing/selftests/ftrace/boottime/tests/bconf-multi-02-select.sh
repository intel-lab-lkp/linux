#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# CMDLINE: bootconfig=base,dbg
# Check bootconfig=<id1>,<id2> selects and merges configs with := override
TRACEDIR="/sys/kernel/tracing"

if [ ! -d "$TRACEDIR/instances/base_inst" ]; then
	echo "FAIL: instance base_inst does not exist"
	exit 1
fi

if [ ! -d "$TRACEDIR/instances/dbg_inst" ]; then
	echo "FAIL: instance dbg_inst does not exist"
	exit 1
fi

if [ -d "$TRACEDIR/instances/alt_inst" ]; then
	echo "FAIL: unselected instance alt_inst should not exist"
	exit 1
fi

BUF_RAW=$(cat "$TRACEDIR/instances/base_inst/buffer_size_kb")
case "$BUF_RAW" in
	*"expanded:"*)
		BUFSIZE=$(echo "$BUF_RAW" | sed -n 's/.*expanded: *\([0-9]*\).*/\1/p')
		;;
	*)
		BUFSIZE="$BUF_RAW"
		;;
esac
case "$BUFSIZE" in
	''|*[!0-9]*)
		echo "FAIL: base_inst buffer_size_kb is non-numeric ('$BUF_RAW')"
		exit 1
		;;
esac
if [ "$BUFSIZE" -lt 2048 ] || [ "$BUFSIZE" -ge 2100 ]; then
	echo "FAIL: base_inst buffer_size_kb is '$BUF_RAW', expected ~2048"
	exit 1
fi

if ! grep -q 'ftrace.instance.base_inst.buffer_size = "2048K"' /proc/bootconfig; then
	echo "FAIL: overridden buffer_size not in /proc/bootconfig"
	exit 1
fi

if ! grep -q "bconf_test_arg=from_dbg" /proc/cmdline; then
	echo "FAIL: overridden kernel.bconf_test_arg not in /proc/cmdline"
	exit 1
fi

echo "PASS: bconf-multi-02-select"
exit 0
