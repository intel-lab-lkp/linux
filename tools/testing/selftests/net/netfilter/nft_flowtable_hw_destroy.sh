#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Once the hardware rule of a flow is destroyed, no more hardware offload work
# must be queued for it. The flow is removed from the flowtable later, by the
# garbage collector, which can still find it in the meantime.
#
# A TCP flow with a FIN has its hardware rule destroyed while it stays in the
# flowtable until it expires. Check the workqueues used for the offload work,
# which the netdevsim devices of the flowtable do not otherwise show.
#
# ns1 <-> (nsim) nsr1 (nsim) <-> ns2

source lib.sh

ret=0
tracing=/sys/kernel/tracing
trace_mounted=0
tmpfile=$(mktemp)
nsim_ids=""

checktool "nft --version" "run test without nft tool"
checktool "socat -h" "run test without socat"

cleanup() {
	if [ -d "$tracing/events/workqueue" ]; then
		echo 0 > "$tracing/events/workqueue/workqueue_queue_work/enable"
		echo > "$tracing/trace"
	fi
	[ "$trace_mounted" -eq 1 ] && umount "$tracing"
	ip netns pids "$ns1" 2>/dev/null | xargs -r kill 2>/dev/null
	ip netns pids "$ns2" 2>/dev/null | xargs -r kill 2>/dev/null
	cleanup_all_ns
	for id in $nsim_ids; do
		cleanup_netdevsim "$id"
	done
	rm -f "$tmpfile"
}

trap cleanup EXIT

setup_ns ns1 ns2 nsr1

if [ ! -d "$tracing/events/workqueue" ]; then
	mount -t tracefs nodev "$tracing" 2>/dev/null && trace_mounted=1
fi
if [ ! -d "$tracing/events/workqueue/workqueue_queue_work" ]; then
	echo "SKIP: workqueue tracepoints are not available"
	exit $ksft_skip
fi

modprobe -q netdevsim
if [ ! -d /sys/bus/netdevsim ]; then
	echo "SKIP: netdevsim is not available"
	exit $ksft_skip
fi

nsim_new() {
	local id="$1" ns="$2" name

	echo "$id 1" > /sys/bus/netdevsim/new_device || return 1
	nsim_ids="$nsim_ids $id"
	name=$(ls /sys/bus/netdevsim/devices/netdevsim"$id"/net)
	ip link set "$name" name "nsim$id" netns "$ns" || return 1
	echo "nsim$id"
}

nsim_ifindex() {
	ip netns exec "$1" cat /sys/class/net/"$2"/ifindex
}

base=$((256 + RANDOM % 128 * 4))
a1=$(nsim_new "$base" "$ns1") || exit $ksft_skip
a2=$(nsim_new $((base + 1)) "$nsr1") || exit $ksft_skip
b1=$(nsim_new $((base + 2)) "$nsr1") || exit $ksft_skip
b2=$(nsim_new $((base + 3)) "$ns2") || exit $ksft_skip

# Link the peers: netdevsim takes a netns file descriptor and an ifindex.
exec {fd1}</var/run/netns/"$ns1"
exec {fdr}</var/run/netns/"$nsr1"
exec {fd2}</var/run/netns/"$ns2"

link=/sys/bus/netdevsim/link_device
if ! echo "$fd1:$(nsim_ifindex "$ns1" "$a1") $fdr:$(nsim_ifindex "$nsr1" "$a2")" > $link ||
   ! echo "$fdr:$(nsim_ifindex "$nsr1" "$b1") $fd2:$(nsim_ifindex "$ns2" "$b2")" > $link; then
	echo "SKIP: Could not link the netdevsim devices"
	exit $ksft_skip
fi

ip -net "$ns1" link set "$a1" up
ip -net "$nsr1" link set "$a2" up
ip -net "$nsr1" link set "$b1" up
ip -net "$ns2" link set "$b2" up

ip -net "$ns1" addr add 10.0.1.2/24 dev "$a1"
ip -net "$nsr1" addr add 10.0.1.1/24 dev "$a2"
ip -net "$nsr1" addr add 10.0.2.1/24 dev "$b1"
ip -net "$ns2" addr add 10.0.2.2/24 dev "$b2"
ip -net "$ns1" route add 10.0.2.0/24 via 10.0.1.1
ip -net "$ns2" route add 10.0.1.0/24 via 10.0.2.1
ip netns exec "$nsr1" sysctl -q net.ipv4.conf.all.forwarding=1

# The statistics of a flow are polled once a tenth of its timeout went by, and
# the flow must stay around for longer than that after it is closed.
ip netns exec "$nsr1" sysctl -q net.netfilter.nf_flowtable_tcp_timeout=20

if ! ip netns exec "$nsr1" nft -f - <<EOF
table inet filter {
	flowtable ft {
		hook ingress priority 0
		devices = { $a2, $b1 }
		flags offload
	}

	chain forward {
		type filter hook forward priority 0; policy accept
		ip protocol tcp ct state established flow add @ft
	}
}
EOF
then
	echo "SKIP: Could not load a hardware offload flowtable"
	exit $ksft_skip
fi

if ! ip netns exec "$ns1" ping -q -c 1 -W 2 10.0.2.2 > /dev/null; then
	echo "SKIP: no connectivity through the netdevsim devices"
	exit $ksft_skip
fi

ip netns exec "$ns2" socat -u TCP-LISTEN:12345,reuseaddr /dev/null &
sleep 1

echo 1 > "$tracing/events/workqueue/workqueue_queue_work/enable"
echo > "$tracing/trace"

# Send data for the flow to be offloaded, then close the connection.
(for _ in 1 2 3 4 5 6; do echo data; sleep 0.3; done) | \
	ip netns exec "$ns1" socat -u - TCP:10.0.2.2:12345

# The garbage collector runs every second: let it destroy the hardware rule,
# and go through the flow a few more times before it expires.
sleep 8

cat "$tracing/trace" > "$tmpfile"
echo 0 > "$tracing/events/workqueue/workqueue_queue_work/enable"

destroy=$(grep -n "workqueue=nf_ft_offload_del" "$tmpfile" | head -n 1 | cut -d: -f1)
if [ -z "$destroy" ]; then
	echo "SKIP: the hardware rule of the flow was not destroyed"
	exit $ksft_skip
fi

late=$(tail -n +"$((destroy + 1))" "$tmpfile" | grep -c "workqueue=nf_ft_offload_\(stats\|add\)")
if [ "$late" -ne 0 ]; then
	echo "FAIL: $late offload work items were queued after the hardware rule was destroyed"
	ret=1
else
	echo "PASS: no offload work was queued after the hardware rule was destroyed"
fi

exit $ret
