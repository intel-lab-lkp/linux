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
# namespace over a vxcan pair, the index has to become the one of the end it
# arrives on and the hops have to start from zero. When both ends of the pair
# are in one namespace, both have to stay as they are:
#
# - a frame must not be dropped because the index of the interface it was sent
#   on happens to equal the index of the job's destination device
# - a frame that is echoed on the destination must not be routed back to the
#   vxcan pair it came from
# - the hops a frame has used in one namespace must not count in the next one
# - a frame that is sent on one end of a vxcan pair in one namespace must not
#   be routed back to that end by a job from the other end
# - a frame that jobs route in a circle over a vxcan pair in one namespace
#   must be stopped by the hop limit

# shellcheck disable=SC2034 # used by tests_run in lib.sh
ALL_TESTS="
	test_forward_same_index
	test_forward_other_index
	test_no_return_to_sender
	test_fresh_hops_in_other_netns
	test_no_return_in_one_netns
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

# add_pair NS NAME PEER_NS PEER_NAME - fails when the pair cannot be created,
# which skips the test. A pair that exists has to come up, or the test fails.
# The end that is set up first only transmits once the link watch has seen
# the carrier, so wait for it.
add_pair()
{
	ip -n "$1" link add name "$2" type vxcan peer name "$4" netns "$3" ||
		return
	ip -n "$1" link set dev "$2" up && ip -n "$3" link set dev "$4" up
	check_err $? "cannot set up the vxcan pair"
	busywait "$WAIT_MS" link_up "$1" "$2"
	check_err $? "$2 has no carrier"
	return 0
}

# setup_topology FILLERS - a virtual bus and one end of a vxcan pair in one
# namespace, the peer in another. Both namespaces are new, so the bus and the
# peer get the same index, unless FILLERS interfaces are created in the peer's
# namespace first.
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

	# The peer's index has to differ from bus0 and bus1, or the frames are
	# dropped on their way to these, and from pair0, or the index the
	# frames carry is by chance the right one and they are not returned
	# without the fix either.
	if ! { setup_topology 3 && add_vcan "$NS_GW" bus1; }; then
		log_test_skip "$name" "cannot create the interfaces"
		return
	fi
	peer=$(ifindex "$NS_BOX" can0)
	[ "$peer" != "$(ifindex "$NS_GW" bus0)" ] &&
		[ "$peer" != "$(ifindex "$NS_GW" pair0)" ] &&
		[ "$peer" != "$(ifindex "$NS_GW" bus1)" ]
	check_err $? "the vxcan peer shares its index with bus0, pair0 or bus1"

	# The echo makes bus0 hand the frame to the jobs from bus0. The one to
	# bus1 shows that it does, the one to the pair must not route it.
	gw add-job bus0 pair0 && gw add-job bus0 bus1 &&
		gw add-job pair0 bus0 echo
	check_err $? "cannot add the gateway jobs"

	returned=$(box send-count-rx can0 "$FRAMES" "$QUIET_MS")
	check_err $? "cannot send or count the frames"
	all_handled gw pair0 bus0
	check_err $? "$(gw handled pair0 bus0) of $FRAMES frames forwarded"
	all_handled gw bus0 bus1
	check_err $? "$(gw handled bus0 bus1) of $FRAMES frames echoed on bus0"
	[ "$returned" = 0 ]
	check_err $? "$returned of $FRAMES frames returned to their sender"
	[ "$(gw handled bus0 pair0)" = 0 ]
	check_err $? "$(gw handled bus0 pair0) of $FRAMES frames routed back"

	log_test "$name"
}

# As many jobs in a row as a frame has hops, so that it enters the pair with
# all of them used: the job in the other namespace only routes it when the
# used hops do not count there.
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

