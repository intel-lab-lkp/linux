#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# CMDLINE: bootconfig bootconfig=
# APPLETS: zcat
# Check explicit empty bootconfig= disables earlier bootconfig selection
TRACEDIR="/sys/kernel/tracing"

if [ -r /proc/config.gz ] && \
   zcat /proc/config.gz 2>/dev/null | grep -q '^CONFIG_BOOT_CONFIG_FORCE=y$'; then
	echo "SKIP: CONFIG_BOOT_CONFIG_FORCE=y forces default bootconfig"
	exit 4
fi

if [ -d "$TRACEDIR/instances/cleared_inst" ]; then
	echo "FAIL: cleared_inst should not exist when bootconfig= clears selection"
	exit 1
fi

if [ -n "$(cat /proc/bootconfig)" ]; then
	echo "FAIL: /proc/bootconfig should be empty"
	cat /proc/bootconfig
	exit 1
fi

echo "PASS: bconf-multi-04-clear"
exit 0
