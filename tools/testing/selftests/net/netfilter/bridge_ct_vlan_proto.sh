#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Fragmented packets in vlans forwarded by a vlan filtering bridge with
# bridge conntrack. If the protocol of the vlan tag differs from the
# vlan_protocol of the bridge, the bridge moves the tag into the packet after
# prerouting, and conntrack has to fragment the reassembled packets again
# with the tag in front of the ip header.
#
# Send fragmented pings through the bridge and check that they arrive, that
# conntrack reassembled them and that the kernel did not warn.
#
#                       ns0 (br0)
#   ns1 eth0.100 -- veth0 ------- veth1 -- eth1.100 ns2

source lib.sh

# TAINT_WARN, bridge conntrack only warns about the vlan tag on kernels built
# with CONFIG_DEBUG_NET
taint_warn=512

checktool "nft --version" "run test without nft tool"
checktool "bridge -V" "run test without bridge tool"

read -r tainted < /proc/sys/kernel/tainted

trap cleanup_all_ns EXIT

ret=0
skipped=0

# $1: vlan_protocol of the bridge, $2: protocol of the vlan devices,
# $3: "tagged" to send the frames out of the bridge tagged with vlan 1
setup()
{
	local br_proto="$1"
	local vlan_proto="$2"
	local rx=eth1

	setup_ns ns0 ns1 ns2

	ip -net "$ns0" link add br0 type bridge vlan_filtering 1 \
		vlan_protocol "$br_proto" || return "$ksft_skip"
	ip -net "$ns0" link add veth0 type veth peer name eth0 netns "$ns1" || return "$ksft_skip"
	ip -net "$ns0" link add veth1 type veth peer name eth1 netns "$ns2" || return "$ksft_skip"

	for i in 0 1; do
		ip -net "$ns0" link set "veth$i" master br0
		ip -net "$ns0" link set "veth$i" up
		# If the protocols match, vlan 100 has to be allowed. If not,
		# the bridge treats the tag as part of the packet and the
		# frames use the default pvid 1.
		if [ "$br_proto" = "$vlan_proto" ]; then
			ip netns exec "$ns0" bridge vlan add dev "veth$i" vid 100 ||
				return "$ksft_skip"
		fi
	done
	ip -net "$ns0" link set br0 up

	ip -net "$ns1" link set eth0 up
	ip -net "$ns2" link set eth1 up

	if [ "$3" = "tagged" ]; then
		# The bridge adds a tag with its own protocol on egress, in
		# front of the vlan 100 tag that is part of the packet.
		ip netns exec "$ns0" bridge vlan add dev veth1 vid 1 pvid ||
			return "$ksft_skip"
		ip -net "$ns2" link add link eth1 name eth1.1 type vlan \
			protocol "$br_proto" id 1 || return "$ksft_skip"
		ip -net "$ns2" link set eth1.1 up
		rx=eth1.1
	fi

	ip -net "$ns1" link add link eth0 name eth0.100 type vlan \
		protocol "$vlan_proto" id 100 || return "$ksft_skip"
	ip -net "$ns2" link add link "$rx" name eth1.100 type vlan \
		protocol "$vlan_proto" id 100 || return "$ksft_skip"

	ip -net "$ns1" link set eth0.100 mtu 1400 up
	ip -net "$ns2" link set eth1.100 mtu 1400 up

	ip -net "$ns1" addr add 10.0.100.1/24 dev eth0.100
	ip -net "$ns2" addr add 10.0.100.2/24 dev eth1.100
	ip -net "$ns1" addr add dead:100::1/64 dev eth0.100 nodad
	ip -net "$ns2" addr add dead:100::2/64 dev eth1.100 nodad

	# Loading a ct rule in the bridge family enables bridge conntrack. The
	# postrouting counters see the packets reassembled by conntrack. Without
	# reassembly no packet is bigger than the 1400 byte mtu plus the 4 byte
	# vlan tag. @nh,0,4 is the ip version, which works with a vlan tag
	# inside the packet.
	ip netns exec "$ns0" nft -f - <<EOF || return "$ksft_skip"
table bridge t {
	counter reasm4 { }
	counter reasm6 { }
	chain pre {
		type filter hook prerouting priority 0; policy accept;
		ct state new counter
	}
	chain post {
		type filter hook postrouting priority 0; policy accept;
		@nh,0,4 4 meta length > 1500 counter name "reasm4"
		@nh,0,4 6 meta length > 1500 counter name "reasm6"
	}
}
EOF

	return 0
}

# $1: vlan_protocol of the bridge, $2: protocol of the vlan devices,
# $3: "clone" to make the bridge forward clones, which makes fragmenting take
#     the slow path, or "tagged", see setup()
run_case()
{
	local desc="$2 vlan on $1 bridge${3:+, $3}"
	local rc=0
	local cnt dst

	setup "$1" "$2" "$3"
	rc=$?
	if [ "$rc" -ne 0 ]; then
		echo "SKIP: could not set up $desc"
		return "$rc"
	fi

	if [ "$3" = "clone" ]; then
		# The bridge delivers a clone of the packets it forwards if it
		# also receives them.
		ip -net "$ns0" link set br0 promisc on
	fi

	# Wait until the bridge forwards the plain vlan traffic.
	if ! busywait 5000 ip netns exec "$ns1" ping -c 1 -W 1 -q 10.0.100.2 >/dev/null 2>&1; then
		echo "FAIL: no connectivity through the bridge, $desc"
		cleanup_all_ns
		return 1
	fi

	# 3000 bytes of icmp payload do not fit the 1400 byte mtu, the sender
	# fragments the packets and bridge conntrack reassembles and fragments
	# them again.
	for dst in 10.0.100.2 dead:100::2; do
		cnt=reasm4
		[ "$dst" = "dead:100::2" ] && cnt=reasm6

		if ip netns exec "$ns1" ping -c 3 -i 0.2 -W 2 -s 3000 -q "$dst" >/dev/null; then
			echo "PASS: fragmented ping to $dst, $desc"
		else
			echo "FAIL: fragmented ping to $dst, $desc"
			rc=1
		fi

		if ! ip netns exec "$ns0" nft list counter bridge t "$cnt" |
		     grep -q "packets [1-9]"; then
			echo "FAIL: conntrack did not reassemble the packets to $dst, $desc"
			rc=1
		fi
	done

	cleanup_all_ns

	return $rc
}

# $@: arguments for run_case
try_case()
{
	run_case "$@"
	case $? in
	0) ;;
	"$ksft_skip") skipped=1 ;;
	*) ret=1 ;;
	esac
}

# bridge protocol, protocol of the vlan devices
try_case 802.1q 802.1q
try_case 802.1ad 802.1q
try_case 802.1q 802.1ad
try_case 802.1ad 802.1q clone
try_case 802.1ad 802.1q tagged

if [ $((tainted & taint_warn)) -ne 0 ]; then
	echo "SKIP: kernel had already warned, not checking for a warning"
else
	read -r tainted < /proc/sys/kernel/tainted
	if [ $((tainted & taint_warn)) -ne 0 ]; then
		echo "FAIL: kernel warned"
		ret=1
	fi
fi

if [ "$skipped" -eq 1 ] && [ "$ret" -eq 0 ]; then
	exit "$ksft_skip"
fi

exit $ret
