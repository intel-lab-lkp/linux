#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
KSELFTEST_KTAP_HELPERS="$(dirname "$(realpath "$0")")/../kselftest/ktap_helpers.sh"
source "$KSELFTEST_KTAP_HELPERS"

SYSFS=
DEBUGFS=
NOTIFIER_ERR_INJECT_DIR=
ERR_INJECT_ERRNO=-12
ERR_INJECT_PRIORITY=0
MAX_BLOCKS=4

declare -A INITIAL_STATE
test_memory=()

prepare_error_inject()
{
	DEBUGFS=$(mount -t debugfs | head -1 | awk '{ print $3 }')
	if [ ! -d "$DEBUGFS" ]; then
		ktap_print_msg "debugfs is not mounted"
		return
	fi
	if findmnt -rn -T "$DEBUGFS" -o VFS-OPTIONS | grep -qw ro; then
		ktap_print_msg "debugfs is mounted read-only"
		return
	fi

	/sbin/modprobe -q -r memory-notifier-error-inject
	/sbin/modprobe -q memory-notifier-error-inject priority=$ERR_INJECT_PRIORITY
	NOTIFIER_ERR_INJECT_DIR=$DEBUGFS/notifier-error-inject/memory
	if [ ! -d "$NOTIFIER_ERR_INJECT_DIR" ]; then
		ktap_print_msg "memory-notifier-error-inject module is not available"
		NOTIFIER_ERR_INJECT_DIR=
	fi
}

prerequisite()
{
	if [ "$UID" -ne 0 ]; then
		ktap_skip_all "must be run as root"
		exit "$KSFT_SKIP"
	fi
	SYSFS=$(mount -t sysfs | head -1 | awk '{ print $3 }')
	if [ ! -d "$SYSFS" ]; then
		ktap_skip_all "sysfs is not mounted"
		exit "$KSFT_SKIP"
	fi
	if ! compgen -G "$SYSFS/devices/system/memory/memory[0-9]*" >/dev/null; then
		ktap_skip_all "memory hotplug is not supported"
		exit "$KSFT_SKIP"
	fi
	if ! grep -q 1 "$SYSFS"/devices/system/memory/memory[0-9]*/removable; then
		ktap_skip_all "no hot-pluggable memory"
		exit "$KSFT_SKIP"
	fi
	prepare_error_inject
}

memory_is_online()
{
	grep -qx online "$SYSFS/devices/system/memory/memory$1/state"
}

memory_is_offline()
{
	grep -qx offline "$SYSFS/devices/system/memory/memory$1/state"
}

online_memory()
{
	echo "online_$2" > "$SYSFS/devices/system/memory/memory$1/state"
}

offline_memory()
{
	timeout --foreground 10s sh -c 'echo offline > "$1"' sh \
		"$SYSFS/devices/system/memory/memory$1/state"
}

online_memory_blocks()
{
	local actual_ret block
	local expected_ret=$3
	local -n blocks=$1
	local online_type=$2
	local ret=0

	for block in "${blocks[@]}"; do
		online_memory "$block" "$online_type" 2>/dev/null
		actual_ret=$?
		if [ "$actual_ret" -ne "$expected_ret" ]; then
			ktap_print_msg \
				"Onlining memory block $block as $online_type" \
				"returned $actual_ret, expected $expected_ret"
			ret=1
		elif [ "$expected_ret" -eq 0 ] && ! memory_is_online "$block"; then
			ktap_print_msg "Memory block $block remained offline"
			ret=1
		elif [ "$expected_ret" -ne 0 ] && ! memory_is_offline "$block"; then
			ktap_print_msg "Memory block $block was onlined unexpectedly"
			ret=1
		fi
	done
	return $ret
}

offline_memory_blocks()
{
	local actual_ret block
	local expected_ret=$2
	local -n blocks=$1
	local ret=0

	for block in "${blocks[@]}"; do
		offline_memory "$block" 2>/dev/null
		actual_ret=$?
		if [ "$actual_ret" -ne "$expected_ret" ]; then
			ktap_print_msg \
				"Offlining memory block $block returned $actual_ret," \
				"expected $expected_ret"
			ret=1
		elif [ "$expected_ret" -eq 0 ] && ! memory_is_offline "$block"; then
			ktap_print_msg "Memory block $block remained online"
			ret=1
		elif [ "$expected_ret" -ne 0 ] && ! memory_is_online "$block"; then
			ktap_print_msg "Memory block $block was offlined unexpectedly"
			ret=1
		fi
	done
	return $ret
}

