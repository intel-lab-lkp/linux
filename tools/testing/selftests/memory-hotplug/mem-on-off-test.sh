#!/bin/bash
# SPDX-License-Identifier: GPL-2.0

KSELFTEST_KTAP_HELPERS="$(dirname "$(realpath "$0")")/../kselftest/ktap_helpers.sh"
source "$KSELFTEST_KTAP_HELPERS" || exit 1

SYSFS=
MODPROBE=
NOTIFIER_ERR_INJECT_DIR=
NOTIFIER_MODULE=memory-notifier-error-inject
ERR_INJECT_ERRNO=-12
MAX_BLOCKS=4
MAX_OFFLINE_ATTEMPTS=8

module_loaded=0
loading_module=0
signal_status=0
injected_action=
declare -A initial_state initial_zone
test_memory=()

prerequisite()
{
	if [ "$UID" -ne 0 ]; then
		ktap_skip_all "must be run as root"
		exit "$KSFT_SKIP"
	fi

	SYSFS=$(findmnt -n -f -t sysfs -o TARGET)
	if [ ! -d "$SYSFS/devices/system/memory" ]; then
		ktap_skip_all "memory hotplug sysfs is not available"
		exit "$KSFT_SKIP"
	fi
	if ! command -v timeout >/dev/null; then
		ktap_skip_all "timeout is required"
		exit "$KSFT_SKIP"
	fi
	MODPROBE=$(command -v modprobe)
}

prepare_error_inject()
{
	local debugfs action

	debugfs=$(findmnt -n -f -t debugfs -O rw -o TARGET)
	if [ ! -d "$debugfs" ]; then
		ktap_print_msg "writable debugfs is not mounted"
		return 1
	fi

	NOTIFIER_ERR_INJECT_DIR=$debugfs/notifier-error-inject/memory
	if [ -d "$NOTIFIER_ERR_INJECT_DIR" ] ||
	   [ -d "$SYSFS/module/memory_notifier_error_inject" ]; then
		ktap_print_msg "$NOTIFIER_MODULE is already present"
		return 1
	fi

	if [ -z "$MODPROBE" ]; then
		ktap_print_msg "modprobe is not available"
		return 1
	fi

	# Defer a signal until the result of modprobe is recorded.
	loading_module=1
	if "$MODPROBE" -q --first-time "$NOTIFIER_MODULE" priority=0; then
		module_loaded=1
	fi
	loading_module=0
	if [ "$signal_status" -ne 0 ]; then
		exit "$signal_status"
	fi
	if [ "$module_loaded" -eq 0 ]; then
		ktap_print_msg "could not load $NOTIFIER_MODULE"
		return 1
	fi

	for action in MEM_GOING_OFFLINE MEM_GOING_ONLINE; do
		if [ ! -w "$NOTIFIER_ERR_INJECT_DIR/actions/$action/error" ]; then
			ktap_print_msg "$action error injection is unavailable"
			return 1
		fi
	done
}

set_injection()
{
	local action=$1
	local error=$2

	# Keep track of the action even if the write fails or is interrupted.
	injected_action=$action
	if ! printf '%s\n' "$error" > "$NOTIFIER_ERR_INJECT_DIR/actions/$action/error"; then
		ktap_print_msg "Could not set $action injection to $error"
		return 1
	fi
	if [ "$error" -eq 0 ]; then
		injected_action=
	fi
}

clear_injection()
{
	[ -z "$injected_action" ] || set_injection "$injected_action" 0
}

memory_state_is()
{
	grep -qx "$2" "$SYSFS/devices/system/memory/memory$1/state"
}

memory_zone_is()
{
	grep -Fxq -- "$2" "$SYSFS/devices/system/memory/memory$1/valid_zones"
}

online_memory()
{
	echo "online_$2" > "$SYSFS/devices/system/memory/memory$1/state"
}

offline_memory()
{
	timeout --foreground -k 2s 10s sh -c 'echo offline > "$1"' sh \
		"$SYSFS/devices/system/memory/memory$1/state"
}

