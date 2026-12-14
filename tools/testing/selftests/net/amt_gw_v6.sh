#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Netlink coverage for IFLA_AMT_LOCAL_IP6 and IFLA_AMT_DISCOVERY_IP6 and the
# rules that validate them; amt_v6.sh covers the data plane. Not covered, as
# iproute2 cannot express them: `discovery` or `local` in both families in one
# command, and a 16-byte IFLA_AMT_LOCAL_IP or IFLA_AMT_DISCOVERY_IP.

# shellcheck disable=SC1091 # lib.sh is not followed
# shellcheck source=lib.sh
source lib.sh
# shellcheck disable=SC2154 # set by lib.sh
KSFT_SKIP=$ksft_skip KSFT_FAIL=$ksft_fail

readonly V6_LOCAL="2001:db8:a::1"
readonly V6_DISC="2001:db8:a::2"
# What an iproute2 that packs the literal into a 4-byte attribute reads back.
readonly TRUNC_DISC="32.1.13.184"
readonly V4_LOCAL="192.168.0.1"
readonly V4_DISC="192.168.0.2"

# add_amt <name> <args...>: create an amt link on gw_dev, stderr in $ADD_ERR.
add_amt()
{
	local name=$1; shift

	ADD_ERR=$(ip -n "$GW" link add "$name" type amt dev gw_dev "$@" 2>&1)
}

# amt_field <name> <key>: one attribute as amt_fill_info reports it.
amt_field()
{
	ip -n "$GW" -d -j link show "$1" 2>/dev/null |
		jq -r ".[0].linkinfo.info_data.$2 // empty"
}

# check_test <message> <test args>: check_err on the status of [ <test args> ].
check_test()
{
	local msg=$1; shift

	[ "$@" ]
	check_err $? "$msg"
}

# Probe on the readback, not only the exit code: an iproute2 without the IPv6
# attributes may pack the literal into the 4-byte attribute, which this kernel
# refuses and an older one truncates. Skip only for missing IPv6 AMT support.
probe_v6_gateway()
{
	local got

	if ! ip link help 2>&1 | grep -q amt; then
		echo "SKIP: missing amt support in iproute2"
		exit "$KSFT_SKIP"
	fi

	if ! add_amt amtprobe mode gateway local "$V6_LOCAL" \
	     discovery "$V6_DISC"; then
		case "$ADD_ERR" in
		*"binary attribute size out of range"*)
			# An older iproute2: the exact attribute length refused
			# the 16 bytes.
			RET=0
			log_test "16-byte IPv4 address attribute is refused"
			echo "SKIP: iproute2 lacks IPv6 AMT support"
			exit "$KSFT_SKIP"
			;;
		*"Local attribute is required"*|*"expected rather than"*|\
		*"IPv6 support is disabled"*|*"Unknown device type"*)
			echo "SKIP: no IPv6 AMT support: $ADD_ERR"
			exit "$KSFT_SKIP"
			;;
		esac
		echo "FAIL: cannot create an IPv6 gateway: $ADD_ERR"
		exit "$KSFT_FAIL"
	fi
	got=$(amt_field amtprobe discovery)
	ip -n "$GW" link del amtprobe
	if [[ "$got" != *:* ]]; then
		# Only a truncated literal is a skip; any other readback is a
		# FAIL.
		if [ "$got" != "$TRUNC_DISC" ]; then
			echo "FAIL: discovery read back as '$got'"
			exit "$KSFT_FAIL"
		fi
		echo "SKIP: iproute2 lacks IPv6 AMT support (read back '$got')"
		exit "$KSFT_SKIP"
	fi
}

test_v6_gateway_roundtrip()
{
	RET=0
	add_amt amtg6 mode gateway local "$V6_LOCAL" discovery "$V6_DISC"
	check_err $? "create failed: $ADD_ERR"
	check_test "discovery did not read back as $V6_DISC" \
		"$(amt_field amtg6 discovery)" = "$V6_DISC"
	check_test "local did not read back as $V6_LOCAL" \
		"$(amt_field amtg6 local)" = "$V6_LOCAL"
	ip -n "$GW" link del amtg6 2>/dev/null
	log_test "v6 gateway: discovery round-trips through fill_info"
}

test_v6_relay_roundtrip()
{
	RET=0
	add_amt amtr6 mode relay local "$V6_LOCAL"
	check_err $? "create failed: $ADD_ERR"
	check_test "local did not read back as $V6_LOCAL" \
		"$(amt_field amtr6 local)" = "$V6_LOCAL"
	check_test "a relay reported a discovery address" \
		-z "$(amt_field amtr6 discovery)"
	ip -n "$GW" link del amtr6 2>/dev/null
	log_test "v6 relay: local round-trips, no discovery reported"
}

