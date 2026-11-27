#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# BOOTCONFIGS: base:bconf-multi-02-select.base.bconf conflict:bconf-multi-05-conflict.bconf
# CMDLINE: bootconfig=base,conflict
# APPLETS: dmesg
# Check conflicting '=' redefinition across configs reports [idx:id] error
TRACEDIR="/sys/kernel/tracing"

if [ -d "$TRACEDIR/instances/base_inst" ] || \
   [ -d "$TRACEDIR/instances/conflict_inst" ]; then
	echo "FAIL: conflicting bootconfigs should not be applied"
	exit 1
fi

if ! dmesg | grep -q 'Failed to parse bootconfig \[1:conflict\]: Value is redefined'; then
	echo "FAIL: expected [1:conflict] parse error in dmesg"
	dmesg | grep -i bootconfig
	exit 1
fi

echo "PASS: bconf-multi-05-conflict"
exit 0
