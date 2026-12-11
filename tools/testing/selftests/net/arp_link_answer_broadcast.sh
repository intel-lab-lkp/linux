#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Test sysctl net.ipv4.conf.*.arp_link_answer_broadcast.
#
# Two namespaces are connected by a veth pair. The device under test (DUT)
# has a link-local address (169.254.0.0/16, scope link) and a global address
# on the veth. The peer sends ARP requests for each of them (triggered by a
# ping) and the destination MAC of the ARP reply is captured on the peer:
#
#   arp_link_answer_broadcast=0: replies are unicast to the requester
#   arp_link_answer_broadcast=1: the reply for the scope link address is
#                                sent to the broadcast address (RFC 3927
#                                section 2.5), the reply for the global
#                                address is still unicast
#   arp_link_answer_broadcast=2: the reply for the scope link address is
#                                sent both unicast and broadcast
#
# The peer must also take a broadcast reply to its own request as a
# confirmation of reachability: its neighbour entry for the DUT must be
# REACHABLE after the ping, not STALE/DELAY.

source lib.sh

ALL_TESTS="
	test_default_unicast
	test_enabled_link_broadcast
	test_enabled_global_unicast
	test_enabled_via_all
	test_bcast_reply_confirms_reachability
	test_both_unicast_and_broadcast
"

DUT_IF=veth-dut
PEER_IF=veth-peer
DUT_LL_ADDR=169.254.1.1
PEER_LL_ADDR=169.254.1.2
DUT_GL_ADDR=10.0.10.1
PEER_GL_ADDR=10.0.10.2
BCAST_MAC=ff:ff:ff:ff:ff:ff

TCPDUMP_OUT=
TCPDUMP_ERR=

cleanup()
{
	cleanup_all_ns
	rm -f "$TCPDUMP_OUT" "$TCPDUMP_ERR"
}

setup()
{
	setup_ns DUT_NS PEER_NS

	ip -n "$DUT_NS" link add name "$DUT_IF" type veth \
		peer name "$PEER_IF" netns "$PEER_NS"

	ip -n "$DUT_NS" addr add "$DUT_LL_ADDR"/16 dev "$DUT_IF" scope link
	ip -n "$DUT_NS" addr add "$DUT_GL_ADDR"/24 dev "$DUT_IF"
	ip -n "$PEER_NS" addr add "$PEER_LL_ADDR"/16 dev "$PEER_IF" scope link
	ip -n "$PEER_NS" addr add "$PEER_GL_ADDR"/24 dev "$PEER_IF"

	ip -n "$DUT_NS" link set dev "$DUT_IF" up
	ip -n "$PEER_NS" link set dev "$PEER_IF" up

	TCPDUMP_OUT=$(mktemp)
	TCPDUMP_ERR=$(mktemp)
}

dut_sysctl()
{
	ip netns exec "$DUT_NS" \
		sysctl -qw "net.ipv4.conf.$1.arp_link_answer_broadcast=$2"
	check_err $? "failed to set arp_link_answer_broadcast=$2 on $1"
}

# Make the peer resolve $1 and print the destination MAC of the first $2
# ARP replies it received from the DUT, one per line.
arp_reply_dst_macs()
{
	local addr=$1
	local count=$2
	local pid

	ip -n "$PEER_NS" neigh flush dev "$PEER_IF"
	ip -n "$DUT_NS" neigh flush dev "$DUT_IF"

	: > "$TCPDUMP_OUT"
	: > "$TCPDUMP_ERR"
	ip netns exec "$PEER_NS" tcpdump -nelt -c "$count" -i "$PEER_IF" \
		"arp and arp[7] == 2 and src host $addr" \
		> "$TCPDUMP_OUT" 2> "$TCPDUMP_ERR" &
	pid=$!

	if ! busywait "$BUSYWAIT_TIMEOUT" grep -q listening "$TCPDUMP_ERR"; then
		kill "$pid" 2>/dev/null
		return 1
	fi

	ip netns exec "$PEER_NS" ping -c 1 -W 1 "$addr" &> /dev/null

	if ! busywait "$BUSYWAIT_TIMEOUT" \
		bash -c "! kill -0 $pid 2>/dev/null"; then
		kill "$pid" 2>/dev/null
		return 1
	fi
	wait "$pid" 2>/dev/null

	# with -t: "<src mac> > <dst mac>, ethertype ARP ..."
	awk '{ sub(",", "", $3); print $3 }' "$TCPDUMP_OUT"
}

