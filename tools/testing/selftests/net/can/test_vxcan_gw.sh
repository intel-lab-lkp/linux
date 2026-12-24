#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# CAN frames that cross a vxcan pair and are routed by can-gw.
#
# A CAN frame carries the index of the interface it first appeared on and the
# number of can-gw jobs that have routed it. can-gw does not route a frame to
# the interface with that index and deletes a frame that has been routed
# max_hops times. An interface index is only valid in its own network
# namespace, and each namespace has its own jobs. When a frame enters another
# namespace over a vxcan pair, the index has to become the one of the peer and
# the hops have to start from zero. When both ends of the pair are in one
# namespace, both have to stay as they are:
#
# - a frame must not be dropped because the index of the interface it was sent
#   on happens to equal the index of the job's destination device
# - a frame that is echoed on the destination must not be routed back to the
#   vxcan pair it came from
# - the hops a frame has used in one namespace must not count in the next one
# - a frame that jobs route in a circle over a vxcan pair in one namespace
#   must be stopped by the hop limit

# shellcheck disable=SC2034 # used by tests_run in lib.sh
ALL_TESTS="
	test_forward_same_index
	test_forward_other_index
	test_no_return_to_sender
	test_fresh_hops_in_other_netns
	test_hop_limit_in_one_netns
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

# add_vcan NS NAME
add_vcan()
{
	ip -n "$1" link add name "$2" type vcan &&
		ip -n "$1" link set dev "$2" up
}

link_up()
{
	ip -n "$1" link show dev "$2" | grep -q "state UP"
}

# add_pair NS NAME PEER_NS PEER_NAME - the end that is set up first only
# transmits once the link watch has seen the carrier, so wait for it.
add_pair()
{
	ip -n "$1" link add name "$2" type vxcan peer name "$4" netns "$3" &&
		ip -n "$1" link set dev "$2" up &&
		ip -n "$3" link set dev "$4" up &&
		busywait "$WAIT_MS" link_up "$1" "$2"
}

# setup_topology FILLERS - a virtual bus and the gateway jobs in one namespace,
# the peer of a vxcan pair in another. Both namespaces are new, so the bus and
# the peer get the same index, unless FILLERS interfaces are created in the
# peer's namespace first.
setup_topology()
{
	local fillers=$1
	local i

	setup_ns NS_GW NS_BOX || return
	add_vcan "$NS_GW" bus0 || return
	for ((i = 0; i < fillers; i++)); do
		ip -n "$NS_BOX" link add name "filler$i" type vcan || return
	done
	add_pair "$NS_GW" pair0 "$NS_BOX" can0
}

ifindex()
{
	ip -n "$1" -o link show dev "$2" | cut -d: -f1
}

# all_handled gw|box SRC DST - that job has handled every frame
all_handled()
{
	[ "$("$1" handled "$2" "$3")" = "$FRAMES" ]
}

# Send from the peer and check that the job from the pair to the bus has
# handled every frame.
check_forwarding()
{
	gw add-job pair0 bus0
	check_err $? "cannot add the gateway job"
	box send can0 "$FRAMES"
	check_err $? "cannot send"
	busywait "$WAIT_MS" all_handled gw pair0 bus0
	check_err $? "$(gw handled pair0 bus0) of $FRAMES frames forwarded"
}

test_forward_same_index()
{
	local name="forward, peer and destination with the same index"

	RET=0

	if ! setup_topology 0; then
		log_test_skip "$name" "cannot create the interfaces"
		return
	fi
	[ "$(ifindex "$NS_GW" bus0)" = "$(ifindex "$NS_BOX" can0)" ]
	check_err $? "bus0 and the vxcan peer did not get the same index"
	check_forwarding

	log_test "$name"
}

test_forward_other_index()
{
	local name="forward, peer and destination with different indexes"

	RET=0

	if ! setup_topology 1; then
		log_test_skip "$name" "cannot create the interfaces"
		return
	fi
	[ "$(ifindex "$NS_GW" bus0)" != "$(ifindex "$NS_BOX" can0)" ]
	check_err $? "bus0 and the vxcan peer got the same index"
	check_forwarding

	log_test "$name"
}

test_no_return_to_sender()
{
	local name="no return to the sender"
	local returned
	local peer

	RET=0

	if [ "$(cat "$MAX_HOPS")" -lt 2 ]; then
		log_test_skip "$name" "can_gw max_hops < 2"
		return
	fi

	# The peer's index has to differ from bus0, or the frames are dropped
	# before they reach the bus, and from pair0, or the index the frames
	# carry is by chance the right one and they are not returned without
	# the fix either.
	if ! setup_topology 2; then
		log_test_skip "$name" "cannot create the interfaces"
		return
	fi
	peer=$(ifindex "$NS_BOX" can0)
	[ "$peer" != "$(ifindex "$NS_GW" bus0)" ] &&
		[ "$peer" != "$(ifindex "$NS_GW" pair0)" ]
	check_err $? "the vxcan peer shares its index with bus0 or pair0"

	# The echo makes the bus hand the frame to the job towards the pair.
	gw add-job bus0 pair0 && gw add-job pair0 bus0 echo
	check_err $? "cannot add the gateway jobs"

	returned=$(box send-count-rx can0 "$FRAMES" "$QUIET_MS")
	all_handled gw pair0 bus0
	check_err $? "$(gw handled pair0 bus0) of $FRAMES frames forwarded"
	[ "$returned" = 0 ]
	check_err $? "$returned of $FRAMES frames returned to their sender"

	log_test "$name"
}

