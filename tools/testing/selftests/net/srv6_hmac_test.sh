#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# SRv6 HMAC receive-path test.
#
# Test 1: kernel encap + HMAC is delivered.
# Test 2: kernel encap.red + HMAC is delivered.
# Test 3: an SRH without HMAC is dropped when seg6_require_hmac=1.
# Test 4: a signed SRH with Segments Left > Last Entry + 1 is dropped,
#         Ip6InHdrErrors increases and an ICMPv6 Parameter Problem with
#         Code 0 and Pointer 43 (Segments Left) is returned.
# Test 5: an SRH with Last Entry > (Hdr Ext Len / 2) - 1 and no HMAC TLV is
#         dropped by the first condition of the same check (require_hmac=0),
#         with the same ICMPv6 Parameter Problem.
#
# Only iproute2 and the Python 3 standard library are used.

set -u

KSFT_SKIP=4
SUFFIX="$$-$RANDOM"
ns_tx="srv6hmac-tx-$SUFFIX"
ns_rx="srv6hmac-rx-$SUFFIX"
ns_dst="srv6hmac-dst-$SUFFIX"
veth_tx="a$SUFFIX"
veth_rx0="b$SUFFIX"
veth_rx1="c$SUFFIX"
veth_dst="d$SUFFIX"
SID="2001:db8:aa::1"
INNER="2001:db8:2::2"
SECRET="srv6-hmac-selftest"
TMPDIR=$(mktemp -d)
TXMAC=""
RXMAC0=""
RXMAC1=""
DSTMAC=""

cleanup()
{
	ip netns del "$ns_tx" 2>/dev/null
	ip netns del "$ns_rx" 2>/dev/null
	ip netns del "$ns_dst" 2>/dev/null
	rm -rf "$TMPDIR"
}
trap cleanup EXIT

skip()
{
	echo "1..0 # SKIP $*"
	exit $KSFT_SKIP
}

command -v ip >/dev/null 2>&1 || skip "ip command not found"
command -v python3 >/dev/null 2>&1 || skip "python3 not found"

ip netns del "$ns_tx" 2>/dev/null
ip netns del "$ns_rx" 2>/dev/null
ip netns del "$ns_dst" 2>/dev/null
ip netns add "$ns_tx" 2>/dev/null || skip "cannot create netns"
ip netns add "$ns_rx" 2>/dev/null || skip "cannot create netns"
ip netns add "$ns_dst" 2>/dev/null || skip "cannot create netns"

if ! printf '%s\n' "$SECRET" | ip netns exec "$ns_rx" ip sr hmac set 1 sha256 >/dev/null 2>&1; then
	skip "SRv6 HMAC support not available"
fi

ip link add "$veth_tx" type veth peer name "$veth_rx0"
ip link add "$veth_rx1" type veth peer name "$veth_dst"
ip link set "$veth_tx" netns "$ns_tx"
ip link set "$veth_rx0" netns "$ns_rx"
ip link set "$veth_rx1" netns "$ns_rx"
ip link set "$veth_dst" netns "$ns_dst"
for n in "$ns_tx" "$ns_rx" "$ns_dst"; do
	ip -n "$n" link set lo up
done
ip -n "$ns_tx" link set "$veth_tx" up
ip -n "$ns_rx" link set "$veth_rx0" up
ip -n "$ns_rx" link set "$veth_rx1" up
ip -n "$ns_dst" link set "$veth_dst" up

TXMAC=$(ip -n "$ns_tx" link show "$veth_tx" | awk '/link\/ether/ {print $2}')
RXMAC0=$(ip -n "$ns_rx" link show "$veth_rx0" | awk '/link\/ether/ {print $2}')
RXMAC1=$(ip -n "$ns_rx" link show "$veth_rx1" | awk '/link\/ether/ {print $2}')
DSTMAC=$(ip -n "$ns_dst" link show "$veth_dst" | awk '/link\/ether/ {print $2}')

ip -n "$ns_tx" addr add 2001:db8:1::1/64 nodad dev "$veth_tx"
ip -n "$ns_rx" addr add 2001:db8:1::2/64 nodad dev "$veth_rx0"
ip -n "$ns_rx" addr add "$SID"/128 nodad dev "$veth_rx0"
ip -n "$ns_rx" addr add 2001:db8:2::1/64 nodad dev "$veth_rx1"
ip -n "$ns_dst" addr add "$INNER"/64 nodad dev "$veth_dst"

ip -n "$ns_tx" neigh add 2001:db8:1::2 lladdr "$RXMAC0" dev "$veth_tx" nud permanent
ip -n "$ns_tx" neigh add "$SID" lladdr "$RXMAC0" dev "$veth_tx" nud permanent
ip -n "$ns_rx" neigh add 2001:db8:1::1 lladdr "$TXMAC" dev "$veth_rx0" nud permanent
ip -n "$ns_rx" neigh add "$INNER" lladdr "$DSTMAC" dev "$veth_rx1" nud permanent
ip -n "$ns_dst" neigh add 2001:db8:2::1 lladdr "$RXMAC1" dev "$veth_dst" nud permanent

