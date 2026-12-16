#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Send echo requests from NS_SND through veth_l in NS_LOW. Test each
# upper device twice, once in NS_LOW and once in a separate namespace
# (NS_UP).
#
# Check the mark and priority on arrival at the upper device. Both
# must be zero after crossing namespaces. VLAN uses its default
# ingress map, which sets the priority to zero in either case.

source lib.sh

ALL_TESTS="
	test_vlan
	test_macvlan_bridge
	test_macvlan_source
	test_ipvlan_l2
"

MARK=0x1234
PRIO=1:2
UPPER_ADDR=192.0.2.2
SND_ADDR=192.0.2.1

setup_counters()
{
	local ns=$1; shift
	local mark=$1; shift
	local prio=$1; shift

	ip netns exec "$ns" nft "
		table ip scrub_test {
			chain input {
				type filter hook input priority 0;
				iifname upper icmp type echo-request jump check_skb
			}
			chain check_skb {
				counter comment \"all\"
				meta mark $mark counter comment \"mark\"
				meta priority $prio counter comment \"prio\"
			}
		}"
}

counter_get()
{
	local rules=$1; shift
	local name=$1; shift

	jq -er --arg name "$name" '.nftables[].rule |
		select(.comment == $name) | .expr[].counter.packets // empty' <<< "$rules"
}

setup_devices()
{
	local kind=$1; shift
	local ns_upper=$1; shift
	local tx=veth_s
	local mac

	ip -n "$NS_LOW" link add veth_l up type veth peer name veth_s \
		netns "$NS_SND" || return 1
	ip -n "$NS_SND" link set veth_s up || return 1
	# Keep the lower device from answering ARP for the upper device.
	ip netns exec "$NS_LOW" sysctl -qw net.ipv4.conf.all.arp_ignore=1 || return 1

	case $kind in
	vlan)
		ip -n "$NS_SND" link add link veth_s name veth_s.10 up \
			type vlan id 10 || return 1
		tx=veth_s.10
		ip -n "$NS_LOW" link add link veth_l name upper type vlan id 10 || return 1
		# Use a distinct MAC address to exercise the PACKET_OTHERHOST
		# check in vlan_do_receive().
		ip -n "$NS_LOW" link set upper address 02:00:00:00:00:22 || return 1
		;;
	macvlan_bridge)
		ip -n "$NS_LOW" link add link veth_l name upper \
			type macvlan mode bridge || return 1
		;;
	macvlan_source)
		ip -n "$NS_LOW" link add link veth_l name upper \
			type macvlan mode source || return 1
		mac=$(ip -n "$NS_SND" -j link show veth_s | jq -er '.[0].address') || return 1
		ip -n "$NS_LOW" link set upper type macvlan macaddr add "$mac" || return 1
		;;
	ipvlan_l2)
		ip -n "$NS_LOW" link add link veth_l name upper \
			type ipvlan mode l2 || return 1
		;;
	esac

	if [[ $ns_upper != "$NS_LOW" ]]; then
		ip -n "$NS_LOW" link set upper netns "$ns_upper" || return 1
	fi
	ip -n "$ns_upper" link set upper up || return 1
	ip -n "$ns_upper" addr add "$UPPER_ADDR/24" dev upper || return 1
	ip -n "$NS_SND" addr add "$SND_ADDR/24" dev "$tx"
}

check_packets()
{
	local ns=$1; shift
	local exp_mark=$1; shift
	local exp_prio=$1; shift
	local rules all mark prio

	ip netns exec "$NS_SND" ping -q -c 3 -i 0.1 -W 1 "$UPPER_ADDR" \
		> /dev/null
	check_err $? "ping to the upper device failed"

	if ! rules=$(ip netns exec "$ns" nft -j list chain ip scrub_test check_skb) ||
	   ! all=$(counter_get "$rules" all) ||
	   ! mark=$(counter_get "$rules" mark) ||
	   ! prio=$(counter_get "$rules" prio); then
		check_err 1 "failed to read nftables counters"
		return
	fi

	[[ $all == 3 ]]
	check_err $? "expected 3 echo requests, got $all"
	[[ $mark == 3 && $prio == 3 ]]
	check_err $? "$mark/3 requests had mark $exp_mark, $prio/3 had priority $exp_prio"
}

run_case()
{
	local kind=$1; shift
	local where=$1; shift
	local exp_mark=$MARK exp_prio=$PRIO
	local desc="the same netns"
	local namespaces=(NS_SND NS_LOW)
	local ns_upper name

	RET=0
	if [[ $where == cross ]]; then
		namespaces+=(NS_UP)
		desc="a different netns"
		exp_mark=0
		exp_prio=0:0
	fi
	if [[ $kind == vlan ]]; then
		exp_prio=0:0
	fi

	name="$kind: upper device in $desc"
	if ! setup_ns "${namespaces[@]}"; then
		log_test_skip "$name"
		return
	fi
	defer cleanup_all_ns
	ns_upper=$NS_LOW
	if [[ $where == cross ]]; then
		ns_upper=$NS_UP
	fi

	if ! setup_devices "$kind" "$ns_upper"; then
		check_err 1 "failed to set up devices"
	elif ! tc -n "$NS_LOW" qdisc add dev veth_l clsact; then
		check_err 1 "failed to add clsact to veth_l"
	elif ! tc -n "$NS_LOW" filter add dev veth_l ingress matchall \
			action skbedit mark "$MARK" priority "$PRIO"; then
		check_err 1 "failed to set mark and priority on veth_l"
	elif ! setup_counters "$ns_upper" "$exp_mark" "$exp_prio"; then
		check_err 1 "failed to set up nftables counters"
	else
		check_packets "$ns_upper" "$exp_mark" "$exp_prio"
	fi
	log_test "$name"
}

test_vlan()
{
	in_defer_scope run_case vlan same
	in_defer_scope run_case vlan cross
}

test_macvlan_bridge()
{
	in_defer_scope run_case macvlan_bridge same
	in_defer_scope run_case macvlan_bridge cross
}

test_macvlan_source()
{
	in_defer_scope run_case macvlan_source same
	in_defer_scope run_case macvlan_source cross
}

test_ipvlan_l2()
{
	in_defer_scope run_case ipvlan_l2 same
	in_defer_scope run_case ipvlan_l2 cross
}

cleanup()
{
	defer_scopes_cleanup
}

require_command ip
require_command jq
require_command nft
require_command ping
require_command tc

trap cleanup EXIT
tests_run

exit "$EXIT_STATUS"
