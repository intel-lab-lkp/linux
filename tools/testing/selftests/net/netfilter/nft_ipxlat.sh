#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# IPXLAT nftables object selftests
#
# Copyright (C) 2026- Mandelbit SRL
# Copyright (C) 2026- Daniel Gröber <dxld@darkboxed.org>
#
# Author:	Ralf Lici <ralf@mandelbit.com>
#
# Three independent topologies:
#
#   SIIT
#                  siit_ns4          siit_nsx         siit_ns6
#                 +--------+     +-------------+     +--------+
#                 |     v4 +-----+ x4       x6 +-----+ v6     |
#                 +--------+     +-------------+     +--------+
#
#   siit_ns4  v4  198.51.100.2/24, default via 198.51.100.1
#   siit_nsx  x4  198.51.100.1/24
#             x6  2001:db8:100::c633:6401/64   (198.51.100.1 by pref64)
#             routes  192.0.2.0/24 dev x6
#                     2001:db8:200::/120 dev x4
#                     2001:db8:100::c000:222/128 dev x6 mtu 1280
#             siit0     pref64 2001:db8:100::/96
#                       eam 198.51.100.0/24 : 2001:db8:200::/120
#             siit_eam  eam 198.51.100.0/24 : 2001:db8:200::/120
#                       eam 192.0.2.0/24 : 2001:db8:400::/120
#                       eam 192.0.2.33/32 : 2001:db8:100::c000:221/128
#             pre  (dstnat + 10)  ip daddr 192.0.2.0/24        -> siit0
#                                 ip6 daddr 2001:db8:200::/120 -> siit0
#             post (srcnat + 10)  same two rules, local_out counter on IPv4
#   siit_ns6  v6  2001:db8:100::c000:221/64    (192.0.2.33)
#                 2001:db8:100::c000:222/128   (192.0.2.34, 1280-byte path)
#             route  2001:db8:200::/120 via 2001:db8:100::c633:6401
#
#   198.51.100.2 -> 192.0.2.33  is  2001:db8:200::2 -> 2001:db8:100::c000:221
#   -------------------------------------------------------------------------
#   CLAT (RFC 6877 with NAT44)
#                  clat_lan          clat_rtr         clat_net
#                 +--------+     +-------------+     +--------+
#                 |   eth0 +-----+ lan0   wan0 +-----+ eth0   |
#                 +--------+     +-------------+     +--------+
#
#   clat_lan  eth0  192.168.1.2/24, default via 192.168.1.1
#   clat_rtr  lan0  192.168.1.1/24
#             wan0  2001:db8:1::1/64
#                   2001:db8:1::c1a7/128     (CLAT address, deprecated)
#             routes  default dev wan0            (IPv4 to postrouting)
#                     2001:db8:64::/96 via 2001:db8:1::2
#             clat0   pref64 2001:db8:64::/96
#                     eam 192.0.0.2/32 : 2001:db8:1::c1a7/128
#             nat44  (srcnat)       LAN on wan0 -> snat to 192.0.0.2
#             xlat46 (srcnat + 10)  oifname wan0, IPv4 -> clat0, drop
#             xlat64 (dstnat + 10)  ip6 daddr 2001:db8:1::c1a7 -> clat0
#             forward  drop unless established/related or from lan0
#   clat_net  eth0  2001:db8:1::2/64
#                   2001:db8:64::c000:221/128   (stands in for 192.0.2.33)
#
#   192.168.1.2 -> 192.0.2.33
#     NAT44:  192.0.0.2 -> 192.0.2.33
#     CLAT:   2001:db8:1::c1a7 -> 2001:db8:64::c000:221
#   -------------------------------------------------------------------------
#   PLAT (NAPT66 + SIIT)
#                  plat_cli          plat_rtr         plat_srv
#                 +--------+     +-------------+     +--------+
#                 |   eth0 +-----+ lan0   wan0 +-----+ eth0   |
#                 +--------+     +-------------+     +--------+
#
#   plat_cli  eth0  2001:db8:2::2/64, default via 2001:db8:2::1
#   plat_rtr  lan0  2001:db8:2::1/64
#             wan0  203.0.113.1/24
#             route  2001:db8:64::/96 dev wan0      (IPv6 to postrouting)
#             plat0   pref64 2001:db8:64::/96
#                     eam 203.0.113.64/32 : 2001:db8:ffff::64/128
#             napt66 (srcnat)       to 2001:db8:64::/96 -> snat to
#                                   2001:db8:ffff::64
#             xlat64 (srcnat + 10)  IPv6 to 2001:db8:64::/96 -> plat0, drop
#             xlat46 (dstnat + 10)  ip daddr 203.0.113.64 -> plat0
#             forward  drop unless established/related or from lan0
#   plat_srv  eth0  203.0.113.2/24
#             route  203.0.113.64/32 via 203.0.113.1   (pool routed to PLAT)
#
#   2001:db8:2::2 -> 2001:db8:64::cb00:7102
#     NAPT66: 2001:db8:ffff::64 -> 2001:db8:64::cb00:7102
#     SIIT:   203.0.113.64 -> 203.0.113.2

set -o pipefail

TEST_DIR=$(dirname "$(readlink -e "${BASH_SOURCE[0]}")")
readonly TEST_DIR
source "$TEST_DIR/lib.sh"

readonly IPERF_PORT=5201
readonly UDP_PORT=5202

# SIIT: EAM maps 198.51.100.0/24 to 2001:db8:200::/120, everything else uses
# the RFC 6052 prefix 2001:db8:100::/96
readonly V4_XLAT=198.51.100.1
readonly V4_NEAR=198.51.100.2
readonly V4_REMOTE_PREFIX=192.0.2.0/24
readonly V4_REMOTE=192.0.2.33
readonly V4_PMTU=192.0.2.34
readonly V6_RFC6052_PREFIX=2001:db8:100::/96
readonly V6_XLAT=2001:db8:100::c633:6401
readonly V6_REMOTE=2001:db8:100::c000:221
readonly V6_PMTU=2001:db8:100::c000:222
readonly V6_EAM_PREFIX=2001:db8:200::/120
readonly V6_EAM_NEAR=2001:db8:200::2

# CLAT (RFC 6877 with NAT44): the LAN is masqueraded to CLAT_V4, which the EAM
# maps to the CLAT's dedicated IPv6 address
readonly CLAT_LAN_HOST=192.168.1.2
readonly CLAT_LAN_GW=192.168.1.1
readonly CLAT_V4=192.0.0.2
readonly CLAT_V6=2001:db8:1::c1a7
readonly CLAT_WAN=2001:db8:1::1
readonly CLAT_NET=2001:db8:1::2
readonly PLAT_PREFIX=2001:db8:64::/96
readonly CLAT_DST4=192.0.2.33
readonly CLAT_DST6=2001:db8:64::c000:221
readonly CLAT_SR_HOP=192.0.2.34

