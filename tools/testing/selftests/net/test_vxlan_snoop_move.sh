#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Check that a learning VXLAN device fully updates a remote when snooping
# moves a known MAC to another VTEP:
#
# - The route cached for the old remote is dropped. The old remote is
#   on-link and the new one is behind a router, so a stale cached route
#   blackholes traffic to the moved MAC.
# - The output interface follows the new remote. The MAC moves from a
#   global IPv6 address to a link-local one, which needs an interface.
# - Traffic from the remote of a dynamic entry keeps the entry's "via"
#   device.
# - Traffic from the remote of a static entry with a "via" device is
#   accepted.

# shellcheck disable=SC2154,SC2329 # set by setup_ns, run by tests_run
source lib.sh

ALL_TESTS="
	test_move_behind_router
	test_move_to_link_local
	test_same_remote_keeps_via
	test_static_via_accepts_remote
	test_move_link_local_interface
	test_settled_snoop_notifications
	test_concurrent_snoop_writers
"

MAC=02:00:c0:a8:00:0a
EX_MAC=02:00:c0:a8:00:01
sw="" ex="" a="" r="" b=""

ping_ns()
{
	local ns=$1; shift

	ip netns exec "$ns" ping -c 3 -W 1 -i 0.2 "$@" &> /dev/null
}

ping_pinned()
{
	local ns=$1; shift

	if taskset -c "$CPU" ip netns exec "$ns" ping -c 3 -W 1 -i 0.2 "$@" \
		&> /dev/null; then
		return 0
	fi
	taskset -c "$CPU" true &> /dev/null || return "$ksft_skip"
	return 1
}

add_sw_port()
{
	local ns=$1; shift
	local dev=$1; shift
	local port=$1; shift

	ip link add "$dev" netns "$ns" type veth peer name "$port" netns "$sw"
	ip -n "$sw" link set "$port" master br0 up
	ip -n "$ns" link set "$dev" up
}

test_move_behind_router()
{
	local name="IPv4 move to a remote behind a router"
	local status

	RET=0

	if [[ ! $CPU =~ ^[0-9]+$ || ! -x $(command -v taskset) ]]; then
		log_test_skip "$name"
		return
	fi

	if ! setup_ns sw ex a r b; then
		log_test_skip "$name"
		return
	fi
	defer cleanup_ns "$sw" "$ex" "$a" "$r" "$b"

	ip -n "$sw" link add br0 up type bridge
	add_sw_port "$ex" e0 s-e
	add_sw_port "$a" a0 s-a
	add_sw_port "$r" r0 s-r
	ip link add r1 netns "$r" type veth peer name b0 netns "$b"
	ip -n "$r" link set r1 up
	ip -n "$b" link set b0 up

	ip -n "$ex" addr add 10.0.1.1/24 dev e0
	ip -n "$ex" route add default via 10.0.1.254
	ip -n "$a" addr add 10.0.1.2/24 dev a0
	ip -n "$r" addr add 10.0.1.254/24 dev r0
	ip -n "$r" addr add 10.0.2.254/24 dev r1
	ip netns exec "$r" sysctl -wq net.ipv4.ip_forward=1
	ip -n "$b" addr add 10.0.2.2/24 dev b0
	ip -n "$b" route add default via 10.0.2.254

	ip -n "$ex" link add vx0 type vxlan id 42 dstport 4789 \
		local 10.0.1.1 learning
	bridge -n "$ex" fdb append 00:00:00:00:00:00 dev vx0 dst 10.0.1.2
	bridge -n "$ex" fdb append 00:00:00:00:00:00 dev vx0 dst 10.0.2.2
	ip -n "$ex" addr add 192.168.0.1/24 dev vx0
	ip -n "$ex" link set vx0 up

	ip -n "$a" link add vx0 address "$MAC" type vxlan id 42 dstport 4789 \
		local 10.0.1.2 remote 10.0.1.1
	ip -n "$b" link add vx0 address "$MAC" type vxlan id 42 dstport 4789 \
		local 10.0.2.2 remote 10.0.1.1
	ip -n "$a" addr add 192.168.0.10/24 dev vx0
	ip -n "$b" addr add 192.168.0.10/24 dev vx0
	ip -n "$a" link set vx0 up

	ping_pinned "$ex" 192.168.0.10
	status=$?
	if ((status == ksft_skip)); then
		log_test_skip "$name"
		return
	fi
	check_err "$status" "ping before the move failed"

	ip -n "$a" link set vx0 down
	ip -n "$b" link set vx0 up
	ip netns exec "$b" ping -c 1 -W 1 192.168.0.1 &> /dev/null

	bridge -n "$ex" fdb show dev vx0 | grep -q "$MAC dst 10.0.2.2 "
	check_err $? "fdb entry did not move to the new remote"

	ping_pinned "$ex" 192.168.0.10
	status=$?
	if ((status == ksft_skip)); then
		log_test_skip "$name"
		return
	fi
	check_err "$status" "ping after the move failed"

	log_test "$name"
}

