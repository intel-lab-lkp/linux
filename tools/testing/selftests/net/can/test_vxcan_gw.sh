#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# CAN frames that cross network namespaces over a vxcan pair and are routed by
# can-gw in the peer's namespace.
#
# A CAN frame carries the index of the interface it first appeared on, and
# can-gw does not route a frame to the interface with that index. After a vxcan
# pair that index has to be the one of the peer in the namespace the frame
# entered, not the one of the sending interface in the namespace it left:
#
# - a frame must not be dropped because the index of the interface it was sent
#   on happens to equal the index of the job's destination device
# - a frame that is echoed on the destination must not be routed back to the
#   vxcan pair it came from

# shellcheck disable=SC2034 # used by tests_run in lib.sh
ALL_TESTS="
	test_forward_same_index
	test_forward_other_index
	test_no_return_to_sender
"

test_dir=$(dirname "$0")
# shellcheck source=../lib.sh
source "$test_dir/../lib.sh"

FRAMES=10
WAIT_MS=2000
QUIET_MS=1000
MAX_HOPS=/sys/module/can_gw/parameters/max_hops

gw()
{
	ip netns exec "$NS_GW" "$test_dir/test_vxcan_gw" "$@"
}

box()
{
	ip netns exec "$NS_BOX" "$test_dir/test_vxcan_gw" "$@"
}

# setup_topology FILLERS - a virtual bus and the gateway jobs in one namespace,
# the peer of a vxcan pair in another. Both namespaces are new, so the bus and
# the peer get the same index, unless FILLERS interfaces are created in the
# peer's namespace first.
setup_topology()
{
	local fillers=$1
	local i

	setup_ns NS_GW NS_BOX || exit "$ksft_skip"

	if ! ip -n "$NS_GW" link add name bus0 type vcan; then
		echo "SKIP: cannot create a vcan interface"
		exit "$ksft_skip"
	fi
	for ((i = 0; i < fillers; i++)); do
		ip -n "$NS_BOX" link add name "filler$i" type vcan
	done
	if ! ip -n "$NS_GW" link add name pair0 type vxcan \
	     peer name can0 netns "$NS_BOX"; then
		echo "SKIP: cannot create a vxcan pair"
		exit "$ksft_skip"
	fi

	ip -n "$NS_GW" link set dev bus0 up
	ip -n "$NS_GW" link set dev pair0 up
	ip -n "$NS_BOX" link set dev can0 up
}

ifindex()
{
	ip -n "$1" -o link show dev "$2" | cut -d: -f1
}

all_forwarded()
{
	[ "$(gw handled pair0 bus0)" = "$FRAMES" ]
}

# Send from the peer and check that the job from the pair to the bus has
# handled every frame.
check_forwarding()
{
	gw add-job pair0 bus0
	check_err $? "cannot add the gateway job"
	box send can0 "$FRAMES"
	check_err $? "cannot send"
	busywait "$WAIT_MS" all_forwarded
	check_err $? "$(gw handled pair0 bus0) of $FRAMES frames forwarded"
}

test_forward_same_index()
{
	RET=0

	setup_topology 0
	[ "$(ifindex "$NS_GW" bus0)" = "$(ifindex "$NS_BOX" can0)" ]
	check_err $? "bus0 and the vxcan peer did not get the same index"
	check_forwarding

	log_test "forward, peer and destination with the same index"
}

test_forward_other_index()
{
	RET=0

	setup_topology 1
	[ "$(ifindex "$NS_GW" bus0)" != "$(ifindex "$NS_BOX" can0)" ]
	check_err $? "bus0 and the vxcan peer got the same index"
	check_forwarding

	log_test "forward, peer and destination with different indexes"
}

test_no_return_to_sender()
{
	local returned
	local peer

	RET=0

	if [ "$(cat "$MAX_HOPS")" -lt 2 ]; then
		log_test_skip "no return to the sender" "can_gw max_hops < 2"
		return
	fi

	# The peer's index has to differ from bus0, or the frames are dropped
	# before they reach the bus, and from pair0, or the index the frames
	# carry is by chance the right one and they are not returned without
	# the fix either.
	setup_topology 2
	peer=$(ifindex "$NS_BOX" can0)
	[ "$peer" != "$(ifindex "$NS_GW" bus0)" ] &&
		[ "$peer" != "$(ifindex "$NS_GW" pair0)" ]
	check_err $? "the vxcan peer shares its index with bus0 or pair0"

	# The echo makes the bus hand the frame to the job towards the pair.
	gw add-job bus0 pair0 && gw add-job pair0 bus0 echo
	check_err $? "cannot add the gateway jobs"

	returned=$(box send-count-rx can0 "$FRAMES" "$QUIET_MS")
	all_forwarded
	check_err $? "$(gw handled pair0 bus0) of $FRAMES frames forwarded"
	[ "$returned" = 0 ]
	check_err $? "$returned of $FRAMES frames returned to their sender"

	log_test "no return to the sender"
}

# Removing can-gw removes the jobs of every namespace. From here only the
# current namespace and the named ones can be looked at.
no_jobs_anywhere()
{
	local ns

	"$test_dir/test_vxcan_gw" no-jobs || return 1
	for ns in $(ip netns list | cut -d' ' -f1); do
		ip netns exec "$ns" "$test_dir/test_vxcan_gw" no-jobs ||
			return 1
	done
}

# rtnetlink does not load can-gw on demand, and max_hops can only be set when
# the module is loaded. The last test needs two hops: load the module with
# them, or load it again when another test left it with the default of one
# hop and no job is in use.
GW_MODULE=kept
if [ ! -d /sys/module/can_gw ]; then
	modprobe -q can-gw max_hops=2 2>/dev/null && GW_MODULE=loaded
elif [ "$(cat "$MAX_HOPS")" -lt 2 ] && no_jobs_anywhere &&
     modprobe -q -r can-gw 2>/dev/null; then
	modprobe -q can-gw max_hops=2
	GW_MODULE=reloaded
fi
if [ ! -r "$MAX_HOPS" ]; then
	echo "SKIP: no CAN gateway (CONFIG_CAN_GW)"
	exit "$ksft_skip"
fi

# Leave can-gw as it was found.
cleanup()
{
	cleanup_all_ns
	case "$GW_MODULE" in
	loaded)
		modprobe -q -r can-gw
		;;
	reloaded)
		modprobe -q -r can-gw
		modprobe -q can-gw
		;;
	esac
}

trap cleanup EXIT

tests_run

exit "$EXIT_STATUS"
