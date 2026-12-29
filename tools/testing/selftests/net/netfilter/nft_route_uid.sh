#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# A mark change in an OUTPUT route chain makes ip_route_me_harder() look up
# a new route.  The lookup must use the socket UID, not UID 0.

source lib.sh

checktool "nft --version" "run test without nft tool"
checktool "setpriv --version" "run test without setpriv"
checktool "ping -V" "run test without ping"

trap cleanup_all_ns EXIT

setup_ns ns

nft_ns()
{
	ip netns exec "$ns" nft "$@"
}

fail()
{
	echo "FAIL: $*"
	exit $ksft_fail
}

ip -n "$ns" link add app0 type dummy
ip -n "$ns" link set app0 up
ip -n "$ns" link add root0 type dummy
ip -n "$ns" link set root0 up
ip -n "$ns" addr add 192.0.2.1/32 dev app0
ip -n "$ns" route add 198.51.100.1/32 dev app0 src 192.0.2.1
ip -n "$ns" route add 198.51.100.1/32 dev root0 table 100
ip -n "$ns" rule add pref 100 uidrange 0-0 lookup 100
ip netns exec "$ns" sh -c "echo '0 65535' > /proc/sys/net/ipv4/ping_group_range"

nft_ns 'add table ip test'
nft_ns 'add chain ip test output { type route hook output priority mangle; }'
nft_ns 'add chain ip test post { type filter hook postrouting priority filter; }'
nft_ns 'add rule ip test post ip daddr 198.51.100.1 oifname "app0" counter'
nft_ns 'add rule ip test post ip daddr 198.51.100.1 oifname "root0" counter'

probe()
{
	local uid="$1"
	local rc=0

	# Dummy devices have no peer.  Only the outgoing echo request matters.
	ip netns exec "$ns" setpriv --reuid="$uid" --regid="$uid" --clear-groups \
		ping -4 -n -c 1 -W 1 198.51.100.1 >/dev/null || rc=$?
	case "$rc" in
	0|1) ;;
	*) echo "ping failed with exit status $rc" >&2; return 1 ;;
	esac
	nft_ns list chain ip test post
}

check_counters()
{
	local counters="$1"
	local app0="$2"
	local root0="$3"

	echo "$counters"
	echo "$counters" | grep -q "oifname \"app0\" counter packets $app0 " ||
		return 1
	echo "$counters" | grep -q "oifname \"root0\" counter packets $root0 " ||
		return 1
}

before=$(probe 1000) || fail "could not run unmarked UID 1000 probe"
check_counters "$before" 1 0 ||
	fail "unmarked UID 1000 packet did not use app0"

nft_ns 'add rule ip test output ip daddr 198.51.100.1 meta mark set 1 counter'

after=$(probe 1000) || fail "could not run marked UID 1000 probe"
nft_ns list chain ip test output | grep -q 'counter packets 1 ' ||
	fail "OUTPUT mark rule did not match"
check_counters "$after" 2 0 ||
	fail "marked UID 1000 packet did not keep the app0 route"

# The UID 0 rule must still be active for a root socket.
control=$(probe 0) || fail "could not run marked UID 0 probe"
nft_ns list chain ip test output | grep -q 'counter packets 2 ' ||
	fail "OUTPUT mark rule did not match the UID 0 probe"
check_counters "$control" 2 1 ||
	fail "marked UID 0 packet did not use root0"

echo "PASS: ip_route_me_harder() preserves the socket UID"
exit 0