find_test_memory_blocks()
{
	local -a candidates
	local cur_block path
	local -n blocks=$1
	local target

	for path in "$SYSFS"/devices/system/memory/memory[0-9]*; do
		candidates+=("${path##*/memory}")
	done
	target=$(((${#candidates[@]} + 1) / 2))
	[ "$target" -gt "$MAX_BLOCKS" ] && target=$MAX_BLOCKS
	blocks=()
	ktap_print_msg "Trying to offline up to $target memory block(s):"

	for cur_block in "${candidates[@]}"; do
		[ "${#blocks[@]}" -ge "$target" ] && break
		if memory_is_offline "$cur_block"; then
			ktap_print_msg "$cur_block is already offline"
			INITIAL_STATE[$cur_block]=offline
			blocks+=("$cur_block")
		fi
	done
	for cur_block in "${candidates[@]}"; do
		[ "${#blocks[@]}" -ge "$target" ] && break
		memory_is_offline "$cur_block" && continue
		memory_is_online "$cur_block" || continue
		if offline_memory_blocks cur_block 0 &>/dev/null; then
			ktap_print_msg "Offlining $cur_block succeeded"
			INITIAL_STATE[$cur_block]=online
			blocks+=("$cur_block")
		fi
	done
	[ "${#blocks[@]}" -gt 0 ]
}

restore_memory_blocks()
{
	local block ret=0
	for block in "${test_memory[@]}"; do
		if [ "${INITIAL_STATE[$block]}" = offline ]; then
			memory_is_offline "$block" || offline_memory "$block" || ret=1
		else
			memory_is_online "$block" || online_memory "$block" kernel || ret=1
		fi
	done
	return $ret
}

cleanup()
{
	if [ -n "$NOTIFIER_ERR_INJECT_DIR" ]; then
		echo 0 > "$NOTIFIER_ERR_INJECT_DIR/actions/MEM_GOING_OFFLINE/error" 2>/dev/null
		echo 0 > "$NOTIFIER_ERR_INJECT_DIR/actions/MEM_GOING_ONLINE/error" 2>/dev/null
		/sbin/modprobe -q -r memory-notifier-error-inject
	fi
	restore_memory_blocks >/dev/null 2>&1
}

ktap_print_header
prerequisite
find_test_memory_blocks test_memory
if [ "${#test_memory[@]}" -eq 0 ]; then
	ktap_skip_all "unable to offline any memory"
	exit "$KSFT_SKIP"
fi

trap cleanup EXIT
if [ -n "$NOTIFIER_ERR_INJECT_DIR" ]; then
	ktap_set_plan 7
else
	ktap_set_plan 3
fi
ktap_print_msg "Test scope: ${#test_memory[@]} memory block(s)"

ktap_test_result "Online memory to ZONE_MOVABLE" \
	online_memory_blocks test_memory movable 0
ktap_test_result "Offline memory" \
	offline_memory_blocks test_memory 0

if [ -n "$NOTIFIER_ERR_INJECT_DIR" ]; then
	online_memory_blocks test_memory movable 0
	echo $ERR_INJECT_ERRNO > "$NOTIFIER_ERR_INJECT_DIR/actions/MEM_GOING_OFFLINE/error"
	ktap_test_result "Offline memory with error injection" \
		offline_memory_blocks test_memory 1
	echo 0 > "$NOTIFIER_ERR_INJECT_DIR/actions/MEM_GOING_OFFLINE/error"
	ktap_test_result "Offline memory" \
		offline_memory_blocks test_memory 0
	echo $ERR_INJECT_ERRNO > "$NOTIFIER_ERR_INJECT_DIR/actions/MEM_GOING_ONLINE/error"
	ktap_test_result "Reonline memory with error injection" \
		online_memory_blocks test_memory kernel 1
	ktap_test_result "Reonline memory with error injection to ZONE_MOVABLE" \
		online_memory_blocks test_memory movable 1
	echo 0 > "$NOTIFIER_ERR_INJECT_DIR/actions/MEM_GOING_ONLINE/error"
	/sbin/modprobe -q -r memory-notifier-error-inject
	NOTIFIER_ERR_INJECT_DIR=
fi

ktap_test_result "Restore memory state" restore_memory_blocks
trap - EXIT
ktap_finished
