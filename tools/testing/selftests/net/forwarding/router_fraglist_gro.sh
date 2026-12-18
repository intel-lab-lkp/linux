#!/bin/bash
# SPDX-License-Identifier: GPL-2.0

# Forward fraglist GRO packets and check the TTL or hop limit of every
# segment that leaves the router.
#
# With rx-gro-list on $rp1, GRO chains the packets of a flow into one
# SKB_GSO_FRAGLIST packet, and $rp2, without tx-gso-list, segments it again
# when the packet leaves. Every segment must leave with the TTL or hop limit
# that forwarding gave the packet.
#
# +--------------------+                     +----------------------+
# | H1                 |                     |                   H2 |
# |                    |                     |                      |
# |              $h1 + |                     | + $h2                |
# |     192.0.2.2/28 | |                     | | 198.51.100.2/28    |
# | 2001:db8:1::2/64 | |                     | | 2001:db8:2::2/64   |
# +------------------|-+                     +-|--------------------+
#                    |                         |
# +------------------|-------------------------|--------------------+
# | ROUTER           |                         |                    |
# |             $rp1 +                         + $rp2               |
# |     192.0.2.1/28                             198.51.100.1/28    |
# | 2001:db8:1::1/64                             2001:db8:2::1/64   |
# +-----------------------------------------------------------------+

ALL_TESTS="
	udp4_unicast
	udp6_unicast
	udp4_mcast
	udp6_mcast
	tcp4_unicast
	tcp6_unicast
"
NUM_NETIFS=4
source lib.sh
source tc_common.sh

require_command "$MCD"
require_command "$MC_CLI"
require_command socat
require_command dc

TTL=64
PORT=5000
PKTS=1000

h1_create()
{
	simple_if_init "$h1" 192.0.2.2/28 2001:db8:1::2/64
	defer simple_if_fini "$h1" 192.0.2.2/28 2001:db8:1::2/64

	ip -4 route add vrf "v$h1" 198.51.100.0/28 via 192.0.2.1
	ip -6 route add vrf "v$h1" 2001:db8:2::/64 via 2001:db8:1::1

	tc qdisc add dev "$h1" clsact
	defer tc qdisc del dev "$h1" clsact
}

h2_create()
{
	simple_if_init "$h2" 198.51.100.2/28 2001:db8:2::2/64
	defer simple_if_fini "$h2" 198.51.100.2/28 2001:db8:2::2/64

	ip -4 route add vrf "v$h2" 192.0.2.0/28 via 198.51.100.1
	ip -6 route add vrf "v$h2" 2001:db8:1::/64 via 2001:db8:2::1

	tc qdisc add dev "$h2" clsact
	defer tc qdisc del dev "$h2" clsact
}

router_create()
{
	ip link set dev "$rp1" up
	defer ip link set dev "$rp1" down
	ip link set dev "$rp2" up
	defer ip link set dev "$rp2" down

	ip address add 192.0.2.1/28 dev "$rp1"
	defer ip address del 192.0.2.1/28 dev "$rp1"
	ip address add 2001:db8:1::1/64 dev "$rp1" nodad
	defer ip address del 2001:db8:1::1/64 dev "$rp1"
	ip address add 198.51.100.1/28 dev "$rp2"
	defer ip address del 198.51.100.1/28 dev "$rp2"
	ip address add 2001:db8:2::1/64 dev "$rp2" nodad
	defer ip address del 2001:db8:2::1/64 dev "$rp2"

	# Chain the packets of a flow into one fraglist GRO packet. The flush
	# timeout keeps GRO from flushing after each NAPI poll, so packets
	# sent one at a time are chained as well.
	feature_set "$rp1" generic-receive-offload on
	feature_set "$rp1" rx-gro-list on
	flush_timeout_set "$rp1" 1000000

	# Segment the fraglist GRO packet in software on the way out.
	feature_set "$rp2" tx-gso-list off
}

