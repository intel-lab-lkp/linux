#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# DPLL device and pin feature tests. Exercises individual dpll_device_ops
# and dpll_pin_ops callbacks, verifying get/set roundtrips through the
# netlink interface. By default a dpllsim device with a known pin layout
# is created. Set DPLL_DEV_ID or DPLL_DRIVER to run against an existing
# device instead, the checks that hold for the simulator alone then run
# only when the script created the device, which DPLL_DRIVER=dpllsim
# asks for.
#
# The tests reconfigure a spare input pin of the device and restore it
# afterwards, see pick_tune_pin. A pin the device uses as its reference
# is never picked, but on hardware a spare pin that carries a valid
# signal can still be selected while a test reconfigures it, so do not
# point the script at a device whose reference must not be disturbed.
#
# Copyright (c) 2026 Red Hat, Inc.

SCRIPTDIR=$(dirname "$(readlink -e "${BASH_SOURCE[0]}")")

source "$SCRIPTDIR/../../net/lib.sh"
source "$SCRIPTDIR/dpll_lib.sh"

# The input pins of the device under test, read once it is known.
input_pins=()

ALL_TESTS="
	test_pin_state_transitions
	test_pin_priority_get_set
	test_pin_frequency_set_get
	test_pin_phase_adjust_set_get
"

##############################################################################
# Pin-level feature tests

# Find the input pin connected on the device, the reference of a device in
# manual mode. Prints nothing when there is none.
find_connected_pin()
{
	local pin_id

	for pin_id in "${input_pins[@]}"; do
		if [ "$(dpll_pin_get_state "$DPLL_DEV_ID" "$pin_id")" = \
		     connected ]; then
			echo "$pin_id"
			return
		fi
	done
}

# Return 0 when PIN_TUNE_ID advertises the capability. Otherwise log the
# test, as failed when the pin could not be queried and as skipped or
# failed with the given reason when it lacks the capability, and return
# 1.
# $1: capability, $2: test name, $3: reason
pin_tune_capable()
{
	dpll_pin_has_capability "$PIN_TUNE_ID" "$1"
	case $? in
	0)
		return 0
		;;
	1)
		dpll_log_test_skip_or_fail "$2" "$3"
		;;
	*)
		check_err 1 "pin $PIN_TUNE_ID query failed"
		log_test "$2"
		;;
	esac
	return 1
}

test_pin_priority_get_set()
{
	local before target after reason candidate

	RET=0

	if [ -z "$PIN_TUNE_ID" ]; then
		dpll_log_test_skip_or_fail "DPLL pin priority set/get" \
		    "no spare input pin"
		return
	fi
	if ! dpll_pin_set_supports prio; then
		log_test_skip "DPLL pin priority set/get" \
		    "dpll tool lacks pin set prio"
		return
	fi
	pin_tune_capable priority-can-change "DPLL pin priority set/get" \
			 "priority cannot change" || return

	before=$(dpll_pin_get_prio "$DPLL_DEV_ID" "$PIN_TUNE_ID")
	if [ -z "$before" ]; then
		dpll_log_test_skip_or_fail "DPLL pin priority set/get" \
		    "prio not reported"
		return
	fi
	# A device may report a priority it does not accept back, one that
	# marks an unused pin for instance, and the pin could not be
	# restored then. Writing the current value changes nothing, so
	# that is tried before the pin is touched.
	if ! dpll_pin_set_prio "$DPLL_DEV_ID" "$PIN_TUNE_ID" "$before"; then
		reason=${DPLL_LAST_ERR%%$'\n'*}
		dpll_log_test_skip_or_fail "DPLL pin priority set/get" \
		    "cannot write the current prio back${reason:+, $reason}"
		return
	fi
	defer dpll_restore dpll_pin_set_prio "$DPLL_DEV_ID" "$PIN_TUNE_ID" \
	      "$before"

	# The accepted range is not advertised, so try one below the current
	# value and then small values, a refusal of all of them is a skip on
	# a device the user provided, the simulator accepts every value
	# tried here.
	target=""
	for candidate in $((before - 1)) 1 7; do
		[ "$candidate" -ge 0 ] && [ "$candidate" != "$before" ] ||
			continue
		if dpll_pin_set_prio "$DPLL_DEV_ID" "$PIN_TUNE_ID" \
				     "$candidate"; then
			target=$candidate
			break
		fi
		reason=${DPLL_LAST_ERR%%$'\n'*}
	done
	if [ -z "$target" ]; then
		dpll_log_test_skip_or_fail "DPLL pin priority set/get" \
		    "cannot set a new prio${reason:+, $reason}"
		return
	fi
	after=$(dpll_pin_get_prio "$DPLL_DEV_ID" "$PIN_TUNE_ID")
	if [ "$after" != "$target" ]; then
		check_err 1 "priority expected $target, got '$after'"
	fi

	dpll_pin_set_prio "$DPLL_DEV_ID" "$PIN_TUNE_ID" "$before"
	check_err $? "cannot restore pin priority"
	after=$(dpll_pin_get_prio "$DPLL_DEV_ID" "$PIN_TUNE_ID")
	if [ "$after" != "$before" ]; then
		check_err 1 "priority not restored, got '$after'"
	fi

	log_test "DPLL pin priority set/get"
}