check_reply_dst()
{
	local addr=$1
	local expect=$2
	local peer_mac dst

	peer_mac=$(ip -n "$PEER_NS" link show dev "$PEER_IF" | \
		   awk '/link\/ether/ { print $2 }')

	dst=$(arp_reply_dst_macs "$addr" 1)
	check_err $? "no ARP reply captured for $addr"

	case "$expect" in
	broadcast)
		[[ "$dst" == "$BCAST_MAC" ]]
		check_err $? "ARP reply for $addr sent to $dst, expected broadcast"
		;;
	unicast)
		[[ "$dst" == "$peer_mac" ]]
		check_err $? "ARP reply for $addr sent to $dst, expected $peer_mac"
		;;
	esac
}

test_default_unicast()
{
	RET=0

	dut_sysctl "$DUT_IF" 0
	dut_sysctl all 0

	check_reply_dst "$DUT_LL_ADDR" unicast

	log_test "arp_link_answer_broadcast=0: link-local reply is unicast"
}

test_enabled_link_broadcast()
{
	RET=0

	dut_sysctl "$DUT_IF" 1
	dut_sysctl all 0

	check_reply_dst "$DUT_LL_ADDR" broadcast

	log_test "arp_link_answer_broadcast=1: link-local reply is broadcast"
}

test_enabled_global_unicast()
{
	RET=0

	dut_sysctl "$DUT_IF" 1
	dut_sysctl all 0

	check_reply_dst "$DUT_GL_ADDR" unicast

	log_test "arp_link_answer_broadcast=1: global address reply is unicast"
}

test_enabled_via_all()
{
	RET=0

	dut_sysctl "$DUT_IF" 0
	dut_sysctl all 1

	check_reply_dst "$DUT_LL_ADDR" broadcast

	log_test "arp_link_answer_broadcast=1 on all: link-local reply is broadcast"
}

test_bcast_reply_confirms_reachability()
{
	local state

	RET=0

	dut_sysctl "$DUT_IF" 1
	dut_sysctl all 0

	check_reply_dst "$DUT_LL_ADDR" broadcast

	# without confirmation the entry would be STALE, or DELAY once the
	# ping has used it
	state=$(ip -n "$PEER_NS" neigh show "$DUT_LL_ADDR" dev "$PEER_IF" | \
		awk '{ print $NF }')
	[[ "$state" == REACHABLE ]]
	check_err $? "neighbour $DUT_LL_ADDR is $state on the peer, expected REACHABLE"

	log_test "broadcast reply to our request confirms reachability"
}

test_both_unicast_and_broadcast()
{
	local peer_mac dsts expect

	RET=0

	dut_sysctl "$DUT_IF" 2
	dut_sysctl all 0

	peer_mac=$(ip -n "$PEER_NS" link show dev "$PEER_IF" | \
		   awk '/link\/ether/ { print $2 }')
	expect=$(printf '%s\n' "$BCAST_MAC" "$peer_mac" | sort | xargs)

	dsts=$(arp_reply_dst_macs "$DUT_LL_ADDR" 2)
	check_err $? "two ARP replies not captured for $DUT_LL_ADDR"
	dsts=$(echo "$dsts" | sort | xargs)

	[[ "$dsts" == "$expect" ]]
	check_err $? "ARP replies for $DUT_LL_ADDR sent to '$dsts', expected '$expect'"

	log_test "arp_link_answer_broadcast=2: link-local reply is unicast and broadcast"
}

require_command tcpdump

if [[ ! -e /proc/sys/net/ipv4/conf/all/arp_link_answer_broadcast ]]; then
	echo "SKIP: net.ipv4.conf.all.arp_link_answer_broadcast not available"
	exit "$ksft_skip"
fi

trap cleanup EXIT

setup

tests_run

exit "$EXIT_STATUS"
