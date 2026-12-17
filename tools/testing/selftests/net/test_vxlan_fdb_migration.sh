#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only

# A learned MAC moves between two VTEPs reached through different gateways
# and interfaces. Warm the per-CPU destination caches before each move and
# check both the learned FDB destination and delivery of unicast packets.
# No underlay routes or neighbours are changed during migration, since that
# could invalidate the cached routes and hide the bug.

if [[ $(uname -s) != Linux ]]; then
	echo "SKIP: This test requires Linux"
	exit 4
fi

source lib.sh

ALL_TESTS="ipv4 ipv6"
local_ns=""
a_ns=""
b_ns=""
LOCAL_MAC=02:00:00:00:00:01
REMOTE_MAC=02:00:00:00:00:02
PACKETS=10
CPUS=()

cleanup()
{
	cleanup_all_ns
}

select_cpus()
{
	local mask range first last cpu

	mask=$(awk '/^Cpus_allowed_list:/ { print $2 }' /proc/self/status)
	for range in ${mask//,/ }; do
		first=${range%-*}
		last=${range#*-}
		for ((cpu = first; cpu <= last; cpu++)); do
			CPUS+=("$cpu")
			((${#CPUS[@]} == 2)) && return
		done
	done
}

setup()
{
	local family=$1
	local ns addr

	setup_ns local_ns a_ns b_ns || return $?

	# Avoid waiting for DAD of automatically generated link-local addresses.
	if [[ $family == 6 ]]; then
		for ns in "$local_ns" "$a_ns" "$b_ns"; do
			ip netns exec "$ns" sysctl -qw \
				net.ipv6.conf.default.accept_dad=0 || return 1
		done
	fi

	ip -n "$local_ns" link add veth-a type veth \
		peer name eth0 netns "$a_ns" || return 1
	ip -n "$local_ns" link add veth-b type veth \
		peer name eth0 netns "$b_ns" || return 1
	ip -n "$local_ns" link set veth-a up || return 1
	ip -n "$local_ns" link set veth-b up || return 1
	ip -n "$a_ns" link set eth0 up || return 1
	ip -n "$b_ns" link set eth0 up || return 1

	if [[ $family == 4 ]]; then
		local_ip=203.0.113.1
		a_ip=203.0.113.2
		b_ip=203.0.113.3
		ip -n "$local_ns" addr add 192.0.2.1/24 dev veth-a || return 1
		ip -n "$a_ns" addr add 192.0.2.2/24 dev eth0 || return 1
		ip -n "$local_ns" addr add 198.51.100.1/24 dev veth-b || return 1
		ip -n "$b_ns" addr add 198.51.100.2/24 dev eth0 || return 1
		ip -n "$local_ns" addr add "$local_ip/32" dev lo || return 1
		ip -n "$a_ns" addr add "$a_ip/32" dev lo || return 1
		ip -n "$b_ns" addr add "$b_ip/32" dev lo || return 1
		ip -n "$local_ns" route add "$a_ip/32" \
			via 192.0.2.2 dev veth-a || return 1
		ip -n "$local_ns" route add "$b_ip/32" \
			via 198.51.100.2 dev veth-b || return 1
		ip -n "$a_ns" route add "$local_ip/32" \
			via 192.0.2.1 dev eth0 || return 1
		ip -n "$b_ns" route add "$local_ip/32" \
			via 198.51.100.1 dev eth0 || return 1
	else
		local_ip=2001:db8:3::1
		a_ip=2001:db8:3::2
		b_ip=2001:db8:3::3
		ip -n "$local_ns" -6 addr add 2001:db8:1::1/64 \
			dev veth-a nodad || return 1
		ip -n "$a_ns" -6 addr add 2001:db8:1::2/64 \
			dev eth0 nodad || return 1
		ip -n "$local_ns" -6 addr add 2001:db8:2::1/64 \
			dev veth-b nodad || return 1
		ip -n "$b_ns" -6 addr add 2001:db8:2::2/64 \
			dev eth0 nodad || return 1
		ip -n "$local_ns" -6 addr add "$local_ip/128" \
			dev lo nodad || return 1
		ip -n "$a_ns" -6 addr add "$a_ip/128" dev lo nodad || return 1
		ip -n "$b_ns" -6 addr add "$b_ip/128" dev lo nodad || return 1
		ip -n "$local_ns" -6 route add "$a_ip/128" \
			via 2001:db8:1::2 dev veth-a || return 1
		ip -n "$local_ns" -6 route add "$b_ip/128" \
			via 2001:db8:2::2 dev veth-b || return 1
		ip -n "$a_ns" -6 route add "$local_ip/128" \
			via 2001:db8:1::1 dev eth0 || return 1
		ip -n "$b_ns" -6 route add "$local_ip/128" \
			via 2001:db8:2::1 dev eth0 || return 1
	fi

	for ns in "$local_ns" "$a_ns" "$b_ns"; do
		if [[ $ns == "$local_ns" ]]; then
			addr=$local_ip
		else
			[[ $ns == "$a_ns" ]] && addr=$a_ip || addr=$b_ip
		fi
		ip -n "$ns" link add vx type vxlan id 100 \
			local "$addr" dstport 4789 ageing 3600 || return 1
		if [[ $ns == "$local_ns" ]]; then
			ip -n "$ns" link set vx address "$LOCAL_MAC" || return 1
		else
			ip -n "$ns" link set vx address "$REMOTE_MAC" || return 1
			bridge -n "$ns" fdb add "$LOCAL_MAC" dev vx \
				self permanent dst "$local_ip" || return 1
			tc -n "$ns" qdisc add dev vx clsact || return 1
			tc -n "$ns" filter add dev vx ingress pref 1 \
				protocol all flower skip_hw src_mac "$LOCAL_MAC" \
				dst_mac "$REMOTE_MAC" action pass || return 1
		fi
		ip -n "$ns" link set vx up || return 1
	done

	# Resolve the underlay neighbours before warming the VXLAN caches.
	for addr in "$a_ip" "$b_ip"; do
		ip netns exec "$local_ns" ping -"$family" -q \
			-c 1 -W 2 -I "$local_ip" "$addr" >/dev/null || return 1
	done
}

fdb_check()
{
	local addr=$1

	bridge -n "$local_ns" -j fdb show dev vx | \
		jq -e --arg mac "$REMOTE_MAC" --arg addr "$addr" \
		'any(.[]; .mac == $mac and .dst == $addr)' >/dev/null
}

learn()
{
	local ns=$1 addr=$2

	ip netns exec "$ns" mausezahn vx -a "$REMOTE_MAC" \
		-b "$LOCAL_MAC" -c 1 -p 100 -q || return 1
	busywait "$BUSYWAIT_TIMEOUT" fdb_check "$addr" >/dev/null
}

packet_count()
{
	local ns=$1

	tc -n "$ns" -j -s filter show dev vx ingress pref 1 | \
		jq -er '[.[] | select(.options.actions) |
			.options.actions[].stats.packets] | add'
}

send_and_check()
{
	local ns=$1
	local cpu before after

	for cpu in "${CPUS[@]}"; do
		before=$(packet_count "$ns") || return 1
		ip netns exec "$local_ns" taskset -c "$cpu" \
			mausezahn vx -a "$LOCAL_MAC" -b "$REMOTE_MAC" \
			-c "$PACKETS" -p 100 -q || return 1
		after=$((before + PACKETS))
		busywait "$BUSYWAIT_TIMEOUT" until_counter_is "== $after" \
			packet_count "$ns" >/dev/null || return 1
	done
}

migration_test()
{
	local family=$1

	RET=0
	setup "$family"
	check_err $? "Topology setup failed"
	if ((RET)); then
		log_test "IPv$family topology setup"
		cleanup
		return
	fi

	learn "$a_ns" "$a_ip"
	check_err $? "Failed to learn the MAC at VTEP A"
	log_test "IPv$family learn VTEP A"
	if ((RET)); then
		cleanup
		return
	fi

	# The cache initialized with the FDB must survive its reset jiffy.
	sleep 0.1
	send_and_check "$a_ns"
	check_err $? "Failed to warm the caches with traffic to VTEP A"
	log_test "IPv$family warm VTEP A caches on CPUs ${CPUS[*]}"
	if ((RET)); then
		cleanup
		return
	fi

	sleep 0.1
	learn "$b_ns" "$b_ip"
	check_err $? "The FDB did not migrate to VTEP B"
	log_test "IPv$family FDB migration A to B"
	if ((RET)); then
		cleanup
		return
	fi

	RET=0
	sleep 0.1
	send_and_check "$b_ns"
	check_err $? "Unicast did not follow the MAC to VTEP B"
	log_test "IPv$family unicast after migration A to B"
	if ((RET)); then
		cleanup
		return
	fi

	RET=0
	sleep 0.1
	learn "$a_ns" "$a_ip"
	check_err $? "The FDB did not migrate back to VTEP A"
	log_test "IPv$family FDB migration B to A"
	if ((RET)); then
		cleanup
		return
	fi

	sleep 0.1
	send_and_check "$a_ns"
	check_err $? "Unicast did not follow the MAC back to VTEP A"
	log_test "IPv$family unicast after migration B to A"
	cleanup
}

ipv4()
{
	migration_test 4
}

ipv6()
{
	migration_test 6
}

trap cleanup EXIT
trap 'exit 1' INT TERM

for cmd in ip bridge tc jq mausezahn taskset ping; do
	require_command "$cmd"
done

if ((EUID != 0)); then
	echo "SKIP: This test requires root privileges"
	exit "$ksft_skip"
fi

select_cpus
if ((${#CPUS[@]} == 0)); then
	echo "SKIP: No allowed CPUs"
	exit "$ksft_skip"
fi

tests_run
exit "$EXIT_STATUS"