# PLAT (stateful NAT64 from NAPT66 plus SIIT): clients are NATed to
# PLAT_POOL6, which the EAM maps to the dedicated public PLAT_POOL4
readonly PLAT_CLI=2001:db8:2::2
readonly PLAT_LAN=2001:db8:2::1
readonly PLAT_WAN=203.0.113.1
readonly PLAT_POOL4=203.0.113.64
readonly PLAT_POOL6=2001:db8:ffff::64
readonly PLAT_SRV4=203.0.113.2
readonly PLAT_SRV6=2001:db8:64::cb00:7102
readonly PLAT_SRV6_NEXT=2001:db8:64::cb00:7103
readonly PLAT_LOOPBACK6=2001:db8:64::7f00:1
readonly PLAT_WAN6=2001:db8:64::cb00:7101
readonly PLAT_BCAST6=2001:db8:64::cb00:71ff

BG_PIDS=()
TMP_FILES=()

siit_ns4=
siit_nsx=
siit_ns6=
clat_lan=
clat_rtr=
clat_net=
plat_cli=
plat_rtr=
plat_srv=

cleanup()
{
	local file pid

	for pid in "${BG_PIDS[@]}"; do
		kill "$pid" 2>/dev/null || true
		wait "$pid" 2>/dev/null || true
	done
	for file in "${TMP_FILES[@]}"; do
		rm -f "$file"
	done
	cleanup_all_ns
}

# print the packet count of a named counter
counter_packets()
{
	local ns=$1
	local family=$2
	local table=$3
	local counter=$4

	ip netns exec "$ns" nft list counter "$family" "$table" "$counter" |
		awk '/packets/ { print $2; exit }'
}

counter_is()
{
	local expected=$5
	local packets

	packets=$(counter_packets "$1" "$2" "$3" "$4") || return 1
	((packets == expected))
}

counter_nonzero()
{
	local packets

	packets=$(counter_packets "$@") || return 1
	((packets > 0))
}

counter_zero()
{
	local packets

	packets=$(counter_packets "$@") || return 1
	((packets == 0))
}

listener_ready()
{
	local ns=$1
	local opts=$2
	local port=$3

	[[ -n $(ip netns exec "$ns" ss -H"$opts" "sport = :$port" \
		 2>/dev/null) ]]
}

# stop a receiver expected to get nothing, so it cannot answer for the
# listener of a later test on the same port
stop_receiver()
{
	kill "$1" 2>/dev/null
	wait "$1" 2>/dev/null
}

file_is_empty()
{
	[[ ! -s $1 ]]
}

# check that nft output lists the given number of EAMs
eams_listed()
{
	[[ $(grep -o "eam " <<<"$1" | wc -l) -eq $2 ]]
}

file_has_size()
{
	local file=$1
	local expected=$2

	[[ -f $file ]] && [[ $(stat -c %s "$file") -eq $expected ]]
}

tcp_retrans()
{
	ip netns exec "$1" nstat -az TcpRetransSegs |
		awk '/TcpRetransSegs/ { print $2 }'
}

# Count the packets of a protocol longer than the 1500-byte links as they
# enter the translator: only GSO aggregates are, so a test can show it really
# exercised them. The protocol is matched past extension headers, since
# ip6gre adds a Destination Options header by default.
aggregates_watch()
{
	local proto=$1

	ip netns exec "$siit_nsx" nft -f - <<EOF
table inet agg {
	counter agg4 { }
	counter agg6 { }

	chain pre {
		type filter hook prerouting priority raw; policy accept;
		meta nfproto ipv4 meta l4proto $proto meta length > 1500 \
			counter name "agg4"
		meta nfproto ipv6 meta l4proto $proto meta length > 1500 \
			counter name "agg6"
	}
}
EOF
}

aggregates_seen()
{
	counter_nonzero "$siit_nsx" inet agg agg4 &&
		counter_nonzero "$siit_nsx" inet agg agg6
}

tcp_retrans_is()
{
	[[ $(tcp_retrans "$1") -eq $2 ]]
}

tcp_csum_errors()
{
	ip netns exec "$1" nstat -az TcpInCsumErrors |
		awk '/TcpInCsumErrors/ { print $2 }'
}

# receive a UDP datagram of the given size from siit_ns4 on siit_ns6
udp_46_delivered()
{
	local payload_len=$1
	local sender_opts=$2
	local receiver_pid
	local output

	output=$(mktemp)
	TMP_FILES+=("$output")

	timeout 4 ip netns exec "$siit_ns6" socat -u \
		"UDP6-RECVFROM:$UDP_PORT,reuseaddr" "CREATE:$output" \
		>/dev/null 2>&1 &
	receiver_pid=$!
	BG_PIDS+=("$receiver_pid")
	slowwait 2 listener_ready "$siit_ns6" lun "$UDP_PORT" || return 1

	head -c "$payload_len" /dev/zero |
		ip netns exec "$siit_ns4" socat -u - \
		"UDP4-DATAGRAM:$V4_PMTU:$UDP_PORT,$sender_opts" || return 1

	slowwait 3 file_has_size "$output" "$payload_len"
}

# print "<packets> <bytes>" of a statistic of an object in siit_nsx
ipxlat_stat()
{
	local obj=$1
	local stat=$2

	ip netns exec "$siit_nsx" nft list ipxlat inet siit "$obj" |
		awk -v stat="$stat packets " 'index($0, stat) {
			print $(NF - 2), $NF
		}'
}

ipxlat_stat_is()
{
	[[ $(ipxlat_stat "$1" "$2") == "$3" ]]
}

ipxlat_stat_nonzero()
{
	local packets

	packets=$(ipxlat_stat "$@") || return 1
	((${packets% *} > 0))
}

plat_dropped()
{
	ip netns exec "$plat_rtr" nft list ipxlat inet plat plat0 |
		grep -Eq "dropped 6to4 packets [1-9]"
}

pmtu_is_1260()
{
	ip -n "$siit_ns4" route get "$V4_PMTU" |
		grep -Eq 'mtu[[:space:]]+1260'
}

veth_pair()
{
	local ns_a=$1
	local dev_a=$2
	local ns_b=$3
	local dev_b=$4

	ip link add "$dev_a" netns "$ns_a" type veth peer name "$dev_b" \
		netns "$ns_b"
	# the links come up with nothing to collide with, and DAD would
	# delay the first neighbor resolutions past the tests' timeouts
	ip netns exec "$ns_a" sysctl -qw "net.ipv6.conf.$dev_a.accept_dad=0"
	ip netns exec "$ns_b" sysctl -qw "net.ipv6.conf.$dev_b.accept_dad=0"
	ip -n "$ns_a" link set "$dev_a" up
	ip -n "$ns_b" link set "$dev_b" up
}