test_pin_state_transitions()
{
	local mode before state after reason ref_pin
	local states

	RET=0

	if [ -z "$PIN_TUNE_ID" ]; then
		dpll_log_test_skip_or_fail "DPLL pin state transitions" \
		    "no spare input pin"
		return
	fi
	if ! dpll_pin_set_supports state; then
		log_test_skip "DPLL pin state transitions" \
		    "dpll tool lacks pin set state"
		return
	fi
	pin_tune_capable state-can-change "DPLL pin state transitions" \
			 "state cannot change" || return

	# The states a user may request depend on the device mode, see
	# Documentation/driver-api/dpll.rst: connected and disconnected
	# select and deselect the reference in manual mode, selectable and
	# disconnected offer a pin to the automatic selection or withdraw
	# it. The simulator runs in automatic mode.
	mode=$(dpll_device_get_mode "$DPLL_DEV_ID")
	case "$mode" in
	automatic)
		states="disconnected selectable"
		;;
	manual)
		states="connected disconnected"
		;;
	*)
		dpll_log_test_skip_or_fail "DPLL pin state transitions" \
		    "device mode '$mode' not handled"
		return
		;;
	esac

	before=$(dpll_pin_get_state "$DPLL_DEV_ID" "$PIN_TUNE_ID")
	if [ -z "$before" ]; then
		dpll_log_test_skip_or_fail "DPLL pin state transitions" \
		    "state not reported"
		return
	fi
	# The automatic selection may have taken the pin since it was
	# picked, it is the reference then and not to be touched.
	if [ "$mode" = automatic ] && [ "$before" = connected ]; then
		dpll_log_test_skip_or_fail "DPLL pin state transitions" \
		    "spare input pin became the reference"
		return
	fi

	# In manual mode connecting the pin makes it the reference and
	# takes that over from the pin connected so far, so that one is
	# connected back at the end. The deferred commands run last in
	# first out, so the reconnect is deferred first and runs after the
	# restore deferred below has disconnected the test pin again. In
	# automatic mode the pin is not connected, see how PIN_TUNE_ID is
	# picked, and the test never connects it, the device keeps the
	# reference it locked to.
	ref_pin=""
	if [ "$mode" = manual ]; then
		ref_pin=$(find_connected_pin)
		if [ -n "$ref_pin" ]; then
			defer dpll_restore dpll_pin_set_state "$DPLL_DEV_ID" \
			      "$ref_pin" connected
		fi
	fi
	# Restore the original state even when the test aborts half way.
	defer dpll_restore dpll_pin_set_state "$DPLL_DEV_ID" "$PIN_TUNE_ID" \
	      "$before"

	# A driver may refuse a state the capability promises, for a
	# constraint the interface does not tell. On a device provided by
	# the user that is a skip with the reason the tool reported, on
	# the created device a failure, the simulator accepts both states
	# of its mode. The test ends there, whichever set was refused, a
	# state that was not set has nothing to read back and the deferred
	# restores put the pins back. A refusal after a readback failed
	# does not turn the test into a skip, see
	# dpll_log_test_skip_or_fail. A refused restore is treated the same
	# way when nothing failed before it, afterwards it is one more
	# failure.
	for state in $states; do
		if ! dpll_pin_set_state "$DPLL_DEV_ID" "$PIN_TUNE_ID" \
					"$state"; then
			reason=${DPLL_LAST_ERR%%$'\n'*}
			dpll_log_test_skip_or_fail \
			    "DPLL pin state transitions" \
			    "cannot set pin state to $state${reason:+, $reason}"
			return
		fi
		# A device in automatic mode may pick the pin it was
		# offered as its reference, the pin reports connected
		# then.
		after=$(dpll_pin_get_state "$DPLL_DEV_ID" "$PIN_TUNE_ID")
		if [ "$after" != "$state" ] &&
		   [ "$mode/$state/$after" != automatic/selectable/connected ]
		then
			check_err 1 "pin not $state, state '$after'"
		fi
	done
	state=$after

	# Connected is not a state of automatic mode and the simulator
	# refuses it. Hardware drivers are not held to that, ice for one
	# accepts it there, and a pin with the state-connected-override
	# capability would take over the reference, so the check runs on
	# the device the script created only.
	if [ "$mode" = automatic ] && [ -n "$DPLL_CREATED_DEVICE" ]; then
		if dpll_pin_set_state "$DPLL_DEV_ID" "$PIN_TUNE_ID" \
					connected; then
			check_err 1 "connected accepted in automatic mode"
		fi
		after=$(dpll_pin_get_state "$DPLL_DEV_ID" "$PIN_TUNE_ID")
		if [ "$after" != "$state" ]; then
			check_err 1 "refused state changed the pin to '$after'"
		fi
	fi

	if ! dpll_pin_set_state "$DPLL_DEV_ID" "$PIN_TUNE_ID" "$before"; then
		reason=${DPLL_LAST_ERR%%$'\n'*}
		reason=${reason:+, $reason}
		if [ "$RET" -eq 0 ]; then
			dpll_log_test_skip_or_fail \
			    "DPLL pin state transitions" \
			    "cannot set pin state to $before$reason"
			return
		fi
		check_err 1 "cannot restore pin state$reason"
	fi
	# The automatic selection may pick a pin that is selectable again,
	# like it may in the loop above.
	after=$(dpll_pin_get_state "$DPLL_DEV_ID" "$PIN_TUNE_ID")
	if [ "$after" != "$before" ] &&
	   [ "$mode/$before/$after" != automatic/selectable/connected ]; then
		check_err 1 "pin state not restored, got '$after'"
	fi

	if [ -n "$ref_pin" ]; then
		dpll_pin_set_state "$DPLL_DEV_ID" "$ref_pin" connected
		check_err $? "cannot connect the reference pin $ref_pin back"
		after=$(dpll_pin_get_state "$DPLL_DEV_ID" "$ref_pin")
		if [ "$after" != connected ]; then
			check_err 1 "reference pin $ref_pin is '$after'"
		fi
	fi

	log_test "DPLL pin state transitions"
}

