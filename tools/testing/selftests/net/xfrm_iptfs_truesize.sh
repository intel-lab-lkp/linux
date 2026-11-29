#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# shellcheck disable=SC2154 # variables assigned by setup_ns
#
# IP-TFS (RFC 9347) inner packets that share the page fragments of the outer
# packet. c sends through s, the remote IP-TFS peer, which only sends packets
# over its link to w; a tap device on g receives every frame that arrives on
# w, as tun builds skbs with a page fragment head, like many NIC drivers do.
# IP-TFS did not charge the shared fragments to the inner packets' truesize:
#   frags  c sends 3000-byte IPv6 and 3500-byte IPv4 datagrams, which it
#          fragments. Reassembling them on g warned in skb_try_coalesce().
#   queue  c sends 1472-byte datagrams, which IP-TFS splits across outer
#          packets, to a socket on g that does not read them. It was charged
#          less than the bytes it held.
# xfrm_iptfs_truesize adds the SAs, as ip(8) cannot configure IP-TFS yet, and
# sends and counts the datagrams.

source lib.sh

ret=$ksft_pass

sa()
{
	local ns=$1

	shift
	ip netns exec "$ns" ./xfrm_iptfs_truesize "$@" || exit
}

# c --- s --- w, and g's tap t0 gets every frame that arrives on w0
setup()
{
	setup_ns c s w g || exit "$ksft_skip"
	ip link add c0 netns "$c" type veth peer name s1 netns "$s"
	ip link add s0 netns "$s" type veth peer name w0 netns "$w"
	ip -n "$c" addr add 192.0.2.1/24 dev c0
	ip -n "$c" addr add 2001:db8:c::1/64 dev c0 nodad
	ip -n "$s" addr add 192.0.2.2/24 dev s1
	ip -n "$s" addr add 2001:db8:c::2/64 dev s1 nodad
	ip -n "$s" addr add 198.51.100.1/24 dev s0
	ip -n "$s" addr add 2001:db8::1/64 dev s0 nodad
	ip -n "$c" link set c0 up
	ip -n "$s" link set s1 up
	ip -n "$s" link set s0 up
	ip -n "$w" link set w0 up
	ip -n "$c" route add default via 192.0.2.2
	ip -n "$c" -6 route add default via 2001:db8:c::2
	ip netns exec "$s" sysctl -qw net.ipv4.ip_forward=1
	ip netns exec "$s" sysctl -qw net.ipv6.conf.all.forwarding=1
	ip netns exec "$g" ./xfrm_iptfs_truesize wire "/run/netns/$w" w0 t0 &
	wpid=$!
	slowwait 5 ip -n "$g" link show t0 > /dev/null || exit "$ksft_skip"
	ip -n "$g" link set t0 address 02:00:00:00:00:02 up
	ip -n "$g" addr add 198.51.100.2/24 dev t0
	ip -n "$g" addr add 2001:db8::2/64 dev t0 nodad
	ip -n "$s" neigh add 198.51.100.2 lladdr 02:00:00:00:00:02 dev s0
	ip -n "$s" neigh add 2001:db8::2 lladdr 02:00:00:00:00:02 dev s0
	# wait until c0 and s0 can send, so that no early packet is lost
	slowwait 5 sh -c "! tc -n $c qdisc show dev c0 | grep -q noop"
	slowwait 5 sh -c "! tc -n $s qdisc show dev s0 | grep -q noop"
	sa "$g" in 198.51.100.1 198.51.100.2
	sa "$s" out 198.51.100.1 198.51.100.2
	sa "$g" in 2001:db8::1 2001:db8::2
	sa "$s" out 2001:db8::1 2001:db8::2
}

# start <cmd...>: run the helper on g in the background
start()
{
	ip netns exec "$g" ./xfrm_iptfs_truesize "$@" &
	rpid=$!
	slowwait 5 sh -c "ip netns exec $g ss -Hlun 'sport = :5000' | grep -q ."
}

# result <name> <status>
result()
{
	if [ "$2" = 0 ]; then
		echo "PASS: $1"
	else
		echo "FAIL: $1"
		ret=$ksft_fail
	fi
	cleanup
}

cleanup()
{
	[ -n "${wpid:-}" ] && kill "$wpid"
	wpid=
	cleanup_all_ns
}

warnings()
{
	dmesg | grep -c 'WARNING:.*skb_try_coalesce'
}

# This counts the datagrams that g reassembled; whether they arrive intact is
# for other tests.
test_frags()
{
	local before n

	before=$(warnings)
	setup
	ip netns exec "$c" ./xfrm_iptfs_truesize send 2001:db8::2 50 3000
	ip netns exec "$c" ./xfrm_iptfs_truesize send 198.51.100.2 50 3500
	sleep 1
	n=$(ip netns exec "$g" nstat -az IpReasmOKs Ip6ReasmOKs |
	    awk '/ReasmOKs/ { n += $2 } END { print n + 0 }')
	echo "g reassembled $n of 100 datagrams"
	if [ "$(warnings)" != "$before" ]; then
		echo "skb_try_coalesce() warned"
		n=0
	fi
	[ "$n" = 100 ]
	result frags $?
}

test_queue()
{
	setup
	start queue
	ip netns exec "$c" ./xfrm_iptfs_truesize send 198.51.100.2 2000 1472
	wait "$rpid"
	result queue $?
}

trap cleanup EXIT

test_frags
test_queue

exit "$ret"