# feature_set <dev> <feature> <on|off>: set it until the defer scope ends
feature_set()
{
	local dev=$1; shift
	local feature=$1; shift
	local val=$1; shift
	local orig

	orig=$(ethtool -k "$dev" | awk -v f="$feature:" '$1 == f { print $2 }')
	ethtool -K "$dev" "$feature" "$val"
	defer ethtool -K "$dev" "$feature" "$orig"
}

flush_timeout_set()
{
	local dev=$1; shift
	local val=$1; shift
	local orig

	orig=$(cat "/sys/class/net/$dev/gro_flush_timeout")
	echo "$val" > "/sys/class/net/$dev/gro_flush_timeout"
	defer eval "echo $orig > /sys/class/net/$dev/gro_flush_timeout"
}

setup_prepare()
{
	h1=${NETIFS[p1]}
	rp1=${NETIFS[p2]}

	rp2=${NETIFS[p3]}
	h2=${NETIFS[p4]}

	adf_mcd_start || exit "$EXIT_STATUS"

	vrf_prepare
	defer vrf_cleanup

	h1_create
	h2_create
	router_create

	forwarding_enable
	defer forwarding_restore
}

cleanup()
{
	pre_cleanup
	defer_scopes_cleanup
}

fwd_datagrams()
{
	local family=$1

	if [[ $family == 4 ]]; then
		awk '/^Ip: [0-9]/ { print $7 }' /proc/net/snmp
	else
		awk '$1 == "Ip6OutForwDatagrams" { print $2 }' /proc/net/snmp6
	fi
}

# fraglist_ttl_check <4|6> <udp|tcp> <destination> <description> <sender...>
fraglist_ttl_check()
{
	local family=$1; shift
	local l4=$1; shift
	local dip=$1; shift
	local desc=$1; shift
	local proto=ip
	local fwd good bad rev

	[[ $family == 6 ]] && proto=ipv6

	RET=0

	# Count the packets that reach H2 with the forwarded TTL (101) and
	# with any other TTL (102), and the packets of the reverse direction
	# that the router forwards to H1 (103).
	tc filter add dev "$h2" ingress protocol "$proto" pref 1 handle 101 \
		flower dst_ip "$dip" ip_proto "$l4" dst_port "$PORT" \
		ip_ttl $((TTL - 1)) action pass
	tc filter add dev "$h2" ingress protocol "$proto" pref 2 handle 102 \
		flower dst_ip "$dip" ip_proto "$l4" dst_port "$PORT" \
		action pass
	tc filter add dev "$h1" ingress protocol "$proto" pref 1 handle 103 \
		flower ip_proto "$l4" src_port "$PORT" action pass

	fwd=$(fwd_datagrams "$family")
	"$@"
	sleep 1
	fwd=$(($(fwd_datagrams "$family") - fwd))

	good=$(tc_rule_handle_stats_get "dev $h2 ingress" 101)
	bad=$(tc_rule_handle_stats_get "dev $h2 ingress" 102)
	rev=$(tc_rule_handle_stats_get "dev $h1 ingress" 103)

	((good + bad > 0))
	check_err $? "No packet was forwarded"
	((fwd - rev < good + bad))
	check_err $? "No fraglist GRO packet was forwarded"
	((bad == 0))
	check_err $? "$bad of $((good + bad)) segments kept their TTL"

	tc filter del dev "$h1" ingress protocol "$proto" pref 1 \
		handle 103 flower
	tc filter del dev "$h2" ingress protocol "$proto" pref 2 \
		handle 102 flower
	tc filter del dev "$h2" ingress protocol "$proto" pref 1 \
		handle 101 flower

	log_test "fraglist GRO forwarding: $desc"
}

# UDP header and 1000 bytes of payload, with the checksum over the IPv6
# pseudo header: GRO does not take an IPv6 UDP packet whose checksum is 0.
udp6_payload_get()
{
	local sip=$1; shift
	local dip=$1; shift
	local data udp len sudohdr checksum

	data=$(printf '00:%.0s' {1..1000})
	# Source port, destination port, length, checksum, data.
	udp="$(u16_to_bytes 4000):$(u16_to_bytes "$PORT"):$(u16_to_bytes 1008)"
	udp="$udp:CHECKSUM:$data"
	len=$(u16_to_bytes "$(payload_template_nbytes "$udp")")
	# Source, destination, upper-layer length, zero and next header.
	sudohdr="$(ipv6_to_bytes "$sip"):$(ipv6_to_bytes "$dip"):$len:00:11:"
	checksum=$(payload_template_calc_checksum "$sudohdr$udp")

	payload_template_expand_checksum "${udp%:}" "$checksum"
}

