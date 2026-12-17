#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Exercise netdevsim's modelled transmit ring.  A ring sized with ethtool -G
# must not change the behaviour of a caller that did not ask to hold it; with
# the tx_hold knob set, the queue stops when the ring runs out, the qdisc
# parks the excess, an explicitly written completion frees slots and delivers,
# and a forced NETDEV_TX_BUSY is requeued rather than dropped.  The last case
# clears tx_busy with no ring armed, which must still restart the queue.

source "$(dirname "$0")/../../../net/lib.sh"

NSIM_PATH=/sys/bus/netdevsim
DEBUGFS_PATH=/sys/kernel/debug/netdevsim
PORT=ports/0
RING=8
NS=txring

DEV1_ID=$((256 + RANDOM % 256))
DEV2_ID=$((512 + RANDOM % 256))
DEV1=""
DEV2=""
CREATED=""

cleanup()
{
	[ -n "$DEV1" ] && ip netns exec "$NS" tc qdisc del dev "$DEV1" root \
		2>/dev/null
	ip netns del "$NS" 2>/dev/null
	for id in $CREATED; do
		echo "$id" > "$NSIM_PATH/del_device" 2>/dev/null
	done
}
trap cleanup EXIT INT TERM

nsim()
{
	ip netns exec "$NS" "$@"
}

qlen()
{
	local q

	q=$(nsim tc -s qdisc show dev "$DEV1" | \
	    sed -n 's/.* backlog [0-9]*b \([0-9]*\)p.*/\1/p' | head -1)
	echo "${q:-0}"
}

requeues()
{
	local r

	r=$(nsim tc -s qdisc show dev "$DEV1" | \
	    sed -n 's/.* requeues \([0-9]*\).*/\1/p' | head -1)
	echo "${r:-0}"
}

tx_packets()
{
	nsim cat /sys/class/net/"$DEV1"/statistics/tx_packets
}

# wait_for_qlen <op> <value>: poll the qdisc backlog, true once it matches.
wait_for_qlen()
{
	local op=$1 want=$2 i

	for ((i = 0; i < 250; i++)); do
		[ "$(qlen)" "-$op" "$want" ] && return 0
		sleep 0.02
	done
	[ "$(qlen)" "-$op" "$want" ]
}

send()
{
	local n=$1

	nsim bash -c '
		i=0
		while [ "$i" -lt '"$n"' ]; do
			echo x > /dev/udp/10.10.0.2/9 || exit 1
			i=$((i + 1))
		done'
}

complete()
{
	echo "$RING" > "$DEBUGFS_PATH/netdevsim$DEV1_ID/$PORT/tx_complete" \
		2>/dev/null
}

# Drain the qdisc, then free whatever slots are still held.  The extra
# completions matter: the last batch of frames fills the ring again, so a
# backlog of zero alone does not mean the ring is empty.
drain()
{
	local i

	for ((i = 0; i < 250; i++)); do
		complete
		[ "$(qlen)" -eq 0 ] && break
		sleep 0.02
	done
	complete
	complete
	sleep 0.2
}

port_name()
{
	local id=$1 name

	name=$(find "$NSIM_PATH/devices/netdevsim$id/net" -maxdepth 1 \
		-type d ! -path "$NSIM_PATH/devices/netdevsim$id/net" \
		-exec basename {} \; 2>/dev/null | head -1)
	[ -n "$name" ] && echo "$name"
}

require_command ethtool
require_command tc

if [ ! -d "$NSIM_PATH" ] && ! modprobe netdevsim 2>/dev/null; then
	echo "SKIP: netdevsim is not available"
	exit $ksft_skip
fi

if [ ! -d "$DEBUGFS_PATH" ]; then
	echo "SKIP: debugfs is not mounted at $DEBUGFS_PATH"
	exit $ksft_skip
fi

RET=0
if echo "$DEV1_ID" > "$NSIM_PATH/new_device"; then
	CREATED="$DEV1_ID"
else
	check_err 1 "cannot create netdevsim$DEV1_ID"
fi
if echo "$DEV2_ID" > "$NSIM_PATH/new_device"; then
	CREATED="$CREATED $DEV2_ID"
else
	check_err 1 "cannot create netdevsim$DEV2_ID"
fi
log_test "create the netdevsim devices"

RET=0
command -v udevadm > /dev/null && udevadm settle
DEV1=$(port_name "$DEV1_ID")
DEV2=$(port_name "$DEV2_ID")
[ -n "$DEV1" ] && [ -n "$DEV2" ] || \
	check_err 1 "cannot find the netdevsim ports"
log_test "find the netdevsim ports"
[ $RET -eq 0 ] || exit "$EXIT_STATUS"

RET=0
ip netns add "$NS" || check_err 1 "cannot create the test namespace"
ip link set dev "$DEV1" netns "$NS" || check_err 1 "cannot move $DEV1"
ip link set dev "$DEV2" netns "$NS" || check_err 1 "cannot move $DEV2"
exec {NSFD}<"/var/run/netns/$NS"
IF1=$(nsim cat /sys/class/net/"$DEV1"/ifindex)
IF2=$(nsim cat /sys/class/net/"$DEV2"/ifindex)
echo "$NSFD:$IF1 $NSFD:$IF2" > "$NSIM_PATH/link_device" || \
	check_err 1 "cannot link the two ports"
log_test "set up an isolated namespace with two linked ports"
[ $RET -eq 0 ] || exit "$EXIT_STATUS"

