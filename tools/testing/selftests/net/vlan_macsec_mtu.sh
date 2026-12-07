#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Test VLAN MTU propagation over macsec. macsec cannot offload the VLAN
# header, so a VLAN over macsec may use at most macsec_mtu - 4 bytes.
# When the underlying device MTU shrinks, the VLAN MTU must be clamped
# to that limit as well.

# shellcheck disable=SC1091,SC2034,SC2154,SC2317
source lib.sh

ALL_TESTS="
	mtu_shrink
	mtu_shrink_below_vlan_hlen
"

setup_prepare()
{
	setup_ns NS
	defer cleanup_all_ns

	if ! ip -n "$NS" link add name probe0 type dummy 2>/dev/null ||
	   ! ip -n "$NS" link add link probe0 name probe1 type macsec \
		encrypt off 2>/dev/null ||
	   ! ip -n "$NS" link add link probe1 name probe2 type vlan id 1 \
		2>/dev/null; then
		log_test_skip "dummy, macsec or 8021q support is missing"
		exit "$EXIT_STATUS"
	fi
	ip -n "$NS" link del dev probe0
}

create_stack()
{
	ip -n "$NS" link add name lower0 type dummy
	defer ip -n "$NS" link del dev lower0
	ip -n "$NS" link set dev lower0 up mtu 1500

	ip -n "$NS" link add link lower0 name macsec0 type macsec encrypt off
	defer ip -n "$NS" link del dev macsec0
	ip -n "$NS" link set dev macsec0 up

	ip -n "$NS" link add link macsec0 name vlan10 type vlan id 10
	defer ip -n "$NS" link del dev vlan10
	ip -n "$NS" link set dev vlan10 up
}

mtu_get()
{
	ip -n "$NS" link show dev "$1" | sed -n 's/.* mtu \([0-9]*\).*/\1/p'
}

mtu_is()
{
	local dev=$1; shift
	local mtu=$1; shift

	[[ $(mtu_get "$dev") == "$mtu" ]]
}

mtu_shrink()
{
	local macsec_mtu expected

	RET=0
	create_stack

	ip -n "$NS" link set dev lower0 mtu 1400

	macsec_mtu=$(mtu_get macsec0)
	expected=$((macsec_mtu - 4))

	busywait "$BUSYWAIT_TIMEOUT" mtu_is vlan10 "$expected"
	check_err $? "vlan10 mtu $(mtu_get vlan10), expected $expected"

	log_test "VLAN MTU clamped on lower device MTU shrink"
}

mtu_shrink_below_vlan_hlen()
{
	local overhead vlan_mtu before

	RET=0
	create_stack

	# Shrink the lower device until the macsec MTU is below VLAN_HLEN:
	# no room is left for the VLAN header and there is no meaningful
	# clamp target, so the VLAN MTU must be left alone. Without the fix
	# the limit subtraction underflows and the VLAN MTU is clamped to
	# the macsec MTU instead.
	before=$(mtu_get vlan10)
	overhead=$((1500 - $(mtu_get macsec0)))
	ip -n "$NS" link set dev lower0 mtu $((overhead + 2))

	# The clamp runs in deferred work. Wait for the macsec MTU to reach
	# the sub-VLAN_HLEN target so the VLAN work has been scheduled, then
	# give it a moment to run before checking the VLAN MTU was left alone.
	busywait "$BUSYWAIT_TIMEOUT" mtu_is macsec0 2
	sleep 0.5

	vlan_mtu=$(mtu_get vlan10)

	((vlan_mtu == before))
	check_err $? "vlan10 mtu $vlan_mtu, expected unchanged $before"

	log_test "VLAN MTU unchanged when macsec MTU below VLAN header size"
}

trap defer_scopes_cleanup EXIT
setup_prepare
tests_run

exit "$EXIT_STATUS"