test_pin_phase_adjust_set_get()
{
	local before target after json min max gran reason

	RET=0

	if [ -z "$PIN_TUNE_ID" ]; then
		dpll_log_test_skip_or_fail "DPLL pin phase-adjust set/get" \
		    "no spare input pin"
		return
	fi
	if ! dpll_pin_set_supports phase-adjust; then
		log_test_skip "DPLL pin phase-adjust set/get" \
		    "dpll tool lacks pin set phase-adjust"
		return
	fi

	# A query that failed is not a pin without a phase adjust.
	if ! before=$(dpll_pin_get_phase_adjust "$PIN_TUNE_ID") ||
	   ! json=$(dpll_pin_json "$PIN_TUNE_ID"); then
		check_err 1 "pin $PIN_TUNE_ID query failed"
		log_test "DPLL pin phase-adjust set/get"
		return
	fi
	if [ -z "$before" ]; then
		dpll_log_test_skip_or_fail "DPLL pin phase-adjust set/get" \
		    "phase adjust not reported"
		return
	fi
	if ! [[ "$before" =~ ^-?[0-9]+$ ]]; then
		check_err 1 "phase adjust '$before' is not a number"
		log_test "DPLL pin phase-adjust set/get"
		return
	fi

	# Pick a target inside the advertised range different from the
	# current value, a multiple of the granularity, which is taken as 1
	# when the driver reports none.
	min=$(jq -r '.["phase-adjust-min"] // empty' <<< "$json")
	max=$(jq -r '.["phase-adjust-max"] // empty' <<< "$json")
	gran=$(jq -r '.["phase-adjust-gran"] // empty' <<< "$json")
	if [ -z "$min" ] || [ -z "$max" ]; then
		dpll_log_test_skip_or_fail "DPLL pin phase-adjust set/get" \
		    "no adjust range"
		return
	fi
	# The core refuses a value outside the range or off the
	# granularity, the current one included. A pin that sits at such a
	# value could not be put back, so bail out before the restore is
	# scheduled.
	if [ "$before" -lt "$min" ] || [ "$before" -gt "$max" ]; then
		dpll_log_test_skip_or_fail "DPLL pin phase-adjust set/get" \
		    "current phase adjust outside the adjust range"
		return
	fi
	if [ -n "$gran" ] && [ $((before % gran)) -ne 0 ]; then
		dpll_log_test_skip_or_fail "DPLL pin phase-adjust set/get" \
		    "current phase adjust not a granularity multiple"
		return
	fi
	[ -n "$gran" ] || gran=1
	defer dpll_restore dpll_pin_set_phase_adjust "$PIN_TUNE_ID" "$before"

	# Shell division truncates towards zero, so round the bounds towards
	# the inside of the range explicitly, which matters for negative ones.
	target=$((max / gran * gran))
	[ "$target" -gt "$max" ] && target=$((target - gran))
	if [ "$target" = "$before" ]; then
		target=$((min / gran * gran))
		[ "$target" -lt "$min" ] && target=$((target + gran))
	fi
	if [ "$target" = "$before" ] || [ "$target" -gt "$max" ] ||
	   [ "$target" -lt "$min" ]; then
		log_test_skip "DPLL pin phase-adjust set/get" "range too narrow"
		return
	fi

	# A driver may enforce a granularity it does not report or another
	# constraint, a skip on a device the user provided, the simulator
	# accepts every value its range and granularity allow.
	if ! dpll_pin_set_phase_adjust "$PIN_TUNE_ID" "$target"; then
		reason=${DPLL_LAST_ERR%%$'\n'*}
		dpll_log_test_skip_or_fail "DPLL pin phase-adjust set/get" \
		    "cannot set phase-adjust=$target${reason:+, $reason}"
		return
	fi
	after=$(dpll_pin_get_phase_adjust "$PIN_TUNE_ID")
	if [ "$after" != "$target" ]; then
		check_err 1 "phase-adjust expected $target, got '$after'"
	fi

	dpll_pin_set_phase_adjust "$PIN_TUNE_ID" "$before"
	check_err $? "cannot restore phase-adjust"
	after=$(dpll_pin_get_phase_adjust "$PIN_TUNE_ID")
	if [ "$after" != "$before" ]; then
		check_err 1 "phase-adjust not restored, got '$after'"
	fi

	log_test "DPLL pin phase-adjust set/get"
}

