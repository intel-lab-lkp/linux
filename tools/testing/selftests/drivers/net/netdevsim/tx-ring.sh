#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Exercise netdevsim's modelled transmit ring: the queue stops when the
# modelled ring is full, the qdisc holds the excess, an explicitly written
# completion drains it, and a forced NETDEV_TX_BUSY is requeued (not dropped)
# and delivered later.

source "$(dirname "$0")/../../../net/lib.sh"

NETDEVSIM_PATH=/sys/bus/netdevsim
DEBUGFS_PATH=/sys/kernel/debug/netdevsim
DEV1_ID=$((256 + RANDOM % 256))
DEV2_ID=$((512 + RANDOM % 256))
DEV1=""
DEV2=""
RING=8

modprobe netdevsim 2>/dev/null || true

cleanup()
{
	[ -n "$DEV1" ] && tc qdisc del dev "$DEV1" root 2>/dev/null
	echo "$DEV1_ID" > "$NETDEVSIM_PATH/del_device" 2>/dev/null
	echo "$DEV2_ID" > "$NETDEVSIM_PATH/del_device" 2>/dev/null
}
trap cleanup EXIT

qlen()
{
	tc -s qdisc show dev "$DEV1" | sed -n 's/.* backlog [0-9]*b \([0-9]*\)p.*/\1/p'
}

send()
{
	local n=${1:-1}
	local i

	for ((i = 0; i < n; i++)); do
		echo x > /dev/udp/10.10.0.2/9
	done
}

drain()
{
	local i

	for ((i = 0; i < 64; i++)); do
		[ "$(qlen)" -eq 0 ] && return 0
		echo "$RING" > "$DEBUGFS_PATH/netdevsim$DEV1_ID/ports/0/tx_complete"
		sleep 0.02
	done

	[ "$(qlen)" -eq 0 ]
}

port_name()
{
	local id=$1
	local name
	local i

	# udev renames a new netdevsim port; the sysfs directory follows, so
	# wait for a name that actually exists under /sys/class/net.
	for ((i = 0; i < 20; i++)); do
		name=$(ls "$NETDEVSIM_PATH/devices/netdevsim$id/net/" 2>/dev/null | head -1)
		[ -n "$name" ] && [ -e "/sys/class/net/$name" ] && {
			echo "$name"
			return 0
		}
		sleep 0.1
	done

	return 1
}

echo "$DEV1_ID" > "$NETDEVSIM_PATH/new_device"
echo "$DEV2_ID" > "$NETDEVSIM_PATH/new_device"
check_err $? "failed to create the netdevsim devices"

DEV1=$(port_name "$DEV1_ID")
DEV2=$(port_name "$DEV2_ID")
check_err $? "failed to find the netdevsim ports"

exec {NETNS}</proc/self/ns/net
IF1=$(cat /sys/class/net/"$DEV1"/ifindex)
IF2=$(cat /sys/class/net/"$DEV2"/ifindex)
echo "$NETNS:$IF1 $NETNS:$IF2" > "$NETDEVSIM_PATH/link_device"
check_err $? "failed to link the netdevsim devices"

ip link set dev "$DEV1" up
ip link set dev "$DEV2" up
ip addr add 10.10.0.1/24 dev "$DEV1"
ip neigh add 10.10.0.2 lladdr 02:11:22:33:44:55 dev "$DEV1" nud permanent

tc qdisc add dev "$DEV1" root fq_codel limit 1000
check_err $? "failed to install the qdisc"

ethtool -G "$DEV1" tx "$RING"
check_err $? "failed to set the tx ring size"

# Fill the ring: the queue stops and the qdisc parks the excess.
send $((RING * 4))
sleep 0.2
[ "$(qlen)" -gt 0 ]
check_err $? "the qdisc parked nothing with a full ring"

# Completions free slots; the qdisc drains as they appear.
drain
check_err $? "the ring did not drain after the completions"

# A forced busy return leaves the skb to the qdisc, which requeues it.
echo 1 > "$DEBUGFS_PATH/netdevsim$DEV1_ID/ports/0/tx_busy"
send 1
sleep 0.2
[ "$(qlen)" -ge 1 ]
check_err $? "a forced NETDEV_TX_BUSY did not requeue the skb"

echo 0 > "$DEBUGFS_PATH/netdevsim$DEV1_ID/ports/0/tx_busy"
drain
check_err $? "the requeued skb did not drain"

exit "$EXIT_STATUS"