# As many jobs in a row as a frame has hops, so that it enters the pair with
# all of them used: the job in the other namespace only routes it when the hops
# start from zero there.
test_fresh_hops_in_other_netns()
{
	local name="fresh hop counter in another namespace"
	local src=hop0
	local hops
	local i

	RET=0
	hops=$(cat "$MAX_HOPS")

	if ! { setup_ns NS_GW NS_BOX && add_vcan "$NS_GW" hop0 &&
	       add_pair "$NS_GW" pair0 "$NS_BOX" can0 &&
	       add_vcan "$NS_BOX" bus1; }; then
		log_test_skip "$name" "cannot create the interfaces"
		return
	fi

	# The echo makes each bus hand the frame to the next job.
	for ((i = 1; i < hops; i++)); do
		add_vcan "$NS_GW" "hop$i" && gw add-job "$src" "hop$i" echo
		check_err $? "cannot add the gateway job to hop$i"
		src=hop$i
	done
	gw add-job "$src" pair0 && box add-job can0 bus1
	check_err $? "cannot add the gateway jobs"

	gw send hop0 "$FRAMES"
	check_err $? "cannot send"
	busywait "$WAIT_MS" all_handled box can0 bus1
	check_err $? "$(box handled can0 bus1) of $FRAMES frames routed"

	log_test "$name"
}

# The frame has been deleted at the hop limit, or has passed it.
hop_limit_decided()
{
	[ "$(gw deleted endb enda)" -ge 1 ] ||
		[ "$(gw handled endb enda)" -ge "$(cat "$MAX_HOPS")" ]
}

# One job routes a frame from a bus to one end of a pair, a second one from
# the other end back to the first end. Every round uses a hop, so the second
# job handles the frame max_hops - 1 times and then deletes it.
test_hop_limit_in_one_netns()
{
	local name="hop limit over a pair in one namespace"
	local handled
	local hops

	RET=0
	hops=$(cat "$MAX_HOPS")

	if ! { setup_ns NS_GW && add_vcan "$NS_GW" bus0 &&
	       add_pair "$NS_GW" enda "$NS_GW" endb; }; then
		log_test_skip "$name" "cannot create the interfaces"
		return
	fi

	gw add-job bus0 enda && gw add-job endb enda
	check_err $? "cannot add the gateway jobs"
	gw send bus0 1
	check_err $? "cannot send"
	busywait "$WAIT_MS" hop_limit_decided

	# Without the fix the frame circulates until the pair goes down.
	ip -n "$NS_GW" link set dev enda down
	ip -n "$NS_GW" link set dev endb down

	handled=$(gw handled endb enda)
	[ "$handled" = "$((hops - 1))" ]
	check_err $? "frame routed $handled times, expected $((hops - 1))"
	[ "$(gw deleted endb enda)" = 1 ]
	check_err $? "frame not deleted at the hop limit"

	log_test "$name"
}

# Removing can-gw removes the jobs of every namespace. From here only the
# current namespace and the named ones can be looked at.
no_jobs_anywhere()
{
	local ns

	"$test_dir/test_vxcan_gw" no-jobs || return 1
	while IFS= read -r ns; do
		ns=${ns% (id: *)}
		ip netns exec "$ns" "$test_dir/test_vxcan_gw" no-jobs \
			</dev/null || return 1
	done < <(ip netns list)
}

# Leave can-gw as it was found. A job holds no reference to the module: jobs
# that another process adds between the check and the removal are lost.
cleanup()
{
	cleanup_all_ns
	case "$GW_MODULE" in
	loaded)
		no_jobs_anywhere && modprobe -q -r can-gw
		;;
	reloaded)
		if [ ! -d /sys/module/can_gw ] ||
		   { no_jobs_anywhere && modprobe -q -r can-gw; }; then
			modprobe -q can-gw
		fi
		;;
	esac
}

"$test_dir/test_vxcan_gw" check-raw || exit

# rtnetlink does not load can-gw on demand, and max_hops can only be set when
# the module is loaded. test_no_return_to_sender needs two hops: load the
# module with them, or load it again when another test left it with the
# default of one hop and no job is in use.
GW_MODULE=kept
trap cleanup EXIT

if [ ! -d /sys/module/can_gw ]; then
	GW_MODULE=loaded
	modprobe -q can-gw max_hops=2 2>/dev/null || GW_MODULE=kept
elif [ "$(cat "$MAX_HOPS")" -lt 2 ] && no_jobs_anywhere; then
	GW_MODULE=reloaded
	if modprobe -q -r can-gw 2>/dev/null; then
		modprobe -q can-gw max_hops=2
	else
		GW_MODULE=kept
	fi
fi
if [ ! -r "$MAX_HOPS" ]; then
	echo "SKIP: no CAN gateway (CONFIG_CAN_GW)"
	exit "$ksft_skip"
fi

tests_run

exit "$EXIT_STATUS"