test_pin_frequency_set_get()
{
	local before target after reason json

	RET=0

	if [ -z "$PIN_TUNE_ID" ]; then
		dpll_log_test_skip_or_fail "DPLL pin frequency set/get" \
		    "no spare input pin"
		return
	fi
	if ! dpll_pin_set_supports frequency; then
		log_test_skip "DPLL pin frequency set/get" \
		    "dpll tool lacks pin set frequency"
		return
	fi

	# A query that failed is not a pin without a frequency.
	if ! before=$(dpll_pin_get_frequency "$PIN_TUNE_ID"); then
		check_err 1 "pin $PIN_TUNE_ID query failed"
		log_test "DPLL pin frequency set/get"
		return
	fi
	if [ -z "$before" ]; then
		dpll_log_test_skip_or_fail "DPLL pin frequency set/get" \
		    "frequency not reported"
		return
	fi
	if ! [[ "$before" =~ ^[0-9]+$ ]]; then
		check_err 1 "frequency '$before' is not a number"
		log_test "DPLL pin frequency set/get"
		return
	fi
	if ! json=$(dpll_pin_json "$PIN_TUNE_ID"); then
		check_err 1 "pin $PIN_TUNE_ID query failed"
		log_test "DPLL pin frequency set/get"
		return
	fi
	# The core refuses a frequency outside the supported ranges, the
	# current one included, and a driver may report one it does not
	# offer, zl3073x reads a sub-Hz reference back as 0 Hz. Such a pin
	# could not be restored, so bail out before it is touched.
	if ! jq -e --argjson cur "$before" \
		'any(.["frequency-supported"][]?;
		     .["frequency-min"] <= $cur and
		     .["frequency-max"] >= $cur)' <<< "$json" &> /dev/null; then
		dpll_log_test_skip_or_fail "DPLL pin frequency set/get" \
		    "current frequency is not a supported one"
		return
	fi
	defer dpll_restore dpll_pin_set_frequency "$PIN_TUNE_ID" "$before"

	# Pick a supported frequency different from the current one. Both
	# ends of every supported range are candidates, so a pin with a
	# single range still has an alternative unless it is one value wide.
	target=$(jq -r --argjson cur "$before" \
		    '[.["frequency-supported"][]? |
		      .["frequency-min"], .["frequency-max"] |
		      numbers | select(. != $cur)][0] // empty' <<< "$json")
	if [ -z "$target" ]; then
		dpll_log_test_skip_or_fail "DPLL pin frequency set/get" \
		    "no alternative supported frequency"
		return
	fi

	# A driver without a frequency setter or with constraints of its own
	# may refuse the candidate, a skip on a device the user provided, the
	# simulator accepts every advertised value.
	if ! dpll_pin_set_frequency "$PIN_TUNE_ID" "$target"; then
		reason=${DPLL_LAST_ERR%%$'\n'*}
		dpll_log_test_skip_or_fail "DPLL pin frequency set/get" \
		    "cannot set frequency=$target${reason:+, $reason}"
		return
	fi
	after=$(dpll_pin_get_frequency "$PIN_TUNE_ID")
	if [ "$after" != "$target" ]; then
		check_err 1 "frequency expected $target, got '$after'"
	fi

	dpll_pin_set_frequency "$PIN_TUNE_ID" "$before"
	check_err $? "cannot restore frequency"
	after=$(dpll_pin_get_frequency "$PIN_TUNE_ID")
	if [ "$after" != "$before" ]; then
		check_err 1 "frequency not restored, got '$after'"
	fi

	log_test "DPLL pin frequency set/get"
}