setup_siit()
{
	veth_pair "$siit_ns4" v4 "$siit_nsx" x4
	veth_pair "$siit_ns6" v6 "$siit_nsx" x6

	ip -n "$siit_ns4" addr add "$V4_NEAR/24" dev v4
	ip -n "$siit_ns4" route add default via "$V4_XLAT"

	ip -n "$siit_nsx" addr add "$V4_XLAT/24" dev x4
	ip -n "$siit_nsx" -6 addr add "$V6_XLAT/64" dev x6 nodad
	ip netns exec "$siit_nsx" sysctl -qw net.ipv4.ip_forward=1
	ip netns exec "$siit_nsx" sysctl -qw net.ipv6.conf.all.forwarding=1

	ip -n "$siit_ns6" -6 addr add "$V6_REMOTE/64" dev v6 nodad
	ip -n "$siit_ns6" -6 addr add "$V6_PMTU/128" dev v6 nodad
	ip -n "$siit_ns6" -6 route add "$V6_EAM_PREFIX" via "$V6_XLAT" \
		src "$V6_REMOTE"

	# Forwarded traffic is translated at prerouting and needs no route
	# into the other family. Locally originated traffic is routed first,
	# so these routes only make it reach postrouting.
	ip -n "$siit_nsx" route add "$V4_REMOTE_PREFIX" dev x6
	ip -n "$siit_nsx" -6 route add "$V6_EAM_PREFIX" dev x4
	ip -n "$siit_nsx" -6 route add "$V6_PMTU/128" dev x6 mtu 1280

	ip netns exec "$siit_nsx" nft -f - <<EOF
table inet siit {
	ipxlat siit0 {
		pref64 $V6_RFC6052_PREFIX
		eam 198.51.100.0/24 : $V6_EAM_PREFIX
	}

	# EAM-only equivalent of siit0 for the remote host. The entry for its
	# whole prefix points nowhere useful, so traffic to V4_REMOTE only
	# works if the longer /32 entry wins.
	ipxlat siit_eam {
		eam 198.51.100.0/24 : $V6_EAM_PREFIX
		eam $V4_REMOTE_PREFIX : 2001:db8:400::/120
		eam $V4_REMOTE/32 : $V6_REMOTE/128
	}

	counter local_out { }

	chain pre {
		type filter hook prerouting priority dstnat + 10; policy accept;
		ip daddr $V4_REMOTE_PREFIX ipxlat name "siit0"
		ip6 daddr $V6_EAM_PREFIX ipxlat name "siit0"
	}

	chain post {
		type filter hook postrouting priority srcnat + 10;
		policy accept;
		# only the translator's own IPv4 gets here, forwarded IPv4 was
		# translated at prerouting; test_siit_local_output checks it
		ip daddr $V4_REMOTE_PREFIX counter name "local_out" \
			ipxlat name "siit0"
		ip6 daddr $V6_EAM_PREFIX ipxlat name "siit0"
	}
}
EOF

	ip netns exec "$siit_ns4" nft -f - <<EOF
table ip t {
	counter frag_needed { }
	counter port_unreachable { }

	chain input {
		type filter hook input priority filter; policy accept;
		icmp type destination-unreachable icmp code frag-needed \
			counter name "frag_needed"
		icmp type destination-unreachable icmp code port-unreachable \
			counter name "port_unreachable"
	}
}
EOF

	ip netns exec "$siit_ns6" nft -f - <<EOF
table ip6 t {
	counter port_unreachable { }

	chain input {
		type filter hook input priority filter; policy accept;
		icmpv6 type destination-unreachable \
			icmpv6 code port-unreachable \
			counter name "port_unreachable"
	}
}
EOF
}

setup_clat()
{
	veth_pair "$clat_lan" eth0 "$clat_rtr" lan0
	veth_pair "$clat_net" eth0 "$clat_rtr" wan0

	ip -n "$clat_lan" addr add "$CLAT_LAN_HOST/24" dev eth0
	ip -n "$clat_lan" route add default via "$CLAT_LAN_GW"

	ip -n "$clat_rtr" addr add "$CLAT_LAN_GW/24" dev lan0
	ip -n "$clat_rtr" -6 addr add "$CLAT_WAN/64" dev wan0 nodad
	# the dedicated CLAT address answers Neighbor Discovery natively, and
	# deprecating it keeps native IPv6 from using it as a source
	ip -n "$clat_rtr" -6 addr add "$CLAT_V6/128" dev wan0 nodad \
		preferred_lft 0
	ip -n "$clat_rtr" -6 route add "$PLAT_PREFIX" via "$CLAT_NET"
	# IPv4 reaches the IPv6-only uplink, where postrouting translates it
	ip -n "$clat_rtr" route add default dev wan0
	ip netns exec "$clat_rtr" sysctl -qw net.ipv4.ip_forward=1
	# let IPv4 forward a loose source route so the translator rejects it
	ip netns exec "$clat_rtr" sysctl -qw \
		net.ipv4.conf.all.accept_source_route=1
	ip netns exec "$clat_rtr" sysctl -qw \
		net.ipv4.conf.lan0.accept_source_route=1

	ip netns exec "$clat_lan" nft -f - <<EOF
table ip t {
	counter sr_failed { }
	counter frag_needed { }

	chain input {
		type filter hook input priority filter; policy accept;
		icmp type destination-unreachable icmp code 5 \
			counter name "sr_failed"
		icmp type destination-unreachable icmp code frag-needed \
			counter name "frag_needed"
	}
}
EOF

	# the far side is a plain IPv6 host standing in for the translated
	# destination, so no PLAT is needed to exercise the CLAT
	ip -n "$clat_net" -6 addr add "$CLAT_NET/64" dev eth0 nodad
	ip -n "$clat_net" -6 addr add "$CLAT_DST6/128" dev eth0 nodad

	ip netns exec "$clat_rtr" nft -f - <<EOF
table inet clat {
	ipxlat clat0 {
		pref64 $PLAT_PREFIX
		eam $CLAT_V4/32 : $CLAT_V6/128
	}

	counter nat44 { }
	counter invalid { }

	chain nat44 {
		type nat hook postrouting priority srcnat; policy accept;
		oifname "wan0" ip saddr 192.168.1.0/24 counter name "nat44" \
			snat ip to $CLAT_V4
	}

	# at postrouting since we need SNAT before the translation
	chain xlat46 {
		type filter hook postrouting priority srcnat + 10;
		policy accept;
		oifname "wan0" meta nfproto ipv4 ipxlat name "clat0" drop
	}

	chain xlat64 {
		type filter hook prerouting priority dstnat + 10; policy accept;
		ip6 daddr $CLAT_V6 ipxlat name "clat0"
	}

	chain forward {
		type filter hook forward priority filter; policy drop;
		ct state established,related accept
		ct state invalid counter name "invalid" drop
		iifname "lan0" accept
	}
}
EOF
}

setup_plat()
{
	veth_pair "$plat_cli" eth0 "$plat_rtr" lan0
	veth_pair "$plat_srv" eth0 "$plat_rtr" wan0

	ip -n "$plat_cli" -6 addr add "$PLAT_CLI/64" dev eth0 nodad
	ip -n "$plat_cli" -6 route add default via "$PLAT_LAN"

	ip -n "$plat_rtr" -6 addr add "$PLAT_LAN/64" dev lan0 nodad
	ip -n "$plat_rtr" addr add "$PLAT_WAN/24" dev wan0
	# IPv6 for the PLAT prefix reaches postrouting, where it is translated
	ip -n "$plat_rtr" -6 route add "$PLAT_PREFIX" dev wan0
	ip netns exec "$plat_rtr" sysctl -qw net.ipv6.conf.all.forwarding=1

	ip -n "$plat_srv" addr add "$PLAT_SRV4/24" dev eth0
	# the pool is on this link but nobody answers ARP for it: the PLAT
	# translates it rather than owning it, so route it to the PLAT as an
	# upstream network would
	ip -n "$plat_srv" route add "$PLAT_POOL4/32" via "$PLAT_WAN"

	ip netns exec "$plat_cli" nft -f - <<EOF
table ip6 t {
	counter param_problem { }

	chain input {
		type filter hook input priority filter; policy accept;
		icmpv6 type parameter-problem counter name "param_problem"
	}
}
EOF

	ip netns exec "$plat_rtr" nft -f - <<EOF
table inet plat {
	ipxlat plat0 {
		pref64 $PLAT_PREFIX
		eam $PLAT_POOL4/32 : $PLAT_POOL6/128
	}

	counter napt66 { }
	counter invalid { }

	chain napt66 {
		type nat hook postrouting priority srcnat; policy accept;
		ip6 daddr $PLAT_PREFIX counter name "napt66" \
			snat ip6 to $PLAT_POOL6
	}

	chain xlat64 {
		type filter hook postrouting priority srcnat + 10;
		policy accept;
		meta nfproto ipv6 ip6 daddr $PLAT_PREFIX \
			ipxlat name "plat0" drop
	}

	chain xlat46 {
		type filter hook prerouting priority dstnat + 10; policy accept;
		ip daddr $PLAT_POOL4 ipxlat name "plat0"
	}

	chain forward {
		type filter hook forward priority filter; policy drop;
		ct state established,related accept
		ct state invalid counter name "invalid" drop
		iifname "lan0" accept
	}
}
EOF
}