test_move_to_link_local()
{
	local name="IPv6 move from a global to a link-local remote"
	local ns

	RET=0

	if ! setup_ns sw ex a b; then
		log_test_skip "$name"
		return
	fi
	defer cleanup_ns "$sw" "$ex" "$a" "$b"

	if ! ipv6_available "$ex"; then
		log_test_skip "$name"
		return
	fi

	for ns in "$sw" "$ex" "$a" "$b"; do
		ip netns exec "$ns" sysctl -wq net.ipv6.conf.all.accept_dad=0
		ip netns exec "$ns" sysctl -wq \
			net.ipv6.conf.default.accept_dad=0
	done

	ip -n "$sw" link add br0 up type bridge
	add_sw_port "$ex" e0 s-e
	add_sw_port "$a" a0 s-a
	add_sw_port "$b" b0 s-b

	ip -n "$ex" addr add 2001:db8:1::1/64 dev e0 nodad
	ip -n "$ex" addr add fe80::1/64 dev e0 nodad
	ip -n "$a" addr add 2001:db8:1::2/64 dev a0 nodad
	ip -n "$b" addr add fe80::b/64 dev b0 nodad

	ip -n "$ex" link add vx0 type vxlan id 42 dstport 4789 \
		local 2001:db8:1::1 learning
	bridge -n "$ex" fdb append 00:00:00:00:00:00 dev vx0 dst 2001:db8:1::2
	bridge -n "$ex" fdb append 00:00:00:00:00:00 dev vx0 dst fe80::b via e0
	ip -n "$ex" addr add 192.168.0.1/24 dev vx0
	ip -n "$ex" link set vx0 up

	ip -n "$a" link add vx0 address "$MAC" type vxlan id 42 dstport 4789 \
		local 2001:db8:1::2 remote 2001:db8:1::1
	ip -n "$b" link add vx0 address "$MAC" type vxlan id 42 dstport 4789 \
		local fe80::b remote fe80::1 dev b0 nolearning
	ip -n "$a" addr add 192.168.0.10/24 dev vx0
	ip -n "$b" addr add 192.168.0.10/24 dev vx0
	ip -n "$a" link set vx0 up

	ping_ns "$ex" 192.168.0.10
	check_err $? "ping before the move failed"

	ip -n "$a" link set vx0 down
	ip -n "$b" link set vx0 up
	ip netns exec "$b" ping -c 1 -W 1 192.168.0.1 &> /dev/null

	bridge -n "$ex" fdb show dev vx0 | grep -q "$MAC dst fe80::b via e0 "
	check_err $? "fdb entry did not move to the new remote and interface"

	ping_ns "$ex" 192.168.0.10
	check_err $? "ping after the move failed"

	log_test "$name"
}

same_remote_via()
{
	local state=$1; shift
	local name=$1; shift

	RET=0

	if ! setup_ns sw ex a; then
		log_test_skip "$name"
		return
	fi
	defer cleanup_ns "$sw" "$ex" "$a"

	ip -n "$sw" link add br0 up type bridge
	add_sw_port "$ex" e0 s-e
	add_sw_port "$a" a0 s-a

	ip -n "$ex" addr add 10.0.1.1/24 dev e0
	ip -n "$a" addr add 10.0.1.2/24 dev a0

	ip -n "$ex" link add vx0 type vxlan id 42 dstport 4789 \
		local 10.0.1.1 learning
	bridge -n "$ex" fdb add "$MAC" dev vx0 dst 10.0.1.2 via e0 \
		"$state"
	ip -n "$ex" addr add 192.168.0.1/24 dev vx0
	ip -n "$ex" link set vx0 up

	ip -n "$a" link add vx0 address "$MAC" type vxlan id 42 dstport 4789 \
		local 10.0.1.2 remote 10.0.1.1
	ip -n "$a" addr add 192.168.0.10/24 dev vx0
	ip -n "$a" link set vx0 up

	ping_ns "$a" 192.168.0.1
	check_err $? "ping from the remote failed"

	bridge -n "$ex" fdb show dev vx0 | grep -q "$MAC dst 10.0.1.2 via e0 "
	check_err $? "fdb entry lost its via device"

	log_test "$name"
}

test_same_remote_keeps_via()
{
	same_remote_via dynamic \
		"Traffic from the same remote keeps the via device"
}

test_static_via_accepts_remote()
{
	same_remote_via static \
		"Traffic from the remote of a static via entry is accepted"
}