##############################################################################

cleanup()
{
	# A second signal must not abort the teardown half way.
	trap '' INT TERM

	# Run the pending restores of an interrupted test first, the device
	# they apply to may be one the user provided.
	defer_scopes_cleanup
	if [ -n "$DPLL_CREATED_DEVICE" ]; then
		dpllsim_delete_device "$DPLL_CREATED_DEVICE" ||
			log_info "cannot delete device $DPLL_CREATED_DEVICE"
	fi
	# The device whose creation a signal interrupted is recorded by the
	# library alone, a double delete of a tracked one is harmless.
	if [ -n "$DPLLSIM_CREATED_NAME" ]; then
		dpllsim_delete_device "$DPLLSIM_CREATED_NAME" ||
			log_info "cannot delete device $DPLLSIM_CREATED_NAME"
	fi
	dpll_lib_cleanup
}

dpll_lib_check_prereqs
# Another run would find the devices of this one left behind, see the
# lock in the library.
dpll_lib_lock

# The module check may mount configfs, so the exit trap that unmounts it
# again has to be in place before. INT and TERM exit through it as well,
# so that a timeout imposed by the harness still restores the device.
trap cleanup EXIT
trap 'exit 1' INT TERM

if [ -n "${DPLL_DEV_ID:-}" ] || [ -n "${DPLL_DRIVER:-}" ]; then
	dpll_lib_init
