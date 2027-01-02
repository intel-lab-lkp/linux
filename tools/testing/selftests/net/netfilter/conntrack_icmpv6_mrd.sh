#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Check conntrack state of ICMPv6 Multicast Router Discovery messages.
#
# Multicast Router Solicitations and Terminations (RFC 4286) are only
# 4 bytes long: type, reserved and checksum.  They must be UNTRACKED,
# unless the checksum is wrong.  Other ICMPv6 messages that are cut off
# after the checksum must be INVALID.

source lib.sh

checktool "nft --version" "run test without nft tool"
checktool "socat -h" "run test without socat"

ret=0

cleanup()
{
	cleanup_all_ns
}

trap cleanup EXIT

setup_ns ns1 ns2

if ! ip link add veth0 netns "$ns1" type veth peer name veth0 netns "$ns2"; then
	echo "SKIP: Can't create veth device"
	exit $ksft_skip
fi

ip -net "$ns1" link set veth0 up
ip -net "$ns2" link set veth0 up
ip -net "$ns1" addr add dead:1::1/64 dev veth0 nodad
ip -net "$ns2" addr add dead:1::2/64 dev veth0 nodad
# packets sent to this address get a bad checksum
ip -net "$ns2" addr add dead:1::bad/64 dev veth0 nodad

if ! ip netns exec "$ns1" nft -f - <<EOF
table ip6 t {
	chain output {
		type filter hook output priority 0; policy accept;
		ip6 daddr dead:1::bad icmpv6 type { 152, 153 } icmpv6 checksum set 0x1
	}
}
EOF
then
	echo "SKIP: Could not load nft ruleset"
	exit $ksft_skip
fi

if ! ip netns exec "$ns2" nft -f - <<EOF
table ip6 t {
	counter untracked { }
	counter invalid { }
	counter other { }

	chain prerouting {
		type filter hook prerouting priority 0; policy accept;
		ip6 saddr != dead:1::1 accept
		icmpv6 type { nd-neighbor-solicit, nd-neighbor-advert } accept
		meta l4proto != icmpv6 accept
		ct state untracked counter name "untracked" accept
		ct state invalid counter name "invalid" accept
		counter name "other"
	}
}
EOF
then
	echo "SKIP: Could not load nft ruleset"
	exit $ksft_skip
fi

get_counters()
{
	local name

	for name in untracked invalid other; do
		echo -n "$name "
		ip netns exec "$ns2" nft list counter ip6 t "$name" |
			sed -n 's/.*packets \([0-9]*\) .*/\1/p'
	done | xargs
}

packet_seen()
{
	[ "$(get_counters)" != "untracked 0 invalid 0 other 0" ]
}

# send a 4 byte ICMPv6 message, the kernel fills in the checksum.
test_msg()
{
	local type="$1"
	local daddr="$2"
	local state="$3"
	local msg="$4"
	local expect="untracked 0 invalid 1 other 0"

	[ "$state" = "untracked" ] && expect="untracked 1 invalid 0 other 0"

	ip netns exec "$ns2" nft reset counters table ip6 t > /dev/null

	# shellcheck disable=SC2059
	printf "\\x$(printf %x "$type")\0\0\0" |
		ip netns exec "$ns1" socat -u STDIN "IP6-SENDTO:[$daddr]:58"

	busywait "$BUSYWAIT_TIMEOUT" packet_seen

	if [ "$(get_counters)" = "$expect" ]; then
		echo "PASS: $msg is $state"
	else
		echo "FAIL: $msg is not $state: $(get_counters)"
		ret=1
	fi
}

test_msg 152 dead:1::2 untracked "Multicast Router Solicitation"
test_msg 153 dead:1::2 untracked "Multicast Router Termination"
test_msg 152 dead:1::bad invalid "Multicast Router Solicitation with bad checksum"
test_msg 153 dead:1::bad invalid "Multicast Router Termination with bad checksum"
test_msg 151 dead:1::2 invalid "truncated Multicast Router Advertisement"
test_msg 128 dead:1::2 invalid "truncated echo request"
test_msg 131 dead:1::2 invalid "truncated MLD report"
test_msg 133 dead:1::2 invalid "truncated router solicitation"

exit $ret