ipv6_available()
{
	local ns=$1; shift

	ip netns exec "$ns" test -e /proc/sys/net/ipv6/conf/all/disable_ipv6 &&
		[[ $(ip netns exec "$ns" sysctl -n net.ipv6.conf.all.disable_ipv6) == 0 ]]
}

setup_scoped_remotes()
{
	local global_a=${1:-0}
	local ns

	setup_ns ex a b || return "$ksft_skip"
	defer cleanup_ns "$ex" "$a" "$b"
	ipv6_available "$ex" || return "$ksft_skip"

	for ns in "$ex" "$a" "$b"; do
		ip netns exec "$ns" sysctl -wq net.ipv6.conf.all.accept_dad=0 \
			net.ipv6.conf.default.accept_dad=0 || return 1
	done
	ip link add e0 netns "$ex" type veth peer name a0 netns "$a" || return 1
	ip link add e1 netns "$ex" type veth peer name b0 netns "$b" || return 1
	ip -n "$ex" link set e0 up || return 1
	ip -n "$ex" link set e1 up || return 1
	ip -n "$a" link set a0 up || return 1
	ip -n "$b" link set b0 up || return 1
	ip -n "$ex" addr add 2001:db8:7::1/64 dev e0 nodad || return 1
	ip -n "$a" addr add 2001:db8:7::2/64 dev a0 nodad || return 1
	ip -n "$ex" addr add fe80::1/64 dev e0 nodad || return 1
	ip -n "$ex" addr add fe80::1/64 dev e1 nodad || return 1
	ip -n "$a" addr add fe80::2/64 dev a0 nodad || return 1
	ip -n "$b" addr add fe80::2/64 dev b0 nodad || return 1

	ip -n "$ex" link add vx0 address "$EX_MAC" type vxlan id 42 \
		dstport 4789 local 2001:db8:7::1 learning || return 1
	bridge -n "$ex" fdb add "$MAC" dev vx0 dst fe80::2 \
		via e0 dynamic || return 1
	ip -n "$ex" addr add 192.0.2.1/24 dev vx0 || return 1
	ip netns exec "$ex" sysctl -wq net.ipv6.conf.vx0.disable_ipv6=1 || return 1
	ip -n "$ex" link set vx0 up || return 1
	ip -n "$ex" neigh replace 192.0.2.10 lladdr "$MAC" \
		dev vx0 nud permanent || return 1

	if ((global_a)); then
		ip -n "$a" link add vx0 address "$MAC" type vxlan id 42 \
			dstport 4789 local 2001:db8:7::2 remote 2001:db8:7::1 \
			nolearning || return 1
	else
		ip -n "$a" link add vx0 address "$MAC" type vxlan id 42 \
			dstport 4789 local fe80::2 remote fe80::1 dev a0 \
			nolearning || return 1
	fi
	ip -n "$b" link add vx0 address "$MAC" type vxlan id 42 \
		dstport 4789 local fe80::2 remote fe80::1 dev b0 \
		nolearning || return 1
	for ns in "$a" "$b"; do
		ip -n "$ns" addr add 192.0.2.10/24 dev vx0 || return 1
		# Inner IPv6 control traffic must not move the shared test MAC.
		ip netns exec "$ns" sysctl -wq \
			net.ipv6.conf.vx0.disable_ipv6=1 || return 1
		ip -n "$ns" link set vx0 up || return 1
		ip -n "$ns" neigh replace 192.0.2.1 lladdr "$EX_MAC" \
			dev vx0 nud permanent || return 1
	done
}

check_scoped_setup()
{
	local status=$1; shift
	local name=$1; shift

	if ((status == ksft_skip)); then
		log_test_skip "$name"
		return 1
	fi
	check_err "$status" "scoped topology setup failed"
	if ((RET)); then
		log_test "$name"
		return 1
	fi
}

check_scoped_fdb()
{
	local addr=$1; shift
	local dev=$1; shift

	bridge -n "$ex" fdb show dev vx0 | grep -q "$MAC dst $addr via $dev "
}

