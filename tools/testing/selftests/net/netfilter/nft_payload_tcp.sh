#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# nft payload writes to the TCP header: writes which keep the data offset
# are applied, writes which change it are not.
#
# ns1 ---- nsr (forward chain, policy drop) ---- ns2

source lib.sh

checktool "nft --version" "run test without nft"
checktool "socat -V" "run test without socat"
checktool "ethtool --version" "run test without ethtool"

trap cleanup_all_ns EXIT

setup_ns ns1 ns2 nsr

ip link add veth0 netns "$ns1" type veth peer name veth0 netns "$nsr"
ip link add veth0 netns "$ns2" type veth peer name veth1 netns "$nsr"

ip -net "$ns1" addr add 10.0.1.99/24 dev veth0
ip -net "$ns2" addr add 10.0.2.99/24 dev veth0
ip -net "$nsr" addr add 10.0.1.1/24 dev veth0
ip -net "$nsr" addr add 10.0.2.1/24 dev veth1

# no checksum offload, so that nft has to update the checksum
for dev in "$ns1 veth0" "$ns2 veth0" "$nsr veth0" "$nsr veth1"; do
	read -r ns name <<< "$dev"
	ip -net "$ns" link set "$name" up
	ip netns exec "$ns" ethtool -K "$name" tx off > /dev/null
done

ip -net "$ns1" route add default via 10.0.1.1
ip -net "$ns2" route add default via 10.0.2.1
ip netns exec "$nsr" sysctl -q net.ipv4.ip_forward=1

# SYN with ECE and CWR set, and MSS as the only option (doff 6).  No ECN
# fallback: a retransmitted SYN without ECE and CWR would hide a bad checksum.
ip netns exec "$ns1" sysctl -q net.ipv4.tcp_ecn=1 net.ipv4.tcp_ecn_fallback=0 \
	net.ipv4.tcp_timestamps=0 net.ipv4.tcp_sack=0 \
	net.ipv4.tcp_window_scaling=0

ip netns exec "$ns2" socat -u TCP4-LISTEN:12345,fork,reuseaddr /dev/null 2> /dev/null &
wait_local_port_listen "$ns2" 12345 tcp

ret=0

# $1: netns, $2: counter which must have seen a packet
counted()
{
	ip netns exec "$1" nft list counter ip t "$2" | grep -q "packets [1-9]"
}

# $1: statement, $2: match which ns2 has to see, empty if the write is refused
check()
{
	local stmt="$1"
	local match="$2"
	local connected=false
	local passed=false
	local syn="tcp dport 12345 tcp flags & (syn|ack) == syn"

	ip netns exec "$nsr" nft -f - <<-EOF || exit 1
	flush ruleset
	table ip t {
		counter before {}
		counter after {}
		chain forward {
			type filter hook forward priority 0; policy drop;
			$syn counter name before $stmt counter name after accept
			tcp dport 12345 tcp flags & (syn|ack) != syn accept
			tcp sport 12345 accept
		}
	}
	EOF
	[ -z "$match" ] || ip netns exec "$ns2" nft -f - <<-EOF || exit 1
	flush ruleset
	table ip t {
		counter seen {}
		chain input {
			type filter hook input priority 0; policy accept;
			tcp dport 12345 $match counter name seen
		}
	}
	EOF

	ip netns exec "$ns1" socat -u /dev/null \
		TCP4:10.0.2.99:12345,connect-timeout=2 2> /dev/null && connected=true

	counted "$nsr" after && passed=true

	if [ -n "$match" ]; then
		if $passed && $connected && counted "$ns2" seen; then
			echo "PASS: applied: $stmt"
			return
		fi
		echo "FAIL: not applied: $stmt"
	else
		if counted "$nsr" before && ! $passed && ! $connected; then
			echo "PASS: refused: $stmt"
			return
		fi
		echo "FAIL: not refused: $stmt"
	fi
	ret=1
}

check "tcp flags set syn" "tcp flags == syn"
check "tcp reserved set 1" "tcp reserved 1"
check "tcp doff set 6" "tcp doff 6"
# covers doff from an odd offset, writes back what is there
check "@th,88,16 set 0x0060" "tcp doff 6"

check "tcp doff set 7" ""
check "@th,96,8 set 0x70" ""
check "@th,88,16 set 0x0070" ""

exit $ret
