#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Check the conntrack timeout of a GRE flow once its flowtable entry is
# removed. A GRE flow is offloaded with the timeout of its conntrack entry set
# to a day, which is restored to the GRE timeout when the flow is torn down.
#
# ns1 (10.0.1.2) <-> nsr1 (10.0.1.1, 10.0.2.1) <-> ns2 (10.0.2.2)
#
# A GRE tunnel connects ns1 and ns2, and nsr1 offloads the tunnel's flow.

source lib.sh

ret=0

checktool "nft --version" "run test without nft tool"
checktool "conntrack --version" "run test without conntrack tool"

setup_ns ns1 ns2 nsr1

cleanup() {
	cleanup_all_ns
}

trap cleanup EXIT

ip link add veth0 netns "$nsr1" type veth peer name eth0 netns "$ns1"
ip link add veth1 netns "$nsr1" type veth peer name eth0 netns "$ns2"

ip -net "$nsr1" link set veth0 up
ip -net "$nsr1" link set veth1 up
ip -net "$nsr1" addr add 10.0.1.1/24 dev veth0
ip -net "$nsr1" addr add 10.0.2.1/24 dev veth1
ip netns exec "$nsr1" sysctl -q net.ipv4.conf.all.forwarding=1

ip -net "$ns1" link set eth0 up
ip -net "$ns1" addr add 10.0.1.2/24 dev eth0
ip -net "$ns1" route add 10.0.2.0/24 via 10.0.1.1

ip -net "$ns2" link set eth0 up
ip -net "$ns2" addr add 10.0.2.2/24 dev eth0
ip -net "$ns2" route add 10.0.1.0/24 via 10.0.2.1

if ! ip -net "$ns1" link add gre1 type gre local 10.0.1.2 remote 10.0.2.2 2>/dev/null; then
	echo "SKIP: Could not create a GRE tunnel"
	exit $ksft_skip
fi
ip -net "$ns2" link add gre1 type gre local 10.0.2.2 remote 10.0.1.2

ip -net "$ns1" addr add 192.168.100.1/30 dev gre1
ip -net "$ns1" link set gre1 up
ip -net "$ns2" addr add 192.168.100.2/30 dev gre1
ip -net "$ns2" link set gre1 up

if ! ip netns exec "$nsr1" nft -f - <<EOF
table inet filter {
	flowtable ft {
		hook ingress priority 0
		devices = { veth0, veth1 }
	}

	chain forward {
		type filter hook forward priority 0; policy accept
		ip protocol gre ct state established flow add @ft
	}
}
EOF
then
	echo "SKIP: Could not load the flowtable ruleset"
	exit $ksft_skip
fi

# The timeout of an offloaded entry is not shown by the conntrack tool.
gre_entry_offloaded()
{
	ip netns exec "$nsr1" conntrack -L -p gre 2>/dev/null | grep -q OFFLOAD
}

gre_entry_timeout()
{
	ip netns exec "$nsr1" conntrack -L -p gre 2>/dev/null | \
		sed -n 's/^gre *47 \([0-9]*\) .*/\1/p' | head -n 1
}

gre_ping()
{
	ip netns exec "$ns1" ping -q -c 1 -W 1 192.168.100.2 > /dev/null
}

if ! gre_ping; then
	echo "FAIL: no connectivity through the GRE tunnel"
	exit 1
fi

# Keep sending, the flow needs a packet after the entry is established.
offloaded=0
for i in $(seq 1 10); do
	gre_ping
	if gre_entry_offloaded; then
		offloaded=1
		break
	fi
	sleep 0.5
done

if [ "$offloaded" -eq 0 ]; then
	echo "SKIP: The GRE flow was not offloaded"
	exit $ksft_skip
fi

# The entry has the timeout of an offloaded flow: remove the flowtable, which
# tears down its flows. Nothing else refreshes the conntrack entry.
if ! ip netns exec "$nsr1" nft delete table inet filter; then
	echo "FAIL: could not remove the flowtable"
	exit 1
fi

if gre_entry_offloaded; then
	echo "FAIL: the GRE entry is still marked as offloaded"
	ret=1
fi

timeout=$(gre_entry_timeout)
max=$(ip netns exec "$nsr1" sysctl -n net.netfilter.nf_conntrack_gre_timeout_stream 2>/dev/null)
[ -z "$max" ] && max=180

if [ -z "$timeout" ]; then
	echo "FAIL: no conntrack entry for the GRE flow"
	ret=1
elif [ "$timeout" -gt "$max" ]; then
	echo "FAIL: the GRE entry timeout is $timeout seconds after teardown, expected at most $max"
	ret=1
else
	echo "PASS: the GRE entry timeout was restored to $timeout seconds"
fi

exit $ret