test_move_link_local_interface()
{
	local name="IPv6 link-local MAC move between lower interfaces"

	RET=0
	setup_scoped_remotes
	check_scoped_setup $? "$name" || return
	ip -n "$b" link set vx0 down
	check_err $? "could not disable the second VTEP"
	ping_ns "$a" 192.0.2.1
	check_err $? "ping from the first VTEP failed"
	check_scoped_fdb fe80::2 e0
	check_err $? "first link-local interface not learned"
	ping_ns "$ex" 192.0.2.10
	check_err $? "ping to the first VTEP failed"

	ip -n "$a" link set vx0 down
	ip -n "$b" link set vx0 up
	ping_ns "$b" 192.0.2.1
	check_err $? "ping from the second VTEP failed"
	check_scoped_fdb fe80::2 e1
	check_err $? "unchanged address did not move to the second interface"
	ping_ns "$ex" 192.0.2.10
	check_err $? "ping to the second VTEP failed"

	ip -n "$b" link set vx0 down
	ip -n "$a" link set vx0 up
	ping_ns "$a" 192.0.2.1
	check_err $? "ping after returning to the first VTEP failed"
	check_scoped_fdb fe80::2 e0
	check_err $? "link-local interface did not move back"
	ping_ns "$ex" 192.0.2.10
	check_err $? "ping after moving back failed"
	log_test "$name"
}

stop_monitor()
{
	local pid=$1; shift

	kill "$pid" 2> /dev/null || true
	wait "$pid" 2> /dev/null || true
}

monitor_ready()
{
	local output=$1; shift
	local marker=02:00:c0:a8:00:bb

	bridge -n "$ex" fdb replace "$marker" dev vx0 dst 10.0.1.2 \
		static || return 1
	bridge -n "$ex" fdb del "$marker" dev vx0 dst 10.0.1.2 || return 1
	grep -q "$marker" "$output"
}

test_settled_snoop_notifications()
{
	local name="Settled remote produces no further FDB notifications"
	local output pid status

	RET=0
	check_command stdbuf || return
	same_remote_via dynamic "Settled remote setup"
	status=$?
	if ((status == ksft_skip)); then
		log_test_skip "$name"
		return
	fi
	((RET == 0)) || return
	output=$(mktemp) || {
		check_err 1 "could not create the monitor output"
		log_test "$name"
		return
	}
	defer rm -f "$output"
	stdbuf -oL bridge -n "$ex" monitor fdb > "$output" 2>&1 &
	pid=$!
	defer stop_monitor "$pid"
	if ! busywait "$BUSYWAIT_TIMEOUT" monitor_ready "$output"; then
		check_err 1 "FDB monitor did not receive its readiness probe"
		log_test "$name"
		return
	fi
	ping_ns "$a" 192.168.0.1
	check_err $? "ping from the settled remote failed"
	sleep 0.1
	grep -q "$MAC" "$output"
	check_fail $? "settled remote triggered another FDB notification"
	log_test "$name"
}

test_concurrent_snoop_writers()
{
	local name="Concurrent snoops settle on the last remote and interface"
	local first_pid second_pid

	RET=0
	setup_scoped_remotes 1
	check_scoped_setup $? "$name" || return
	# Loss while the MAC moves is allowed. This case checks writer state,
	# not the separately discussed concurrent TX route-cache refill race.
	ip netns exec "$a" ping -c 30 -i 0.02 -W 1 192.0.2.1 \
		&> /dev/null &
	first_pid=$!
	ip netns exec "$b" ping -c 30 -i 0.02 -W 1 192.0.2.1 \
		&> /dev/null &
	second_pid=$!
	wait "$first_pid" || true
	wait "$second_pid" || true
	ip netns exec "$b" ping -c 1 -W 1 192.0.2.1 &> /dev/null || true
	check_scoped_fdb fe80::2 e1
	check_err $? "final link-local remote/interface was not learned"
	ip -n "$b" link set vx0 down
	ip netns exec "$a" ping -c 1 -W 1 192.0.2.1 &> /dev/null || true
	bridge -n "$ex" fdb show dev vx0 | grep -q "$MAC dst 2001:db8:7::2 "
	check_err $? "final global remote was not learned"
	bridge -n "$ex" fdb show dev vx0 | grep "$MAC " | grep -q ' via '
	check_fail $? "global migration retained the old scoped interface"
	log_test "$name"
}

cleanup()
{
	defer_scopes_cleanup
}

select_cpu()
{
	local allowed online range cpu first last
	local online_range online_first online_last

	command -v taskset > /dev/null || return 1
	allowed=$(awk '/^Cpus_allowed_list:/ { print $2 }' /proc/self/status)
	online=$(cat /sys/devices/system/cpu/online) || return 1
	for range in ${allowed//,/ }; do
		first=${range%-*}
		last=${range#*-}
		for ((cpu = first; cpu <= last; cpu++)); do
			for online_range in ${online//,/ }; do
				online_first=${online_range%-*}
				online_last=${online_range#*-}
				if ((cpu < online_first || cpu > online_last)); then
					continue
				fi
				taskset -c "$cpu" true &> /dev/null || continue
				echo "$cpu"
				return 0
			done
		done
	done
	return 1
}

CPU=$(select_cpu) || CPU=

trap cleanup EXIT
tests_run

exit "$EXIT_STATUS"
