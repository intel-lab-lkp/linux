# SPDX-License-Identifier: GPL-2.0
#
# Shared bring-up for the J1939 selftest wrappers. A wrapper sets
# J1939_TEST_PROG to its test binary and sources this file:
#
#	J1939_TEST_PROG=test_j1939_base
#	source "$(dirname "$0")/j1939_lib.sh"
#
# It sets up (and tears down) the CAN interface named by CANIF (a vcan by
# default), runs the test binary through the kselftest net lib and reports the
# result.

ALL_TESTS="j1939_run"

net_dir=$(dirname "$0")/..
source "$net_dir/lib.sh"

export CANIF=${CANIF:-"vcan0"}
# 250 kbit/s: ISO 11783-2:2002 §3.6 (nominal 4 us bit time); same value in SAE
# J1939-11:2006 §3.12. J1939-15:1999 §3.14 Table 1 defers to J1939-11.
# Only the real-CAN path uses this; the default vcan ignores bitrate.
BITRATE=${BITRATE:-250000}

# Only undo what this script actually did: delete a vcan we created, and bring
# down an interface only if we brought it up. A failed setup() (e.g. CANIF
# already exists) must not disturb a pre-existing interface.
created=0
brought_up=0

setup()
{
	if [[ $CANIF == vcan* ]]; then
		ip link add name "$CANIF" type vcan || exit $ksft_skip
		created=1
	else
		ip link set dev "$CANIF" type can bitrate "$BITRATE" || exit $ksft_skip
	fi
	ip link set dev "$CANIF" up || exit $ksft_skip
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

	./"$J1939_TEST_PROG"
	rc=$?
	# The test binary exits ksft_skip when CANIF is missing or the kernel
	# lacks CAN_J1939; keep that a skip instead of letting check_err turn
	# any non-zero into a failure.
	if ((rc == ksft_skip)); then
		ret_set_ksft_status $ksft_skip "$J1939_TEST_PROG"
	else
		check_err $rc
	fi
	log_test "$J1939_TEST_PROG"
}

trap cleanup EXIT INT TERM
setup

tests_run

exit $EXIT_STATUS