test_v4_gateway_unchanged()
{
	RET=0
	add_amt amtg4 mode gateway local "$V4_LOCAL" discovery "$V4_DISC"
	check_err $? "create failed: $ADD_ERR"
	[ "$(amt_field amtg4 discovery)" = "$V4_DISC" ]
	check_err $? "discovery did not read back as $V4_DISC"
	ip -n "$GW" link del amtg4 2>/dev/null
	log_test "v4 gateway still creates (no ABI change)"
}

# An IPv4 relay has always ignored IFLA_AMT_DISCOVERY_IP, and still must.
test_v4_relay_unchanged()
{
	RET=0
	add_amt amtr4 mode relay local "$V4_LOCAL" discovery "$V4_DISC"
	check_err $? "create failed: $ADD_ERR"
	ip -n "$GW" link del amtr4 2>/dev/null
	log_test "v4 relay still accepts a v4 discovery (no ABI change)"
}

# expect_reject <description> <extack substring> <args...>: the create must
# fail, and for the stated reason.
expect_reject()
{
	local desc=$1 want=$2; shift 2

	# shellcheck disable=SC2034 # read by check_err in lib.sh
	RET=0
	add_amt amtbad "$@"
	check_fail $? "link was created but should have been rejected"
	ip -n "$GW" link del amtbad 2>/dev/null
	grep -qi -- "$want" <<< "$ADD_ERR"
	check_err $? "rejected for the wrong reason: $ADD_ERR"
	log_test "$desc"
}

require_command jq
if [ ! -e /proc/net/if_inet6 ]; then
	echo "SKIP: the kernel has no IPv6"
	exit "$KSFT_SKIP"
fi
trap cleanup_all_ns EXIT
setup_ns GW || exit "$KSFT_SKIP"
ip -n "$GW" link add gw_dev type dummy
ip -n "$GW" link set gw_dev up
ip -n "$GW" addr add "$V4_LOCAL/24" dev gw_dev
# nodad: only read back, never used to send.
ip -n "$GW" addr add "$V6_LOCAL/64" dev gw_dev nodad

probe_v6_gateway

test_v6_gateway_roundtrip
test_v6_relay_roundtrip
test_v4_gateway_unchanged
test_v4_relay_unchanged
expect_reject "gateway without discovery is rejected" \
	"Discovery attribute" \
	mode gateway local "$V6_LOCAL"
expect_reject "gateway v6 local + v4 discovery is rejected" \
	"of the local family is required" \
	mode gateway local "$V6_LOCAL" discovery "$V4_DISC"
expect_reject "gateway v4 local + v6 discovery is rejected" \
	"of the local family is required" \
	mode gateway local "$V4_LOCAL" discovery "$V6_DISC"
expect_reject "v6 discovery in relay mode is rejected" \
	"only valid in gateway mode" \
	mode relay local "$V6_LOCAL" discovery "$V6_DISC"
expect_reject "v4 discovery on a v6 relay is rejected" \
	"only valid in gateway mode" \
	mode relay local "$V6_LOCAL" discovery "$V4_DISC"
expect_reject "v6 discovery on a v4 relay is rejected" \
	"only valid in gateway mode" \
	mode relay local "$V4_LOCAL" discovery "$V6_DISC"
# iproute2 sends :: and multicast as given, so these reach amt_newlink(); the
# extack match in expect_reject() is what pins the kernel rule as the cause.
expect_reject "unspecified v6 local is rejected" \
	"Invalid Local IPv6" \
	mode relay local ::
expect_reject "v4-mapped v6 local is rejected" \
	"Invalid Local IPv6" \
	mode relay local ::ffff:192.168.0.1
expect_reject "loopback v6 local is rejected" \
	"Invalid Local IPv6" \
	mode relay local ::1
expect_reject "multicast v6 local is rejected" \
	"Invalid Local IPv6" \
	mode relay local ff02::1
expect_reject "multicast v6 discovery is rejected" \
	"must be unicast" \
	mode gateway local "$V6_LOCAL" discovery ff02::1
expect_reject "loopback v6 discovery is rejected" \
	"must be unicast" \
	mode gateway local "$V6_LOCAL" discovery ::1
expect_reject "unspecified v6 discovery is rejected" \
	"must be unicast" \
	mode gateway local "$V6_LOCAL" discovery ::
expect_reject "v4-mapped v6 discovery is rejected" \
	"must be unicast" \
	mode gateway local "$V6_LOCAL" discovery ::ffff:192.168.0.2

exit "$EXIT_STATUS"