fi
# With the module there, a device that cannot be created, registered or
# found on netlink is a failure of what the tests cover, not a skip.
if [ -z "${DPLL_DEV_ID:-}" ]; then
	dpllsim_check_module
	if ! dpllsim_setup_standard_device; then
		echo "FAIL: cannot create dpllsim device"
		exit "$ksft_fail"
	fi
	DPLL_DEV_ID=$DPLLSIM_DEV_ID
	DPLL_CREATED_DEVICE=$DPLLSIM_CREATED_NAME
	DPLL_MODULE_NAME="dpllsim"
fi

log_info "testing DPLL device $DPLL_DEV_ID (module $DPLL_MODULE_NAME)"

# Return 0 when the pin is a spare input of the device: disconnected or
# selectable on it and not reported as connected by any of its parent
# devices nor, where the tool prints the operational state, as active.
# A pin can be registered on several devices, and what a test changes
# on it, the frequency for one, is shared by all of them. Return 1 when
# the pin is not spare and 2 when it could not be queried.
# $1: device id, $2: pin id
pin_is_spare()
{
	local out

	out=$(dpll pin show id "$2" -j 2>/dev/null) || return 2
	jq -e --argjson dev "$1" '
		(.pin[0]? // .) | [.["parent-device"][]?] |
		any(.[]; .["parent-id"] == $dev and
			 (.state == "disconnected" or
			  .state == "selectable")) and
		all(.[]; .state != "connected" and .operstate != "active")' \
		<<< "$out" &> /dev/null || return 1
}

# PIN_TUNE_ID is the input pin the tests reconfigure. It must not be the
# reference the device is locked to, so it is taken from the spare
# inputs, see pin_is_spare. When the first dumped input pin and another
# one both qualify the other one is taken, drivers tend to list their
# primary reference first. Tests that need the pin skip when there is
# none rather than reconfiguring the reference. A pin that cannot be
# queried is a failure, not a pin that is in use.
pick_tune_pin()
{
	local pin_id

	PIN_TUNE_ID=""
	for pin_id in "${input_pins[@]}"; do
		pin_is_spare "$DPLL_DEV_ID" "$pin_id"
		case $? in
		0)
			;;
		1)
			continue
			;;
		*)
			echo "FAIL: cannot query pin $pin_id"
			exit "$ksft_fail"
			;;
		esac
		PIN_TUNE_ID=$pin_id
		[ "$pin_id" != "${input_pins[0]}" ] && return
	done
}

# A dump that failed is not a device without input pins.
if ! dpll_pin_ids_read input_pins dpll_pin_find_by_direction \
		       "$DPLL_DEV_ID" input; then
	echo "FAIL: cannot dump the pins of DPLL device $DPLL_DEV_ID"
	exit "$ksft_fail"
fi
pick_tune_pin

tests_run

exit $EXIT_STATUS
