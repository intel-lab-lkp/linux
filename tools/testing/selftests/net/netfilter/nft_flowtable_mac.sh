#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Both directions must use direct transmit. Otherwise a cached dst in
# the opposite direction can invalidate the flow on a route change.
#
# ns1:eth0 --- port1/br1 --- router --- br2/port2 --- eth0:ns2

source lib.sh

checktool "nft --version" "run test without nft"
checktool "socat -h" "run test without socat"
checktool "conntrack -V" "run test without conntrack"

old=02:00:00:10:00:01
new=02:00:00:10:00:02

setup_ns ns1 ns2 router || exit $?
trap cleanup_all_ns EXIT

skip()
{
	echo "SKIP: $*"
	exit "$ksft_skip"
}

setup_link()
{
	local ns=$1 i=$2 mac=$3

	ip link add "port$i" netns "$router" type veth peer name eth0 \
		netns "$ns" || skip "cannot create veth pair"
	ip -n "$ns" link set eth0 up
	ip -n "$ns" addr add "10.0.$i.2/24" dev eth0
	ip -n "$ns" route add default via "10.0.$i.1"
	ip -n "$router" link add "br$i" address "$mac" type bridge ||
		skip "cannot create bridge"
	ip -n "$router" link set "port$i" master "br$i"
	ip -n "$router" link set "port$i" up
	ip -n "$router" addr add "10.0.$i.1/24" dev "br$i"
	ip -n "$router" link set "br$i" up
}

offloaded()
{
	ip netns exec "$router" conntrack -L -p tcp --dport 12345 2>/dev/null |
		grep -q '\[OFFLOAD\]'
}

packets()
{
	ip netns exec "$ns1" nft list counter ip test "$1" |
		awk '/packets/ { print $2 }'
}

set -e
setup_link "$ns1" 1 "$old"
setup_link "$ns2" 2 02:00:00:20:00:01
ip netns exec "$router" sysctl -qw net.ipv4.ip_forward=1
ip netns exec "$ns1" ping -c 1 -W 2 10.0.2.2 >/dev/null

ip netns exec "$router" conntrack -L -p tcp --dport 12345 >/dev/null 2>&1 ||
	skip "cannot dump the conntrack table"

ip netns exec "$router" nft -f - <<RULES || skip "cannot set up flowtable"
table ip test {
	flowtable ft {
		hook ingress priority 0
		devices = { port1, port2 }
	}
	chain transit {
		type filter hook forward priority 0
		meta l4proto tcp flow add @ft
	}
}
RULES

ip netns exec "$ns1" nft -f - <<RULES || skip "cannot set up MAC counters"
table ip test {
	counter before {}
	counter after {}
	chain input {
		type filter hook input priority 0
		tcp dport 12345 ether saddr $old counter name before
		tcp dport 12345 ether saddr $new counter name after
	}
}
RULES

ip netns exec "$ns1" socat -u TCP4-LISTEN:12345 OPEN:/dev/null &
wait_local_port_listen "$ns1" 12345 tcp
ip netns exec "$ns2" sh -c '
	while printf "%4096s" x; do sleep 0.05; done
' | ip netns exec "$ns2" socat -u STDIN TCP4:10.0.1.2:12345 &

if ! slowwait 5 offloaded ||
   ! slowwait_for_counter 5 5 packets before >/dev/null; then
	echo "FAIL: no offloaded traffic with the initial source MAC"
	exit 1
fi

ip -n "$router" link set br1 address "$new"
ip -n "$ns1" neigh replace 10.0.1.1 lladdr "$new" nud permanent dev eth0

if ! slowwait_for_counter 5 5 packets after >/dev/null ||
   ! slowwait 5 offloaded; then
	echo "FAIL: no offloaded traffic with the new source MAC"
	exit 1
fi

last=$(packets before)
if ! slowwait_for_counter 5 5 packets after >/dev/null ||
   [ "$(packets before)" != "$last" ]; then
	echo "FAIL: stale source MAC after flow replacement"
	exit 1
fi
echo "PASS: offloaded TCP flow uses the new bridge source MAC"