# IPv6 duplicate address detection would emit unsolicited frames on these
# ports and land in the delivery counts below.
nsim sysctl -q -w net.ipv6.conf.all.disable_ipv6=1
nsim sysctl -q -w net.ipv6.conf.default.disable_ipv6=1
nsim ip link set dev "$DEV1" up
nsim ip link set dev "$DEV2" up
nsim ip addr add 10.10.0.1/24 dev "$DEV1"
nsim ip neigh add 10.10.0.2 lladdr 02:11:22:33:44:55 dev "$DEV1" nud permanent
# Let any remaining stack traffic (link-local setup, timers) settle before
# the first delivery baseline is taken.
sleep 0.5

RET=0
nsim tc qdisc add dev "$DEV1" root fq_codel limit 1000 || \
	check_err 1 "cannot install fq_codel (is CONFIG_NET_SCH_FQ_CODEL set?)"
log_test "install a qdisc that can hold the excess"
[ $RET -eq 0 ] || exit "$EXIT_STATUS"

# A ring sized by a plain -G must not park traffic: only tx_hold turns the
# modelled slots into backpressure.
RET=0
nsim ethtool -G "$DEV1" tx "$RING" || \
	check_err 1 "cannot set the tx ring size"
sleep 0.2
TX0=$(tx_packets)
send $((RING * 4)) || check_err 1 "cannot send"
wait_for_qlen eq 0 || check_err 1 "qlen stayed above zero: $(qlen)p"
sleep 0.2
TX1=$(tx_packets)
[ $((TX1 - TX0)) -lt $((RING * 4)) ] && \
	check_err 1 "only $((TX1 - TX0)) of $((RING * 4)) frames were delivered"
log_test "an armed ring does not park traffic while tx_hold is off"

# With the hold on, the queue stops at the ring size and the qdisc parks the
# rest; the frames are delivered only as completions are written.
RET=0
echo 1 > "$DEBUGFS_PATH/netdevsim$DEV1_ID/$PORT/tx_hold" || \
	check_err 1 "cannot set tx_hold"
sleep 0.2
TX0=$(tx_packets)
send $((RING * 4)) || check_err 1 "cannot send"
wait_for_qlen gt 0 || check_err 1 "the qdisc parked nothing with a full ring"
log_test "a held ring stops the queue and parks the excess"

RET=0
drain
[ "$(qlen)" -eq 0 ] || check_err 1 "the qdisc did not drain: $(qlen)p"
TX1=$(tx_packets)
[ $((TX1 - TX0)) -ne $((RING * 4)) ] && \
	check_err 1 "$((TX1 - TX0)) of $((RING * 4)) frames were delivered"
log_test "completions drain the ring and deliver every frame"

# A forced busy return leaves the skb with the qdisc, which requeues it; the
# requeue counter proves the BUSY path was taken, and clearing tx_busy must
# deliver the frame without a completion.
RET=0
echo 1 > "$DEBUGFS_PATH/netdevsim$DEV1_ID/$PORT/tx_busy" || \
	check_err 1 "cannot set tx_busy"
sleep 0.2
RQ0=$(requeues)
TX0=$(tx_packets)
send 1 || check_err 1 "cannot send"
wait_for_qlen gt 0 || check_err 1 "the busy return dropped the skb"
RQ1=$(requeues)
[ "$RQ1" -le "$RQ0" ] && check_err 1 "the skb was not requeued"
log_test "a forced NETDEV_TX_BUSY requeues the skb"

RET=0
echo 0 > "$DEBUGFS_PATH/netdevsim$DEV1_ID/$PORT/tx_busy" || \
	check_err 1 "cannot clear tx_busy"
wait_for_qlen eq 0 || check_err 1 "the requeued skb did not drain"
TX1=$(tx_packets)
[ $((TX1 - TX0)) -ne 1 ] && check_err 1 "the requeued skb was not delivered"
log_test "clearing tx_busy restarts the queue and delivers the skb"

# With no ring armed, tx_complete refuses the write, so clearing tx_busy is
# the only thing that can restart the stopped queue.
RET=0
nsim ethtool -G "$DEV1" tx 0 || check_err 1 "cannot disarm the tx ring"
echo 1 > "$DEBUGFS_PATH/netdevsim$DEV1_ID/$PORT/tx_busy" || \
	check_err 1 "cannot set tx_busy"
sleep 0.2
TX0=$(tx_packets)
send 1 || check_err 1 "cannot send"
wait_for_qlen gt 0 || check_err 1 "the busy return dropped the skb"
echo 0 > "$DEBUGFS_PATH/netdevsim$DEV1_ID/$PORT/tx_busy" || \
	check_err 1 "cannot clear tx_busy"
wait_for_qlen eq 0 || check_err 1 "the queue stayed stopped: $(qlen)p"
TX1=$(tx_packets)
[ $((TX1 - TX0)) -ne 1 ] && check_err 1 "the skb was not delivered"
log_test "clearing tx_busy restarts a queue with no ring armed"

# Releasing the hold must give the parked slots back.
RET=0
nsim ethtool -G "$DEV1" tx "$RING" || \
	check_err 1 "cannot re-arm the tx ring"
echo 1 > "$DEBUGFS_PATH/netdevsim$DEV1_ID/$PORT/tx_hold" || \
	check_err 1 "cannot set tx_hold"
sleep 0.2
TX0=$(tx_packets)
send $((RING * 2)) || check_err 1 "cannot send"
wait_for_qlen gt 0 || check_err 1 "the qdisc parked nothing with a full ring"
echo 0 > "$DEBUGFS_PATH/netdevsim$DEV1_ID/$PORT/tx_hold" || \
	check_err 1 "cannot clear tx_hold"
wait_for_qlen eq 0 || check_err 1 "qlen stayed above zero: $(qlen)p"
TX1=$(tx_packets)
[ $((TX1 - TX0)) -ne $((RING * 2)) ] && \
	check_err 1 "$((TX1 - TX0)) of $((RING * 2)) frames were delivered"
log_test "releasing the hold returns the parked slots"

exit "$EXIT_STATUS"