# run a TCP transfer from client_ns to server_ns and wait for both ends
tcp_transfer()
{
	local server_ns=$1
	local client_ns=$2
	local dst=$3
	local server_pid

	timeout 10 ip netns exec "$server_ns" iperf3 -s -1 -p "$IPERF_PORT" \
		>/dev/null 2>&1 &
	server_pid=$!
	BG_PIDS+=("$server_pid")
	slowwait 2 listener_ready "$server_ns" ltn "$IPERF_PORT" || return 1

	timeout 10 ip netns exec "$client_ns" iperf3 -c "$dst" \
		-p "$IPERF_PORT" -n 256K >/dev/null 2>&1 || return 1
	wait "$server_pid"
}

test_siit_echo()
{
	RET=0
	ip netns exec "$siit_ns4" ping -c 1 -W 2 "$V4_REMOTE" >/dev/null 2>&1
	check_err $? "IPv4 echo was not translated at prerouting"
	ip netns exec "$siit_ns6" ping -6 -c 1 -W 2 "$V6_EAM_NEAR" \
		>/dev/null 2>&1
	check_err $? "IPv6 echo was not translated at prerouting"
	log_test "prerouting translation, both directions"
}

test_siit_tcp()
{
	RET=0
	tcp_transfer "$siit_ns4" "$siit_ns6" "$V6_EAM_NEAR"
	check_err $? "TCP 6 to 4 failed"
	tcp_transfer "$siit_ns6" "$siit_ns4" "$V4_REMOTE"
	check_err $? "TCP 4 to 6 failed"
	log_test "TCP translation, both directions"
}

test_siit_local_output()
{
	RET=0
	ip netns exec "$siit_nsx" ping -I "$V4_XLAT" -c 1 -W 2 \
		"$V4_REMOTE" >/dev/null 2>&1
	check_err $? "locally originated IPv4 echo failed"
	counter_nonzero "$siit_nsx" inet siit local_out
	check_err $? "local IPv4 traffic did not reach the postrouting rule"
	log_test "postrouting translation of local traffic"
}

test_siit_icmp_errors()
{
	RET=0
	printf x | ip netns exec "$siit_ns4" socat -u - \
		"UDP4-DATAGRAM:$V4_REMOTE:$UDP_PORT" >/dev/null 2>&1
	slowwait 3 counter_nonzero "$siit_ns4" ip t port_unreachable
	check_err $? "translated ICMPv4 Port Unreachable was not received"

	printf x | ip netns exec "$siit_ns6" socat -u - \
		"UDP6-DATAGRAM:[$V6_EAM_NEAR]:$UDP_PORT" >/dev/null 2>&1
	slowwait 3 counter_nonzero "$siit_ns6" ip6 t port_unreachable
	check_err $? "translated ICMPv6 Port Unreachable was not received"
	log_test "ICMP error translation, both directions"
}

# RFC 4884 extensions survive translation in both directions
test_siit_icmp_extensions()
{
	RET=0
	# the hosts append RFC 5837 interface information to their errors
	ip netns exec "$siit_ns4" sysctl -qw \
		net.ipv4.icmp_errors_extension_mask=1
	ip netns exec "$siit_ns6" sysctl -qw \
		net.ipv6.icmp.errors_extension_mask=1

	# a non-zero RFC 4884 length means the extension structure was kept
	ip netns exec "$siit_ns4" nft -f - <<EOF
add counter ip t unreach_ext
add rule ip t input icmp type destination-unreachable @th,40,8 != 0 \
	counter name "unreach_ext"
EOF
	ip netns exec "$siit_ns6" nft -f - <<EOF
add counter ip6 t unreach_ext
add rule ip6 t input icmpv6 type destination-unreachable @th,32,8 != 0 \
	counter name "unreach_ext"
EOF

	printf x | ip netns exec "$siit_ns4" socat -u - \
		"UDP4-DATAGRAM:$V4_REMOTE:$UDP_PORT" >/dev/null 2>&1
	slowwait 3 counter_nonzero "$siit_ns4" ip t unreach_ext
	check_err $? "translated ICMPv4 error lost its extensions"

	printf x | ip netns exec "$siit_ns6" socat -u - \
		"UDP6-DATAGRAM:[$V6_EAM_NEAR]:$UDP_PORT" >/dev/null 2>&1
	slowwait 3 counter_nonzero "$siit_ns6" ip6 t unreach_ext
	check_err $? "translated ICMPv6 error lost its extensions"

	ip netns exec "$siit_ns4" sysctl -qw \
		net.ipv4.icmp_errors_extension_mask=0
	ip netns exec "$siit_ns6" sysctl -qw \
		net.ipv6.icmp.errors_extension_mask=0
	log_test "ICMP error extensions, both directions"
}

test_siit_pmtu()
{
	RET=0
	ip netns exec "$siit_ns4" ping -M "do" -s 1300 -c 1 -W 1 \
		"$V4_PMTU" >/dev/null 2>&1 || true
	slowwait 3 counter_nonzero "$siit_ns4" ip t frag_needed
	check_err $? "translated Fragmentation Needed was not received"
	slowwait 3 pmtu_is_1260
	check_err $? "IPv4 PMTU was not updated to 1260"
	log_test "PMTU feedback from a locally generated Packet Too Big"
}

# GSO aggregates segmented in software must carry correct checksums
test_siit_gso()
{
	local before4 before6 after4 after6

	RET=0
	# Without transmit checksum offload, and therefore without TSO, the
	# translator's veths segment and checksum translated aggregates in
	# software, and the receivers verify every segment.
	ip netns exec "$siit_nsx" ethtool -K x4 tx off >/dev/null
	ip netns exec "$siit_nsx" ethtool -K x6 tx off >/dev/null
	aggregates_watch tcp
	before4=$(tcp_csum_errors "$siit_ns4")
	before6=$(tcp_csum_errors "$siit_ns6")

	tcp_transfer "$siit_ns4" "$siit_ns6" "$V6_EAM_NEAR"
	check_err $? "TCP 6 to 4 with software segmentation failed"
	tcp_transfer "$siit_ns6" "$siit_ns4" "$V4_REMOTE"
	check_err $? "TCP 4 to 6 with software segmentation failed"

	after4=$(tcp_csum_errors "$siit_ns4")
	check_err $((after4 != before4)) "IPv4 receiver saw bad TCP checksums"
	after6=$(tcp_csum_errors "$siit_ns6")
	check_err $((after6 != before6)) "IPv6 receiver saw bad TCP checksums"
	aggregates_seen
	check_err $? "the senders did not produce TCP aggregates"
	ip netns exec "$siit_nsx" nft delete table inet agg

	ip netns exec "$siit_nsx" ethtool -K x4 tx on tso on >/dev/null
	ip netns exec "$siit_nsx" ethtool -K x6 tx on tso on >/dev/null
	log_test "checksums of software-segmented translated aggregates"
}

