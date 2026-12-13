#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Copyright (c) 2026 Vincent Jardin <vjardin@free.fr>, Free Mobile
#
# A bareudp device that is made in the netns "under" and lives in the netns
# "over" sends from "under". In "over", a tc tunnel_key action gives its
# packets an IPv6 remote. "under" goes first, then the action: the tunnel
# metadata of the action must not have kept a route of "under".

# shellcheck disable=SC2154
source lib.sh

PORT=6635
PACKETS=3
ROUNDS=3

tx_packets()
{
	ip netns exec "$over" cat /sys/class/net/bareudp0/statistics/tx_packets
}

setup()
{
	setup_ns under over || return

	ip -n "$under" link add d0 type dummy
	ip -n "$under" link set d0 up
	ip -n "$under" addr add 2001:db8:1::1/64 dev d0 nodad

	if ! ip -n "$under" link add bareudp0 type bareudp dstport "$PORT" \
			ethertype ip; then
		echo "SKIP: no bareudp device (kernel or iproute2)"
		return "$ksft_skip"
	fi
	ip -n "$under" link set bareudp0 netns "$over" || return
	ip -n "$over" link set bareudp0 up

	ip -n "$over" link add t0 type dummy
	ip -n "$over" link set t0 up
	ip -n "$over" addr add 10.1.0.1/24 dev t0
	tc -n "$over" qdisc add dev t0 clsact
	tc -n "$over" filter add dev t0 egress protocol ip flower \
		action tunnel_key set src_ip 2001:db8:1::1 \
			dst_ip 2001:db8:1::2 id 1 \
		action mirred egress redirect dev bareudp0
}

## Main

require_command tc

trap cleanup_all_ns EXIT

setup
ret=$?
if (( ret == ksft_skip )); then
	exit "$ksft_skip"
elif (( ret )); then
	echo "FAIL: the setup of the test failed"
	exit "$ksft_fail"
fi

RET=0

ip netns exec "$over" ping -q -c "$PACKETS" -i 0.2 -W 1 10.1.0.2 > /dev/null
(( $(tx_packets) >= PACKETS ))
check_err $? "the tunnel does not send"

cleanup_ns "$under"
busywait "$BUSYWAIT_TIMEOUT" bash -c \
	"! ip -n $over link show dev bareudp0 > /dev/null 2>&1"
check_err $? "the device outlives its link netns"

for ((i = 0; i < ROUNDS; i++)); do
	setup_ns tmp || break
	cleanup_ns "$tmp"
	sleep 2
done

tc -n "$over" filter del dev t0 egress
check_err $? "the action is not deleted"
sleep 2

log_test "Tunnel metadata of a tc action after the link netns of its device"

exit "$EXIT_STATUS"
