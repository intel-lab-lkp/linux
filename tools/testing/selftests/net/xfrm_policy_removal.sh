#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Test that removing an xfrm policy invalidates the routes that sockets
# cached while it was in place.
#
# An allow policy without templates exempts UDP to one port from an ESP
# policy with a lower priority. A connected UDP socket sends a datagram
# through the allow policy, caching a plain route, then the allow policy is
# deleted, deleted by index, expires or is flushed, and the socket sends
# again. The datagrams sent after the removal must be encrypted, as counted
# by the SA. For the flush, the output default is block instead of the ESP
# policy, so these sends must fail.

source lib.sh

NS=""
SRC=""
DST=""
PORT=5002
COUNT=10
KEY=0x0102030405060708090a0b0c0d0e0f1011121314

cleanup() {
	stop_sender
	cleanup_all_ns
}

trap cleanup EXIT

# setup creates the namespace, a dummy device with the IPv$1 sender
# address and the state and policies for removal $2.
setup() {
	local family=$1
	local mode=$2
	local plen=24
	local limit=()

	SRC=10.0.0.1
	DST=10.0.0.2
	if [ "$family" = 6 ]; then
		SRC=2001:db8::1
		DST=2001:db8::2
		plen=64
	fi

	setup_ns NS || return "$ksft_skip"
	# The datagrams only need to leave the sender: a dummy device drops
	# them and needs no neighbour resolution for the peer.
	ip -n "$NS" link add dummy0 type dummy || return "$ksft_skip"
	# No link-local address: adding its routes would advance the route
	# generation and hide a missing invalidation.
	ip -n "$NS" link set dummy0 addrgenmode none
	ip -n "$NS" link set dummy0 up
	ip -n "$NS" addr add "$SRC/$plen" dev dummy0 nodad

	# The SA that the ESP policy requires. Its packet counter tells
	# which datagrams were encrypted.
	ip -n "$NS" xfrm state add src "$SRC" dst "$DST" proto esp spi 0x1000 \
		reqid 1 mode transport aead 'rfc4106(gcm(aes))' "$KEY" 128 ||
		return "$ksft_skip"
	if [ "$mode" = flush ]; then
		# A flush also removes the ESP policy, so rely on the output
		# default instead.
		ip -n "$NS" xfrm policy setdefault in accept fwd accept \
			out block || return "$ksft_skip"
	else
		ip -n "$NS" xfrm policy add src "$SRC" dst "$DST" dir out \
			priority 100 tmpl src "$SRC" dst "$DST" proto esp \
			reqid 1 mode transport
	fi
	# The allow policy, which takes precedence for the test port.
	if [ "$mode" = expire ]; then
		limit=(limit time-hard 1)
	fi
	ip -n "$NS" xfrm policy add src "$SRC" dst "$DST" proto udp \
		dport "$PORT" dir out priority 10 action allow "${limit[@]}"
}

# sender runs in the namespace and keeps one UDP socket connected to
# $1 port $2, so that the route it caches survives across the removal.
# For each count it reads, it sends that many datagrams and prints how
# many sends failed.
# shellcheck disable=SC2329 # run in the namespace through declare -f
sender() {
	local fails
	local n
	local i

	exec 3>"/dev/udp/$1/$2" || exit 1
	while read -r n; do
		fails=0
		for ((i = 0; i < n; i++)); do
			echo >&3 2>/dev/null || fails=$((fails + 1))
		done
		echo "$fails"
	done
}

start_sender() {
	coproc SENDER {
		ip netns exec "$NS" bash -c \
			"$(declare -f sender); sender $DST $PORT"
	}
}

stop_sender() {
	if [ -n "$SENDER_PID" ]; then
		kill "$SENDER_PID" 2>/dev/null
		wait "$SENDER_PID" 2>/dev/null
	fi
}

send_datagrams() {
	local fails

	# Ask the sender for $1 datagrams
	echo "$1" >&"${SENDER[1]}" || return 1
	# and print how many of its sends failed.
	read -r -t 5 fails <&"${SENDER[0]}" || return 1
	echo "$fails"
}

# sa_packets prints the number of packets that the SA has encrypted.
sa_packets() {
	ip -n "$NS" -s xfrm state |
		sed -nE 's/^\s*[0-9]+\(bytes\), ([0-9]+)\(packets\)$/\1/p'
}

# allow_policy_gone succeeds once the allow policy is no longer installed.
allow_policy_gone() {
	! ip -n "$NS" xfrm policy list dir out | grep -q "dport $PORT"
}

remove_allow_policy() {
	local mode=$1
	local index

	case $mode in
	delete)
		ip -n "$NS" xfrm policy delete src "$SRC" dst "$DST" \
			proto udp dport "$PORT" dir out
		;;
	index)
		index=$(ip -n "$NS" -s xfrm policy list dir out |
			grep -A1 "dport $PORT" |
			sed -nE 's/.* index ([0-9]+) .*/\1/p')
		ip -n "$NS" xfrm policy delete dir out index "$index"
		;;
	expire)
		slowwait 5 allow_policy_gone
		;;
	flush)
		ip -n "$NS" xfrm policy flush
		;;
	esac
	allow_policy_gone
}

run_test() {
	local family=$1
	local mode=$2
	local name="IPv$family: send after $3"
	local plain
	local fails
	local sent
	local esp

	RET=0

	if ! setup "$family" "$mode"; then
		log_test_skip "$name"
		cleanup_all_ns
		return
	fi

	start_sender
	if ! fails=$(send_datagrams 1) || [ "$fails" != 0 ]; then
		log_test_skip "$name" "connected UDP socket not usable"
		cleanup
		return
	fi
	esp=$(sa_packets)
	check_err "$esp" "the allow policy did not apply"

	remove_allow_policy "$mode"
	check_err $? "the allow policy was not removed"

	fails=$(send_datagrams "$COUNT")
	check_err $? "the sender did not answer"
	if [ "$mode" = flush ]; then
		sent=$((COUNT - fails))
		check_err "$sent" "$sent of $COUNT datagrams not blocked"
	else
		plain=$((COUNT - fails - $(sa_packets) + esp))
		check_err "$fails" "$fails of $COUNT sends failed"
		check_err "$plain" \
			"$plain of $COUNT datagrams sent in plaintext"
	fi

	log_test "$name"
	cleanup
}

for family in 4 6; do
	run_test "$family" delete "policy deletion"
	run_test "$family" index "policy deletion by index"
	run_test "$family" expire "policy expiry"
	run_test "$family" flush "policy flush"
done

exit "$EXIT_STATUS"