# aggregates without a cross-family GSO mapping are translated per segment
test_siit_gso_segment()
{
	local name="translation of GRE aggregates one segment at a time"
	local retrans dropped4 dropped6

	RET=0
	# TCP over GRE reaches the translator as GRE GSO aggregates, which
	# only work across the family change once segmented. GRE is not
	# required by the netfilter selftest config, hence this test is
	# optional so if the kernel lacks it, it is reported as skipped without
	# turning the whole run into a skip.
	if ! ip -n "$siit_ns4" link add gre4 type gre \
		local "$V4_NEAR" remote "$V4_REMOTE" 2>/dev/null ||
	   ! ip -n "$siit_ns6" link add gre6 type ip6gre \
		local "$V6_REMOTE" remote "$V6_EAM_NEAR" 2>/dev/null; then
		ip -n "$siit_ns4" link del gre4 2>/dev/null
		log_test_result "$name" "" SKIP "GRE is not available"
		return
	fi
	ip -n "$siit_ns4" link set gre4 mtu 1400 up
	ip -n "$siit_ns6" link set gre6 mtu 1400 up
	ip -n "$siit_ns4" addr add 10.99.0.1/30 dev gre4
	ip -n "$siit_ns6" addr add 10.99.0.2/30 dev gre6

	aggregates_watch gre
	dropped4=$(ipxlat_stat siit0 "dropped 4to6")
	dropped6=$(ipxlat_stat siit0 "dropped 6to4")

	# TCP would recover from dropped aggregates by retransmitting, so each
	# transfer must also complete without loss, in both directions
	retrans=$(tcp_retrans "$siit_ns4")
	tcp_transfer "$siit_ns6" "$siit_ns4" 10.99.0.2
	check_err $? "TCP over GRE from IPv4 through the translator failed"
	tcp_retrans_is "$siit_ns4" "$retrans"
	check_err $? "GRE aggregates from IPv4 were lost"

	retrans=$(tcp_retrans "$siit_ns6")
	tcp_transfer "$siit_ns4" "$siit_ns6" 10.99.0.1
	check_err $? "TCP over GRE from IPv6 through the translator failed"
	tcp_retrans_is "$siit_ns6" "$retrans"
	check_err $? "GRE aggregates from IPv6 were lost"

	ipxlat_stat_is siit0 "dropped 4to6" "$dropped4" &&
		ipxlat_stat_is siit0 "dropped 6to4" "$dropped6"
	check_err $? "the translator dropped GRE segments"
	aggregates_seen
	check_err $? "the senders did not produce GRE aggregates"
	ip netns exec "$siit_nsx" nft delete table inet agg

	ip -n "$siit_ns4" link del gre4
	ip -n "$siit_ns6" link del gre6
	log_test "$name"
}

# a DF-clear checksumless UDP datagram survives IPv6 fragmentation
test_siit_zero_checksum()
{
	RET=0
	# SO_NO_CHECK sends a real zero checksum and PMTUDISC_DONT leaves DF
	# clear, so the 1280-byte route must fragment the translated datagram
	udp_46_delivered 1400 "so-no-check=1,ip-mtu-discover=0"
	check_err $? "translated checksumless UDP datagram was not delivered"
	log_test "UDP zero checksum and route-PMTU fragmentation"
}

# preserve fragmentation ownership across IPv6 conntrack defrag
test_siit_refragment()
{
	RET=0
	# IPv4 conntrack stays off on the translator, so the IPv4 fragments
	# reach the translator individually. IPv6 conntrack reassembles the
	# translated fragments and output must fragment again for the
	# 1280-byte route.
	ip netns exec "$siit_nsx" nft -f - <<EOF
table ip6 refrag {
	counter tracked_udp { }

	chain postrouting {
		type filter hook postrouting priority filter; policy accept;
		ip6 daddr $V6_PMTU ct state new,established \
			counter name "tracked_udp"
	}
}
EOF
	ip -n "$siit_ns4" link set v4 mtu 1400
	udp_46_delivered 1900 "ip-mtu-discover=0"
	check_err $? "reassembled IPv6 datagram was not delivered"
	ip -n "$siit_ns4" link set v4 mtu 1500

	counter_nonzero "$siit_nsx" ip6 refrag tracked_udp
	check_err $? "translated fragments did not reach IPv6 conntrack"
	ip netns exec "$siit_nsx" nft delete table ip6 refrag
	log_test "IPv6 conntrack defrag and route refragmentation"
}

# the object prints back as configured and is refused where it cannot work
test_object_rules()
{
	local ns=$siit_nsx
	local out eams i

	RET=0
	ip netns exec "$ns" nft list table inet siit |
		grep -q "pref64 2001:db8:100::/96"
	check_err $? "RFC 6052 prefix did not round-trip"
	ip netns exec "$ns" nft list table inet siit |
		grep -q "eam 198.51.100.0/24 : 2001:db8:200::/120"
	check_err $? "EAM did not round-trip"

	ip netns exec "$ns" nft add chain inet siit forward \
		'{ type filter hook forward priority 0; }'
	check_err $? "could not add a forward chain"
	ip netns exec "$ns" nft add rule inet siit forward \
		ipxlat name '"siit0"' 2>/dev/null
	check_fail $? "a forward hook rule was accepted"
	ip netns exec "$ns" nft add rule inet siit forward \
		ipxlat name ip daddr map "{ $V4_REMOTE : \"siit0\" }" \
		2>/dev/null
	check_fail $? "a forward hook objref map was accepted"
	ip netns exec "$ns" nft delete chain inet siit forward

	ip netns exec "$ns" nft add chain inet siit natpost \
		'{ type nat hook postrouting priority srcnat; }'
	check_err $? "could not add a nat chain"
	ip netns exec "$ns" nft add rule inet siit natpost \
		ipxlat name '"siit0"' 2>/dev/null
	check_fail $? "a nat chain rule was accepted"
	ip netns exec "$ns" nft delete chain inet siit natpost

	ip netns exec "$ns" nft add ipxlat inet siit bad \
		'{ pref64 2001:db8::/97; }' 2>/dev/null
	check_fail $? "an invalid RFC 6052 prefix length was accepted"
	out=$(ip netns exec "$ns" nft -f - 2>&1 <<EOF
add ipxlat inet siit bad {
	eam 10.0.0.0/24 : 2001:db8:a::/120
	eam 10.0.0.0/24 : 2001:db8:b::/120
}
EOF
)
	grep -q "File exists" <<<"$out"
	check_err $? "duplicate EAM IPv4 prefixes were not refused"
	ip netns exec "$ns" nft add ipxlat inet siit bad '{ }' 2>/dev/null
	check_fail $? "an object without any mapping was accepted"

	ip netns exec "$ns" nft list ipxlat inet siit siit_eam |
		grep -cE "^[[:space:]]+eam " | grep -qx 3
	check_err $? "not every EAM of an EAM-only object was listed"

	# the largest object fits in the single netlink message of
	# notifications and of single-object requests
	eams=""
	for i in $(seq 0 47); do
		eams+="eam 10.0.$i.0/24 : 2001:db8:a:$i::/120; "
	done
	out=$(ip netns exec "$ns" nft -e add ipxlat inet siit big "{ $eams}")
	eams_listed "$out" 48
	check_err $? "the notification of a full object was incomplete"
	out=$(ip netns exec "$ns" nft list ipxlat inet siit big)
	eams_listed "$out" 48
	check_err $? "a full object was not listed"
	out=$(ip netns exec "$ns" nft reset ipxlat inet siit big)
	eams_listed "$out" 48
	check_err $? "a full object was not reset"
	ip netns exec "$ns" nft add ipxlat inet siit bad \
		"{ $eams eam 10.1.0.0/24 : 2001:db8:b::/120; }" 2>/dev/null
	check_fail $? "an object with too many EAMs was accepted"
	ip netns exec "$ns" nft delete ipxlat inet siit big
	ip netns exec "$ns" nft list ipxlat inet siit siit_eam |
		grep -q pref64
	check_fail $? "an EAM-only object was listed with a pref64"
	log_test "object listing and rule validation"
}