online_memory_blocks()
{
	local type=$1 expected_ret=$2 block actual_ret ret=0

	for block in "${test_memory[@]}"; do
		if ! memory_state_is "$block" offline; then
			ktap_print_msg "memory$block must be offline before onlining"
			ret=1
			continue
		fi
		online_memory "$block" "$type" 2>/dev/null
		actual_ret=$?
		if [ "$actual_ret" -ne "$expected_ret" ]; then
			ktap_print_msg "Onlining memory$block as $type returned $actual_ret," \
				"expected $expected_ret"
			ret=1
		elif [ "$expected_ret" -eq 0 ]; then
			if ! memory_state_is "$block" online ||
			   ! memory_zone_is "$block" Movable; then
				ktap_print_msg "memory$block did not come online in ZONE_MOVABLE"
				ret=1
			fi
		elif ! memory_state_is "$block" offline; then
			ktap_print_msg "memory$block did not stay offline"
			ret=1
		fi
	done
	return "$ret"
}

offline_memory_blocks()
{
	local expected_ret=$1 block actual_ret ret=0
	local expected_state=offline

	[ "$expected_ret" -eq 0 ] || expected_state=online
	for block in "${test_memory[@]}"; do
		if ! memory_state_is "$block" online; then
			ktap_print_msg "memory$block must be online before offlining"
			ret=1
			continue
		fi
		offline_memory "$block" 2>/dev/null
		actual_ret=$?
		if [ "$actual_ret" -eq 124 ]; then
			ktap_print_msg "Offlining memory$block timed out ($actual_ret)"
			ret=1
		elif [ "$actual_ret" -ge 128 ]; then
			ktap_print_msg "Offlining memory$block was interrupted or killed ($actual_ret)"
			ret=1
		elif [ "$actual_ret" -ge 125 ]; then
			ktap_print_msg "Could not run offlining for memory$block ($actual_ret)"
			ret=1
		elif [ "$actual_ret" -ne "$expected_ret" ]; then
			ktap_print_msg "Offlining memory$block returned $actual_ret," \
				"expected $expected_ret"
			ret=1
		elif ! memory_state_is "$block" "$expected_state"; then
			ktap_print_msg "memory$block should be $expected_state"
			ret=1
		fi
	done
	return "$ret"
}