# A frame that a socket sends on one end of a pair keeps the index of that
# end, so the job from the other end must not route it back. The job to the
# bus shows that the frame arrives. It is added first: the job that is added
# last sees a frame first, so its counter is final when the bus has all frames.
test_no_return_in_one_netns()
{
	local name="no return to the sender in one namespace"

	RET=0

	if ! { setup_ns NS_GW && add_vcan "$NS_GW" bus0 &&
	       add_pair "$NS_GW" enda "$NS_GW" endb; }; then
		log_test_skip "$name" "cannot create the interfaces"
		return
	fi

	gw add-job endb bus0 && gw add-job endb enda
	check_err $? "cannot add the gateway jobs"
	gw send enda "$FRAMES"
	check_err $? "cannot send"
	busywait "$WAIT_MS" all_handled gw endb bus0

	# A frame that is routed back could circulate.
	ip -n "$NS_GW" link set dev enda down
	ip -n "$NS_GW" link set dev endb down

	[ "$(gw handled endb enda)" = 0 ]
	check_err $? "$(gw handled endb enda) frames routed back to the sender"
	all_handled gw endb bus0
	check_err $? "$(gw handled endb bus0) of $FRAMES frames routed to bus0"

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
	local list
	local ns

	"$test_dir/test_vxcan_gw" no-jobs || return 1
	list=$(ip netns list) || return 1
	while IFS= read -r ns; do
		[ -n "$ns" ] || continue
		ns=${ns% (id: *)}
		ip netns exec "$ns" "$test_dir/test_vxcan_gw" no-jobs \
			</dev/null || return 1
	done <<< "$list"
}

# Leave can-gw as it was found. A job holds no reference to the module: jobs
# that another process adds between the check and the removal are lost.
cleanup()
{
	# The timeout of the selftest runner sends SIGTERM more than once: a
	# second one must not end the cleanup.
	trap '' HUP INT TERM

	# These two are all that is left: setup_ns removes the namespaces of
	# the test before. It only notes a namespace once it is set up
	# completely, so they are named here.
	cleanup_ns "$NS_GW" "$NS_BOX"
	case "$GW_MODULE" in
	loaded)
		no_jobs_anywhere && modprobe -q -r can-gw
		[ ! -d /sys/module/can_gw ] ||
			echo "WARNING: can_gw stays loaded, a job is in use"
		;;
	reloaded)
		if [ ! -d /sys/module/can_gw ] ||
		   { no_jobs_anywhere && modprobe -q -r can-gw; }; then
			modprobe -q can-gw max_hops=1
		fi
		[ "$(cat "$MAX_HOPS" 2>/dev/null)" = 1 ] ||
			echo "WARNING: can_gw is not back at max_hops=1"
		;;
	esac
}

# can-gw and its max_hops parameter are global: do not run in parallel with
# other tests, as 'run_kselftest.sh -n' does with each test in its own netns.
# The name of that netns can already be gone, so compare the netns itself.
if ! [ /proc/self/ns/net -ef /proc/1/ns/net ]; then
	echo "SKIP: needs root and the netns of init (not run_kselftest.sh -n)"
	exit "$ksft_skip"
fi

"$test_dir/test_vxcan_gw" check-raw || exit

# rtnetlink does not load can-gw on demand, and max_hops can only be set when
# the module is loaded. test_no_return_to_sender needs two hops: load the
# module with them, or load it again when another test left it with the
# default of one hop and no job is in use.
GW_MODULE=kept
NS_GW=
NS_BOX=
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

if [ ! -d /sys/module/can_gw ]; then
	GW_MODULE=loaded
	modprobe -q can-gw max_hops=2 2>/dev/null
	# not this test's module when the load failed or another process was
	# faster and loaded it with the default
	[ "$(cat "$MAX_HOPS" 2>/dev/null)" = 2 ] || GW_MODULE=kept
elif [ "$(cat "$MAX_HOPS")" -lt 2 ] && no_jobs_anywhere; then
	GW_MODULE=reloaded
	if modprobe -q -r can-gw 2>/dev/null; then
		modprobe -q can-gw max_hops=2 2>/dev/null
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