# an existing object is updated in place while rules keep referencing it
test_object_update()
{
	local base="pref64 $V6_RFC6052_PREFIX"
	local ns=$siit_nsx

	base+="; eam 198.51.100.0/24 : $V6_EAM_PREFIX"

	RET=0
	ip netns exec "$ns" nft add ipxlat inet siit siit0 \
		"{ $base; eam 203.0.113.0/24 : 2001:db8:300::/120; }"
	check_err $? "could not update the object in place"
	ip netns exec "$ns" nft list ipxlat inet siit siit0 |
		grep -q "eam 203.0.113.0/24"
	check_err $? "the update was not applied"

	ip netns exec "$siit_ns4" ping -c 1 -W 2 "$V4_REMOTE" >/dev/null 2>&1
	check_err $? "IPv4 echo failed with the updated object"
	ip netns exec "$siit_ns6" ping -6 -c 1 -W 2 "$V6_EAM_NEAR" \
		>/dev/null 2>&1
	check_err $? "IPv6 echo failed with the updated object"

	ip netns exec "$ns" nft create ipxlat inet siit siit0 "{ $base; }" \
		2>/dev/null
	check_fail $? "an existing object was created again"

	ip netns exec "$ns" nft add ipxlat inet siit siit0 "{ $base; }"
	ip netns exec "$ns" nft list ipxlat inet siit siit0 |
		grep -q "eam 203.0.113.0/24"
	check_fail $? "an update kept a mapping it no longer lists"
	log_test "in-place object update"
}

# translate with EAMs only, relying on longest prefix match
test_eam_only()
{
	RET=0
	ip netns exec "$siit_nsx" nft -f - <<EOF
flush chain inet siit pre
add rule inet siit pre ip daddr $V4_REMOTE_PREFIX ipxlat name "siit_eam"
add rule inet siit pre ip6 daddr $V6_EAM_PREFIX ipxlat name "siit_eam"
EOF
	check_err $? "could not switch to the EAM-only object"

	ip netns exec "$siit_ns4" ping -c 1 -W 2 "$V4_REMOTE" >/dev/null 2>&1
	check_err $? "IPv4 echo did not use the longest matching EAM"
	ip netns exec "$siit_ns6" ping -6 -c 1 -W 2 "$V6_EAM_NEAR" \
		>/dev/null 2>&1
	check_err $? "IPv6 echo did not use the longest matching EAM"

	ip netns exec "$siit_nsx" nft -f - <<EOF
flush chain inet siit pre
add rule inet siit pre ip daddr $V4_REMOTE_PREFIX ipxlat name "siit0"
add rule inet siit pre ip6 daddr $V6_EAM_PREFIX ipxlat name "siit0"
EOF
	log_test "EAM-only translation with longest prefix match"
}

# an objref map selects the object per packet
test_objref_map()
{
	RET=0
	# only V4_REMOTE and its translation select an object, other addresses
	# of the same prefixes are left untranslated; the postrouting chain,
	# which would translate them after forwarding, is emptied meanwhile
	ip netns exec "$siit_nsx" nft -f - <<EOF
flush chain inet siit pre
flush chain inet siit post
add rule inet siit pre ipxlat name ip daddr map { $V4_REMOTE : "siit_eam" }
add rule inet siit pre ipxlat name ip6 daddr map { $V6_EAM_PREFIX : "siit_eam" }
EOF
	check_err $? "could not select objects through objref maps"

	ip netns exec "$siit_ns4" ping -c 1 -W 2 "$V4_REMOTE" >/dev/null 2>&1
	check_err $? "IPv4 echo to a mapped address was not translated"
	ip netns exec "$siit_ns4" ping -c 1 -W 1 "$V4_PMTU" >/dev/null 2>&1
	check_fail $? "IPv4 echo to an unmapped address was translated"

	ip netns exec "$siit_nsx" nft -f - <<EOF
flush chain inet siit pre
add rule inet siit pre ip daddr $V4_REMOTE_PREFIX ipxlat name "siit0"
add rule inet siit pre ip6 daddr $V6_EAM_PREFIX ipxlat name "siit0"
add rule inet siit post ip daddr $V4_REMOTE_PREFIX counter name "local_out" \
	ipxlat name "siit0"
add rule inet siit post ip6 daddr $V6_EAM_PREFIX ipxlat name "siit0"
EOF
	log_test "objref map selection of the translation object"
}