find_test_memory_blocks()
{
	local -a candidates=()
	local path block state zone target attempts=0

	for path in "$SYSFS"/devices/system/memory/memory[0-9]*; do
		block=${path##*/memory}
		[[ "$block" =~ ^[0-9]+$ ]] && [ -r "$path/valid_zones" ] || continue
		candidates+=("$path")
	done
	target=$(((${#candidates[@]} + 1) / 2))
	[ "$target" -le "$MAX_BLOCKS" ] || target=$MAX_BLOCKS
	ktap_print_msg "Selecting up to $target memory blocks"

	for path in "${candidates[@]}"; do
		[ "${#test_memory[@]}" -lt "$target" ] || break
		read -r state < "$path/state" || continue
		[ "$state" = offline ] || continue
		block=${path##*/memory}
		initial_state[$block]=offline
		test_memory+=("$block")
	done

	for path in "${candidates[@]}"; do
		[ "${#test_memory[@]}" -lt "$target" ] || break
		[ "$attempts" -lt "$MAX_OFFLINE_ATTEMPTS" ] || break
		read -r state < "$path/state" || continue
		[ "$state" = online ] || continue
		IFS= read -r zone < "$path/valid_zones" || continue
		case "$zone" in
		DMA|DMA32|Normal|Movable) ;;
		*) continue ;;
		esac
		block=${path##*/memory}
		[ -z "${initial_state[$block]}" ] || continue
		# The write can change state even if the command reports failure.
		initial_zone[$block]=$zone
		initial_state[$block]=online
		attempts=$((attempts + 1))
		if offline_memory "$block" 2>/dev/null &&
		   memory_state_is "$block" offline; then
			test_memory+=("$block")
		elif memory_state_is "$block" online &&
		     memory_zone_is "$block" "$zone"; then
			unset 'initial_state[$block]' 'initial_zone[$block]'
		else
			ktap_print_msg "Unexpected state or zone after offlining memory$block"
			return 1
		fi
	done
	return 0
}

restore_memory_block()
{
	local block=$1 type=kernel zone=${initial_zone[$1]}

	if [ "${initial_state[$block]}" = offline ]; then
		memory_state_is "$block" offline ||
			offline_memory "$block" || return 1
		memory_state_is "$block" offline
		return
	fi

	if memory_state_is "$block" online; then
		memory_zone_is "$block" "$zone" && return 0
		offline_memory "$block" || return 1
	fi
	memory_state_is "$block" offline || return 1
	# online_kernel selects a kernel zone; verify the exact original zone.
	[ "$zone" != Movable ] || type=movable
	online_memory "$block" "$type" || return 1
	memory_state_is "$block" online && memory_zone_is "$block" "$zone"
}

cleanup()
{
	local block ret=0

	if [ "$module_loaded" -eq 1 ]; then
		clear_injection || ret=1
		if "$MODPROBE" -q -r "$NOTIFIER_MODULE"; then
			module_loaded=0
			injected_action=
		else
			ktap_print_msg "Could not unload $NOTIFIER_MODULE"
			ret=1
		fi
	fi
	for block in "${!initial_state[@]}"; do
		if restore_memory_block "$block"; then
			unset 'initial_state[$block]' 'initial_zone[$block]'
		else
			ktap_print_msg "Could not restore memory$block to" \
				"${initial_state[$block]} ${initial_zone[$block]}"
			ret=1
		fi
	done
	return "$ret"
}

cleanup_on_exit()
{
	local status=$?

	trap - EXIT
	trap ':' HUP INT TERM
	cleanup || status=1
	exit "$status"
}

handle_signal()
{
	signal_status=$1
	if [ "$loading_module" -eq 0 ]; then
		exit "$signal_status"
	fi
}

test_offline_injection()
{
	online_memory_blocks movable 0 &&
		set_injection MEM_GOING_OFFLINE "$ERR_INJECT_ERRNO" &&
		offline_memory_blocks 1
}

offline_after_injection()
{
	clear_injection && offline_memory_blocks 0
}

run_notifier_tests()
{
	local offline_test="Offline memory after error injection"
	local kernel_test="Reject onlining to a kernel zone"
	local movable_test="Reject onlining to ZONE_MOVABLE"

	ktap_test_result "Reject offlining with error injection" \
		test_offline_injection
	if offline_after_injection; then
		ktap_test_pass "$offline_test"
		if set_injection MEM_GOING_ONLINE "$ERR_INJECT_ERRNO"; then
			ktap_test_result "$kernel_test" online_memory_blocks kernel 1
			ktap_test_result "$movable_test" online_memory_blocks movable 1
		else
			ktap_test_fail "$kernel_test (could not enable error injection)"
			ktap_test_skip "$movable_test"
		fi
	else
		ktap_test_fail "$offline_test"
		ktap_test_skip "$kernel_test"
		ktap_test_skip "$movable_test"
	fi
}

ktap_print_header
prerequisite
trap cleanup_on_exit EXIT
trap 'handle_signal 129' HUP
trap 'handle_signal 130' INT
trap 'handle_signal 143' TERM

if ! find_test_memory_blocks; then
	ktap_set_plan 2
	ktap_test_fail "Select memory blocks"
elif [ "${#test_memory[@]}" -eq 0 ]; then
	ktap_skip_all "unable to select an offline memory block"
	exit "$KSFT_SKIP"
else
	if prepare_error_inject; then
		notifier_tests=1
		ktap_set_plan 7
	else
		notifier_tests=0
		ktap_set_plan 3
	fi

	ktap_print_msg "Test scope: ${#test_memory[@]} memory block(s)"
	ktap_test_result "Online memory to ZONE_MOVABLE" \
		online_memory_blocks movable 0
	ktap_test_result "Offline memory" offline_memory_blocks 0
	if [ "$notifier_tests" -eq 1 ]; then
		run_notifier_tests
	fi
fi

ktap_test_result "Restore memory state and release notifier" cleanup
ktap_finished