ip netns exec "$ns_rx" sysctl -qw net.ipv6.conf.all.forwarding=1
ip netns exec "$ns_rx" sysctl -qw net.ipv6.conf.all.seg6_enabled=1
ip netns exec "$ns_rx" sysctl -qw net.ipv6.conf."$veth_rx0".seg6_enabled=1
ip netns exec "$ns_rx" sysctl -qw net.ipv6.conf."$veth_rx0".seg6_require_hmac=1
ip netns exec "$ns_tx" sysctl -qw net.ipv6.conf.all.seg6_enabled=1
ip netns exec "$ns_tx" sysctl -qw net.ipv6.conf."$veth_tx".seg6_enabled=1
printf '%s\n' "$SECRET" | ip netns exec "$ns_tx" ip sr hmac set 1 sha256 >/dev/null 2>&1

ip -n "$ns_dst" -6 route add 2001:db8:1::/64 via 2001:db8:2::1 dev "$veth_dst" 2>/dev/null
ip -n "$ns_tx" -6 route add "$SID"/128 dev "$veth_tx"

pass=0
fail=0
ok()  { echo "ok $1 - $2"; pass=$((pass + 1)); }
nok() { echo "not ok $1 - $2"; fail=$((fail + 1)); }

flush_routes()
{
	ip -n "$ns_tx" -6 route flush dev "$veth_tx" 2>/dev/null
	ip -n "$ns_tx" -6 route add 2001:db8:1::/64 dev "$veth_tx" 2>/dev/null
	ip -n "$ns_tx" -6 route add "$SID"/128 dev "$veth_tx" 2>/dev/null
}

run_icmp_listener()   # iface outfile seconds
{
	ip netns exec "$ns_tx" python3 - "$1" "$2" "$3" <<'PY' &
import socket, struct, sys, time
iface, out, dur = sys.argv[1], sys.argv[2], float(sys.argv[3])
s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(0x86dd))
s.bind((iface, 0))
s.settimeout(0.3)
end = time.time() + dur
n = 0
while time.time() < end:
    try:
        f = s.recv(65535)
    except socket.timeout:
        continue
    if len(f) < 14 + 40 + 8:
        continue
    if f[12:14] != b'\x86\xdd' or f[14+6] != 58:
        continue
    icmp = f[14+40:]
    if icmp[0] == 4 and icmp[1] == 0 and struct.unpack('!I', icmp[4:8])[0] == 43:
        n += 1
open(out, 'w').write(str(n))
PY
}

run_fwd_listener()    # iface outfile seconds target
{
	ip netns exec "$ns_dst" python3 - "$1" "$2" "$3" "$4" <<'PY' &
import socket, struct, sys, time
iface, out, dur = sys.argv[1], sys.argv[2], float(sys.argv[3])
target = socket.inet_pton(socket.AF_INET6, sys.argv[4])
s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(0x86dd))
s.bind((iface, 0))
s.settimeout(0.3)
end = time.time() + dur
n = 0
while time.time() < end:
    try:
        f = s.recv(65535)
    except socket.timeout:
        continue
    if len(f) < 14 + 40:
        continue
    if f[12:14] != b'\x86\xdd':
        continue
    if f[14+24:14+40] == target:
        n += 1
open(out, 'w').write(str(n))
PY
}

hdrerrors()
{
	ip netns exec "$ns_rx" cat /proc/net/snmp6 2>/dev/null |
		awk '$1 == "Ip6InHdrErrors" {print $2; exit}'
}

# 1. encap + HMAC
flush_routes
ip -n "$ns_tx" -6 route add "$INNER"/128 encap seg6 mode encap \
	segs "$SID" hmac 1 src 2001:db8:1::1 dev "$veth_tx" 2>/dev/null
ip netns exec "$ns_tx" ping -6 -I 2001:db8:1::1 -c 1 -W 1 "$INNER" >/dev/null 2>&1
if ip netns exec "$ns_tx" ping -6 -I 2001:db8:1::1 -c 1 -W 2 "$INNER" >/dev/null 2>&1; then
	ok 1 "encap with HMAC is delivered"
else
	nok 1 "encap with HMAC is delivered"
fi

# 2. encap.red + HMAC
flush_routes
ip -n "$ns_tx" -6 route add "$INNER"/128 encap seg6 mode encap.red \
	segs "$SID" hmac 1 src 2001:db8:1::1 dev "$veth_tx" 2>/dev/null
ip netns exec "$ns_tx" ping -6 -I 2001:db8:1::1 -c 1 -W 1 "$INNER" >/dev/null 2>&1
if ip netns exec "$ns_tx" ping -6 -I 2001:db8:1::1 -c 1 -W 2 "$INNER" >/dev/null 2>&1; then
	ok 2 "encap.red with HMAC is delivered"
else
	nok 2 "encap.red with HMAC is delivered"
fi

# 3. SRH without HMAC is dropped when seg6_require_hmac=1
flush_routes
ip -n "$ns_tx" -6 route add "$INNER"/128 encap seg6 mode encap \
	segs "$SID" src 2001:db8:1::1 dev "$veth_tx" 2>/dev/null
