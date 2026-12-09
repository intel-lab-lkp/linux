#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# This test checks that an SRv6 endpoint mirrors a packet with the OAM
# flag set to a psample listener before executing its local SID behavior.
#
# Network topology
# ================
#
# +------------------------+                 +------------------------+
# |           hs           |                 |           rt           |
# |                        |                 |                        |
# | veth-hs (fd00::1/64)   +-----------------+ veth-rt (fd00::2/64)  |
# | egress: set O-flag     |                 | seg6_oam=1 on veth-rt  |
# |                        |                 | psample listener       |
# +------------------------+                 +------------------------+
#
# Routes and OAM marking
# ======================
#
# hs sends one ICMPv6 Echo Request to cafe::2 using this inline policy:
#
#   cafe::2/128 encap seg6 oam mode inline segs fc00::1,fc00::2
#       via fd00::2 dev veth-hs
#
# Inline insertion makes the original destination the final SID. The
# O-flag is set via ip link command.
#
# rt installs two seg6local routes on veth-rt:
#
#   fc00::1/128 encap seg6local action End
#   fc00::2/128 encap seg6local action End
#
# Expected samples
# ================
#
# The listener subscribes to psample in rt before hs sends the request.
# It expects two samples, one before each End action:
#
#   Current destination   Segments Left
#   fc00::1               2
#   fc00::2               1
#
# Both samples must contain the Echo Request from fd00::1, the ingress
# ifindex of veth-rt, a timestamp, and the same SRH SID list. The listener
# prints the SIDs in wire order: cafe::2, fc00::2, fc00::1.
#
# The test checks sample delivery. cafe::2 is used only as the probe
# destination, so an Echo Reply is optional.

test_dir=$(dirname "$(readlink -f "$0")")
source "$test_dir/lib.sh"

for cmd in ip ping; do
	if ! command -v "$cmd" >/dev/null; then
		echo "SKIP: $cmd is required"
		exit "$ksft_skip"
	fi
done

if ! ip route help 2>&1 | grep -qo " oam "; then
	echo "SKIP: iproute2 SRv6 OAM support is required"
	exit "$ksft_skip"
fi

if [[ $EUID -ne 0 || ! -e /proc/sys/net/ipv6/conf/all/seg6_oam ]]; then
	echo "SKIP: root and SRv6 OAM support are required"
	exit "$ksft_skip"
fi

LOG_FILE=$(mktemp /tmp/srv6_oam.XXXXXX)
listener=

listener_ready()
{
	grep -qx Ready "$LOG_FILE" || ! kill -0 "$listener" 2>/dev/null
}

cleanup()
{
	if [ -n "$listener" ]; then
		kill "$listener" 2>/dev/null || true
		wait "$listener" 2>/dev/null || true
	fi
	rm -f "$LOG_FILE"
	cleanup_all_ns
}
trap cleanup EXIT

set -e
setup_ns hs rt
# shellcheck disable=SC2154 # variables assigned by setup_ns
ip -n "$hs" link add veth-hs type veth peer name veth-rt netns "$rt"
ip -n "$hs" link set veth-hs up
ip -n "$rt" link set veth-rt up
ip -n "$hs" -6 addr add fd00::1/64 dev veth-hs nodad
ip -n "$rt" -6 addr add fd00::2/64 dev veth-rt nodad
ip -n "$rt" -6 addr add cafe::2/64 dev lo nodad

ip -n "$hs" -6 route add fc00::/64 via fd00::2 dev veth-hs
# Set the oam(O-flag) with inline insertion.
ip -n "$hs" -6 route add cafe::2/128 encap seg6 oam mode inline \
	segs fc00::1,fc00::2 via fd00::2 dev veth-hs

ip netns exec "$rt" sysctl -qw net.ipv6.conf.all.forwarding=1
ip -n "$rt" -6 route add fc00::1/128 encap seg6local action End dev veth-rt
ip -n "$rt" -6 route add fc00::2/128 encap seg6local action End dev veth-rt
ip netns exec "$rt" sysctl -qw net.ipv6.conf.veth-rt.seg6_oam=1

ip netns exec "$rt" "$test_dir/srv6_oam_listener" > "$LOG_FILE" &
listener=$!

if ! slowwait 3 listener_ready; then
	echo "FAIL: psample listener did not become ready"
	exit "$ksft_fail"
fi

# cafe::2 is only a destination for the probe. Ping exits with status 1
# when there is no echo reply. The listener determines the test result.
ip netns exec "$hs" ping -6 -n -c 1 -W 1 -I fd00::1 cafe::2 &> /dev/null || true

wait "$listener"
listener=

cat "$LOG_FILE"

if grep -q "src=fd00::1 dst=fc00::1" "$LOG_FILE" &&
	grep -q "src=fd00::1 dst=fc00::2" "$LOG_FILE"; then
	echo "PASS: received psample messages for both End SIDs"
	exit "$ksft_pass"
else
	echo "FAIL: received psample messages for both End SIDs"
	exit "$ksft_fail"
fi