# per-object statistics count the packets the object takes and survive updates
test_object_stats()
{
	local base="pref64 $V6_RFC6052_PREFIX"
	local ns=$siit_nsx
	local translated dropped

	base+="; eam 198.51.100.0/24 : $V6_EAM_PREFIX"

	RET=0
	ip netns exec "$ns" nft reset ipxlat inet siit siit0 >/dev/null
	check_err $? "could not reset the statistics"
	ipxlat_stat_is siit0 "translated 4to6" "0 0"
	check_err $? "the reset did not zero the statistics"

	# a default echo is 84 bytes in IPv4 and 104 in IPv6
	ip netns exec "$siit_ns4" ping -c 1 -W 2 "$V4_REMOTE" >/dev/null 2>&1
	ipxlat_stat_is siit0 "translated 4to6" "1 84"
	check_err $? "4to6 statistics did not count the echo request"
	ipxlat_stat_is siit0 "translated 6to4" "1 104"
	check_err $? "6to4 statistics did not count the echo reply"

	# Partial has no mapping for the source and strict may not translate
	# non-global addresses with the Well-Known Prefix. A counter after
	# each object counts what it leaves untranslated.
	ip netns exec "$ns" nft -f - <<EOF
add ipxlat inet siit partial { eam $V4_PMTU/32 : $V6_PMTU/128; }
add ipxlat inet siit strict { pref64 64:ff9b::/96; }
add counter inet siit partial_pass
add counter inet siit strict_pass
insert rule inet siit pre ip daddr $V4_PMTU ipxlat name "partial" \
	counter name "partial_pass"
insert rule inet siit pre ip daddr 192.0.2.35 ipxlat name "strict" \
	counter name "strict_pass"
EOF
	check_err $? "could not add the partial and strict objects"

	ip netns exec "$siit_ns4" ping -c 1 -W 2 "$V4_PMTU" >/dev/null 2>&1
	check_err $? "an unmapped packet did not continue to the next rule"
	counter_is "$ns" inet siit partial_pass 1
	check_err $? "an unmapped packet was not left untranslated"
	ipxlat_stat_is partial "translated 4to6" "0 0"
	check_err $? "an unmapped packet was counted as translated"

	# A source route only makes packets of the domain untranslatable:
	# partial leaves the probe to siit0, which drops it.
	ip netns exec "$siit_ns4" traceroute -n -q 1 -w 1 -f 64 -m 64 \
		-g "$V4_PMTU" "$V4_REMOTE" >/dev/null 2>&1
	counter_is "$ns" inet siit partial_pass 2
	check_err $? "an unmapped source-routed packet was not handed back"
	ipxlat_stat_is partial "dropped 4to6" "0 0"
	check_err $? "an unmapped source-routed packet was dropped"
	ipxlat_stat_nonzero siit0 "dropped 4to6"
	check_err $? "a mapped source-routed packet was not dropped"

	ip netns exec "$siit_ns4" ping -c 1 -W 1 192.0.2.35 >/dev/null 2>&1
	check_fail $? "a forbidden translation was not dropped"
	ipxlat_stat_nonzero strict "dropped 4to6"
	check_err $? "dropped statistics did not count the echo request"

	# a source RFC 6052 forbids does not make a packet ours when its
	# destination has no mapping
	ip -n "$siit_ns6" addr add 64:ff9b::a00:1/128 dev v6 nodad
	ip netns exec "$ns" nft insert rule inet siit pre \
		ip6 daddr "$V6_EAM_NEAR" ipxlat name '"strict"' \
		counter name '"strict_pass"'
	ip netns exec "$siit_ns6" ping -6 -c 1 -W 1 -I 64:ff9b::a00:1 \
		"$V6_EAM_NEAR" >/dev/null 2>&1
	counter_is "$ns" inet siit strict_pass 1
	check_err $? "a packet without a mapped destination was not handed back"
	ipxlat_stat_is strict "dropped 6to4" "0 0"
	check_err $? "a packet without a mapped destination was dropped"
	ip -n "$siit_ns6" addr del 64:ff9b::a00:1/128 dev v6

	# ICMP Timestamp has no ICMPv6 counterpart and is left untranslated
	translated=$(ipxlat_stat siit0 "translated 4to6")
	dropped=$(ipxlat_stat siit0 "dropped 4to6")
	{ printf '\x0d'; head -c 19 /dev/zero; } |
		ip netns exec "$siit_ns4" socat -u - \
		"IP4-SENDTO:$V4_REMOTE:1" >/dev/null 2>&1
	ipxlat_stat_is siit0 "translated 4to6" "$translated" &&
		ipxlat_stat_is siit0 "dropped 4to6" "$dropped"
	check_err $? "an untranslatable ICMP message was counted"

	ip netns exec "$ns" nft -s list ipxlat inet siit siit0 |
		grep -q packets
	check_fail $? "stateless listing printed statistics"

	translated=$(ipxlat_stat siit0 "translated 4to6")
	ip netns exec "$ns" nft add ipxlat inet siit siit0 "{ $base; }"
	ipxlat_stat_is siit0 "translated 4to6" "$translated"
	check_err $? "an update did not keep the statistics"

	ip netns exec "$ns" nft add ipxlat inet siit seeded \
		"{ $base; translated 6to4 packets 7 bytes 700; }"
	ipxlat_stat_is seeded "translated 6to4" "7 700"
	check_err $? "creating an object did not seed its statistics"

	ip netns exec "$ns" nft -f - <<EOF
flush chain inet siit pre
add rule inet siit pre ip daddr $V4_REMOTE_PREFIX ipxlat name "siit0"
add rule inet siit pre ip6 daddr $V6_EAM_PREFIX ipxlat name "siit0"
delete ipxlat inet siit partial
delete ipxlat inet siit strict
delete ipxlat inet siit seeded
delete counter inet siit partial_pass
delete counter inet siit strict_pass
EOF
	log_test "object statistics"
}

test_clat()
{
	RET=0
	ip netns exec "$clat_lan" ping -c 1 -W 2 "$CLAT_DST4" >/dev/null 2>&1
	check_err $? "LAN echo through NAT44 and CLAT failed"
	tcp_transfer "$clat_net" "$clat_lan" "$CLAT_DST4"
	check_err $? "LAN TCP through NAT44 and CLAT failed"
	counter_nonzero "$clat_rtr" inet clat nat44
	check_err $? "LAN traffic was not masqueraded before translation"
	counter_zero "$clat_rtr" inet clat invalid
	check_err $? "translated replies were not tracked as established"
	log_test "RFC 6877 CLAT with NAT44 behind a stateful firewall"
}

# a translator-generated error for a NATed packet reaches the real sender
test_clat_error()
{
	RET=0
	# IPv4 routes to the first hop of a loose source route, leaving one
	# address in the option, which the translator cannot represent
	ip netns exec "$clat_lan" traceroute -n -q 1 -w 1 -f 64 -m 64 \
		-g "$CLAT_SR_HOP" "$CLAT_DST4" >/dev/null 2>&1
	check_err $? "could not send a source-routed probe"
	slowwait 3 counter_nonzero "$clat_lan" ip t sr_failed
	check_err $? "Source Route Failed did not reach the LAN host"
	log_test "CLAT error for a NAT44 packet reaches the LAN host"
}

test_plat_error()
{
	local name="PLAT error for a NAPT66 packet reaches the client"

	RET=0
	# A Routing Header with Segments Left cannot be translated. An SRv6
	# encap route adds an outer header with one, addressed to its first
	# segment; the inner packet stays intact, so conntrack on the way has
	# no upper-layer checksum to verify against the outer destination.
	# SRv6 is not required by the netfilter selftest config, so the test
	# is optional: where the kernel lacks it, it is reported as skipped
	# without turning the whole run into a skip.
	if ! ip -n "$plat_cli" -6 route add "$PLAT_SRV6/128" dev eth0 \
		encap seg6 mode encap segs "$PLAT_SRV6_NEXT,$PLAT_SRV6" \
		2>/dev/null; then
		log_test_result "$name" "" SKIP "SRv6 is not available"
		return
	fi
	ip netns exec "$plat_cli" ping -6 -c 1 -W 1 "$PLAT_SRV6" \
		>/dev/null 2>&1
	slowwait 3 counter_nonzero "$plat_cli" ip6 t param_problem
	check_err $? "Parameter Problem did not reach the client"
	ip -n "$plat_cli" -6 route del "$PLAT_SRV6/128"
	log_test "$name"
}