if ip netns exec "$ns_tx" ping -6 -I 2001:db8:1::1 -c 1 -W 2 "$INNER" >/dev/null 2>&1; then
	nok 3 "SRH without HMAC is dropped when seg6_require_hmac=1"
else
	ok 3 "SRH without HMAC is dropped when seg6_require_hmac=1"
fi

# helper: send raw SRH, listen for ICMP and forwarded packet
run_raw_case()
{
	local name=$1 sid=$2 hdrlen=$3 sl=$4 last=$5 flags=$6 body=$7 require=$8
	local icmpf="$TMPDIR/icmp-$name" fwdf="$TMPDIR/fwd-$name"
	local before after
	for i in all "$veth_rx0"; do
		ip netns exec "$ns_rx" sysctl -qw net.ipv6.conf.$i.seg6_require_hmac="$require"
	done
	before=$(hdrerrors)
	run_icmp_listener "$veth_tx" "$icmpf" 4
	run_fwd_listener "$veth_dst" "$fwdf" 4 "$INNER"
	sleep 1
	ip netns exec "$ns_tx" python3 - "$veth_tx" "$sid" "$hdrlen" "$sl" \
		"$last" "$flags" "$body" "$TXMAC" "$RXMAC0" <<'PY'
import socket, struct, sys
iface, sid, hdrlen, sl, last, flags, body, txmac, rxmac = sys.argv[1:10]
hdrlen = int(hdrlen); sl = int(sl); last = int(last); flags = int(flags)
def a6(s): return socket.inet_pton(socket.AF_INET6, s)
srh = struct.pack('!BBBBBBH', 59, hdrlen, 4, sl, last, flags, 0)
srh += bytes.fromhex(body)
outer = struct.pack('!IHBB', 6 << 28, len(srh), 43, 64) + a6('2001:db8:1::1') + a6(sid) + srh
f = struct.pack('!6s6sH', bytes.fromhex(rxmac.replace(':', '')),
                bytes.fromhex(txmac.replace(':', '')), 0x86dd) + outer
s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW); s.bind((iface, 0))
for _ in range(3): s.send(f)
PY
	sleep 4
	after=$(hdrerrors)
	[ -f "$icmpf" ] || echo 0 > "$icmpf"
	[ -f "$fwdf" ] || echo 0 > "$fwdf"
	echo "RAW $name icmp=$(cat "$icmpf") fwd=$(cat "$fwdf") hdrerrors=$((after - before))"
	RAW_NAME=$name
	RAW_ICMP=$(cat "$icmpf")
	RAW_FWD=$(cat "$fwdf")
	RAW_ERR=$((after - before))
}

# 4. signed SRH with SL > Last Entry + 1 (valid HMAC, require_hmac=1)
# body: SID(16) + target(16) + TLV(40), hdrlen=9
BODY_SL=$(python3 - <<'PY'
import hashlib, hmac, struct, socket
def a6(s): return socket.inet_pton(socket.AF_INET6, s)
sid = a6('2001:db8:aa::1'); target = a6('2001:db8:2::2')
text = a6('2001:db8:1::1') + bytes([0, 8]) + struct.pack('!I', 1) + sid
mac = hmac.new(b'srv6-hmac-selftest', text, hashlib.sha256).digest()
body = struct.pack('!BBBBBBH', 59, 9, 4, 2, 0, 8, 0) + sid + target
body += struct.pack('!BBHI', 5, 38, 0, 1) + mac
# strip the 8-byte SRH header: the helper adds it
print(body[8:].hex())
PY
)
run_raw_case sl2 "2001:db8:aa::1" 9 2 0 8 "$BODY_SL" 1
if [ "$RAW_ICMP" -gt 0 ] && [ "$RAW_FWD" -eq 0 ] && [ "$RAW_ERR" -gt 0 ]; then
	ok 4 "SL > Last Entry + 1 is dropped with ICMPv6 Parameter Problem"
else
	nok 4 "SL check failed (icmp=$RAW_ICMP fwd=$RAW_FWD err=$RAW_ERR)"
fi

# 5. Last Entry > (Hdr Ext Len / 2) - 1, SL=2, no HMAC TLV, require_hmac=0
# hdrlen=6 (56 bytes): segment[0] + 32 bytes; Last Entry=3 is invalid.
BODY_LE=$(python3 - <<'PY'
import struct, socket
def a6(s): return socket.inet_pton(socket.AF_INET6, s)
sid = a6('2001:db8:aa::1')
body = struct.pack('!BBBBBBH', 59, 6, 4, 2, 3, 0, 0) + sid + b'\x00' * 32
print(body[8:].hex())
PY
)
run_raw_case le "2001:db8:aa::1" 6 2 3 0 "$BODY_LE" 0
if [ "$RAW_ICMP" -gt 0 ] && [ "$RAW_ERR" -gt 0 ]; then
	ok 5 "Last Entry > (Hdr Ext Len / 2) - 1 is dropped with ICMPv6 Parameter Problem"
else
	nok 5 "Last Entry check failed (icmp=$RAW_ICMP err=$RAW_ERR)"
fi

echo "1..5"
[ "$fail" -eq 0 ]
