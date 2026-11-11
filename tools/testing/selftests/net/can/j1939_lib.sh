#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Shared bring-up for the J1939 selftest wrappers. A wrapper sources this
# file and runs the test binary of the same name, without .sh:
#
#	source "$(dirname "$0")/j1939_lib.sh"
#
# It creates (and deletes) the vcan named by CANIF (vcan0 by default), runs the
# test binary through the kselftest net lib and reports the result. The tests
# send frames as other nodes and forge Address Claims, so they must not run on
# a real CAN bus: a CANIF whose name does not start with "vcan" is skipped.
#
# For the J1939_STRICT_TIMING timing mode, see j1939_helpers.h.

# shellcheck disable=SC2034 # used by tests_run in lib.sh
ALL_TESTS="j1939_run"

net_dir=$(dirname "$0")/..
# shellcheck source=../lib.sh
source "$net_dir/lib.sh"

export CANIF=${CANIF:-"vcan0"}
J1939_TEST_PROG=$(basename "$0" .sh)

# Undo only what this script did: delete a vcan we created, and bring
# down an interface only if we brought it up. A failed setup() (e.g. CANIF
# already exists) must not disturb a pre-existing interface.
created=0
brought_up=0

setup()
{
	if [[ $CANIF != vcan* ]]; then
		echo "SKIP: CANIF name '$CANIF' does not start with vcan"
		exit "$ksft_skip"
	fi

	if ip link show "$CANIF" >/dev/null 2>&1; then
		echo "SKIP: $CANIF already exists;" \
		     "delete it and run the test again"
		exit "$ksft_skip"
	fi

	if ! ip link add name "$CANIF" type vcan; then
		echo "SKIP: cannot create $CANIF" \
		     "(no vcan support or no permission)"
		exit "$ksft_skip"
	fi
	created=1

	if ! ip link set dev "$CANIF" up; then
		echo "SKIP: cannot bring up $CANIF"
		exit "$ksft_skip"
	fi
	brought_up=1
}

cleanup()
{
	if [ "$brought_up" = 1 ]; then
		ip link set dev "$CANIF" down 2>/dev/null
	fi
	if [ "$created" = 1 ]; then
		ip link delete "$CANIF" 2>/dev/null
	fi
}

j1939_run()
{
	local rc

	"$(dirname "$0")/$J1939_TEST_PROG"
	rc=$?

	# The test binary exits ksft_skip when it cannot run (see
	# j1939_test_main()); keep that a skip instead of letting check_err
	# turn any non-zero into a failure.
	if ((rc == ksft_skip)); then
		ret_set_ksft_status "$ksft_skip" ""
	else
		check_err "$rc"
	fi
	log_test "$J1939_TEST_PROG"
}

trap cleanup EXIT
setup

tests_run

exit "$EXIT_STATUS"