# the CLAT's own Packet Too Big comes back over lo and reaches the LAN host
test_clat_pmtu()
{
	RET=0
	# a full-sized IPv4 packet no longer fits the uplink once translated
	ip netns exec "$clat_lan" ping -M "do" -s 1472 -c 1 -W 1 \
		"$CLAT_DST4" >/dev/null 2>&1 || true
	slowwait 3 counter_nonzero "$clat_lan" ip t frag_needed
	check_err $? "Fragmentation Needed did not reach the LAN host"
	ip -n "$clat_lan" route get "$CLAT_DST4" |
		grep -Eq 'mtu[[:space:]]+1480'
	check_err $? "LAN host did not learn the translated PMTU of 1480"
	log_test "CLAT PMTU feedback from its own Packet Too Big"
}

# IPv6 fragments reassembled by conntrack may be fragmented again in IPv4
test_plat_fragments()
{
	local output

	RET=0
	output=$(mktemp)
	TMP_FILES+=("$output")
	timeout 4 ip netns exec "$plat_srv" socat -u \
		"UDP4-RECVFROM:$UDP_PORT,reuseaddr" "CREATE:$output" \
		>/dev/null 2>&1 &
	BG_PIDS+=($!)
	slowwait 2 listener_ready "$plat_srv" lun "$UDP_PORT"
	check_err $? "UDP receiver did not start"

	head -c 3000 /dev/zero | ip netns exec "$plat_cli" socat -u - \
		"UDP6-DATAGRAM:[$PLAT_SRV6]:$UDP_PORT"
	slowwait 3 file_has_size "$output" 3000
	check_err $? "fragmented datagram was not delivered through the PLAT"
	log_test "PLAT translation of reassembled IPv6 fragments"
}

# a mapping never yields a loopback address, which would reach the translator's
# own loopback services
test_plat_loopback()
{
	local output pid

	RET=0
	# earlier tests left drops behind
	ip netns exec "$plat_rtr" nft reset ipxlat inet plat plat0 >/dev/null
	output=$(mktemp)
	TMP_FILES+=("$output")
	timeout 4 ip netns exec "$plat_rtr" socat -u \
		"UDP4-RECVFROM:$UDP_PORT,bind=127.0.0.1,reuseaddr" \
		"CREATE:$output" >/dev/null 2>&1 &
	pid=$!
	BG_PIDS+=("$pid")
	slowwait 2 listener_ready "$plat_rtr" lun "$UDP_PORT"
	check_err $? "UDP receiver did not start"

	printf x | ip netns exec "$plat_cli" socat -u - \
		"UDP6-DATAGRAM:[$PLAT_LOOPBACK6]:$UDP_PORT"
	slowwait 3 plat_dropped
	check_err $? "a translation to a loopback address was not dropped"
	file_is_empty "$output"
	check_err $? "a remote packet reached a loopback service"
	stop_receiver "$pid"
	log_test "PLAT refuses to translate into a loopback address"
}

# Translated packets for the translator itself or a broadcast are refused.
# Output routing would deliver the first over lo, past an input filter
# that trusts lo, and send the second to the whole link.
test_plat_local_routes()
{
	local output pid

	RET=0
	ip netns exec "$plat_rtr" nft reset ipxlat inet plat plat0 >/dev/null
	ip netns exec "$plat_rtr" nft -f - <<EOF
table ip guard {
	chain input {
		type filter hook input priority filter; policy drop;
		iif "lo" accept
	}
}
EOF
	output=$(mktemp)
	TMP_FILES+=("$output")
	timeout 4 ip netns exec "$plat_rtr" socat -u \
		"UDP4-RECVFROM:$UDP_PORT,bind=$PLAT_WAN,reuseaddr" \
		"CREATE:$output" >/dev/null 2>&1 &
	pid=$!
	BG_PIDS+=("$pid")
	slowwait 2 listener_ready "$plat_rtr" lun "$UDP_PORT"
	check_err $? "UDP receiver on the PLAT did not start"

	printf x | ip netns exec "$plat_cli" socat -u - \
		"UDP6-DATAGRAM:[$PLAT_WAN6]:$UDP_PORT"
	slowwait 3 plat_dropped
	check_err $? "a translation to a local address was not dropped"
	file_is_empty "$output"
	check_err $? "a remote packet bypassed the input filter over lo"
	stop_receiver "$pid"
	ip netns exec "$plat_rtr" nft delete table ip guard

	ip netns exec "$plat_rtr" nft reset ipxlat inet plat plat0 >/dev/null
	output=$(mktemp)
	TMP_FILES+=("$output")
	timeout 4 ip netns exec "$plat_srv" socat -u \
		"UDP4-RECVFROM:$UDP_PORT,reuseaddr" "CREATE:$output" \
		>/dev/null 2>&1 &
	pid=$!
	BG_PIDS+=("$pid")
	slowwait 2 listener_ready "$plat_srv" lun "$UDP_PORT"
	check_err $? "UDP receiver on the server did not start"

	printf x | ip netns exec "$plat_cli" socat -u - \
		"UDP6-DATAGRAM:[$PLAT_BCAST6]:$UDP_PORT"
	slowwait 3 plat_dropped
	check_err $? "a translation to a broadcast address was not dropped"
	file_is_empty "$output"
	check_err $? "a remote packet was broadcast on the IPv4 link"
	stop_receiver "$pid"
	log_test "PLAT refuses local and broadcast translated destinations"
}

test_plat()
{
	RET=0
	ip netns exec "$plat_cli" ping -6 -c 1 -W 2 "$PLAT_SRV6" \
		>/dev/null 2>&1
	check_err $? "client echo through NAPT66 and PLAT failed"
	tcp_transfer "$plat_srv" "$plat_cli" "$PLAT_SRV6"
	check_err $? "client TCP through NAPT66 and PLAT failed"
	counter_nonzero "$plat_rtr" inet plat napt66
	check_err $? "client traffic was not NATed before translation"
	counter_zero "$plat_rtr" inet plat invalid
	check_err $? "translated replies were not tracked as established"
	log_test "stateful NAT64 PLAT behind a stateful firewall"
}

if [[ $(id -u) -ne 0 ]]; then
	echo "SKIP: this test needs root privileges"
	exit "$ksft_skip"
fi

require_command iperf3
require_command nft
require_command ping
require_command socat
require_command ss
require_command ethtool
require_command nstat
require_command traceroute
require_command timeout

trap cleanup EXIT

setup_ns siit_ns4 siit_nsx siit_ns6 \
	clat_lan clat_rtr clat_net \
	plat_cli plat_rtr plat_srv

if ! ip netns exec "$siit_nsx" nft add table inet probe 2>/dev/null ||
   ! ip netns exec "$siit_nsx" nft add ipxlat inet probe p \
	'{ pref64 2001:db8::/96; }' 2>/dev/null; then
	echo "SKIP: nft or the kernel lacks ipxlat object support"
	exit "$ksft_skip"
fi
ip netns exec "$siit_nsx" nft delete table inet probe

set -e
setup_siit
setup_clat
setup_plat
set +e

test_siit_echo
test_siit_tcp
test_siit_local_output
test_siit_icmp_errors
test_siit_icmp_extensions
test_siit_gso
test_siit_gso_segment
# before test_siit_pmtu, whose learned PMTU would make the sender fragment
test_siit_zero_checksum
test_siit_refragment
test_siit_pmtu
test_object_rules
test_object_update
test_eam_only
test_objref_map
test_object_stats
test_clat
test_clat_error
test_clat_pmtu
test_plat
test_plat_error
test_plat_fragments
test_plat_loopback
test_plat_local_routes

exit "$EXIT_STATUS"