mz_udp()
{
	local family=$1; shift
	local dmac=$1; shift
	local sip=$1; shift
	local dip=$1; shift
	local payload

	if [[ $family == 4 ]]; then
		$MZ "$h1" -c "$PKTS" -d 0 -p 1000 -a own -b "$dmac" \
			-A "$sip" -B "$dip" \
			-t udp "ttl=$TTL,sp=4000,dp=$PORT" -q
	else
		payload=$(udp6_payload_get "$sip" "$dip")
		$MZ -6 "$h1" -c "$PKTS" -d 0 -a own -b "$dmac" \
			-A "$sip" -B "$dip" \
			-t ip "hop=$TTL,next=17,p=$payload" -q
	fi
}

udp4_unicast()
{
	fraglist_ttl_check 4 udp 198.51.100.2 "UDP IPv4 unicast" \
		mz_udp 4 "$(mac_get "$rp1")" 192.0.2.2 198.51.100.2
}

udp6_unicast()
{
	fraglist_ttl_check 6 udp 2001:db8:2::2 "UDP IPv6 unicast" \
		mz_udp 6 "$(mac_get "$rp1")" 2001:db8:1::2 2001:db8:2::2
}

udp4_mcast()
{
	mc_cli add "$rp1" 192.0.2.2 225.1.2.3 "$rp2"
	fraglist_ttl_check 4 udp 225.1.2.3 "UDP IPv4 multicast" \
		mz_udp 4 01:00:5e:01:02:03 192.0.2.2 225.1.2.3
	mc_cli remove "$rp1" 192.0.2.2 225.1.2.3 "$rp2"
}

udp6_mcast()
{
	mc_cli add "$rp1" 2001:db8:1::2 ff0e::3 "$rp2"
	fraglist_ttl_check 6 udp ff0e::3 "UDP IPv6 multicast" \
		mz_udp 6 33:33:00:00:00:03 2001:db8:1::2 ff0e::3
	mc_cli remove "$rp1" 2001:db8:1::2 ff0e::3 "$rp2"
}

tcp_listening()
{
	ss -Hltn "sport = :$PORT" | grep -q LISTEN
}

tcp_stream()
{
	local family=$1; shift
	local dip=$1; shift
	local listen=TCP4-LISTEN connect="TCP4:$dip:$PORT"
	local pid

	if [[ $family == 6 ]]; then
		listen=TCP6-LISTEN
		connect="TCP6:[$dip]:$PORT"
	fi

	ip vrf exec "v$h2" socat -u "$listen:$PORT,reuseaddr" OPEN:/dev/null &
	pid=$!
	if ! busywait "$BUSYWAIT_TIMEOUT" tcp_listening; then
		kill_process "$pid"
		return 1
	fi
	# The segments of H1's GSO packets reach the router back to back.
	if ! head -c 4000000 /dev/zero | \
	     ip vrf exec "v$h1" socat -u STDIN "$connect"; then
		kill_process "$pid"
		return 1
	fi
	wait "$pid"
}

tcp4_unicast()
{
	feature_set "$h1" tcp-segmentation-offload off
	fraglist_ttl_check 4 tcp 198.51.100.2 "TCP IPv4 unicast" \
		tcp_stream 4 198.51.100.2
}

tcp6_unicast()
{
	feature_set "$h1" tcp-segmentation-offload off
	fraglist_ttl_check 6 tcp 2001:db8:2::2 "TCP IPv6 unicast" \
		tcp_stream 6 2001:db8:2::2
}

trap cleanup EXIT

setup_prepare
setup_wait

tests_run

exit "$EXIT_STATUS"
