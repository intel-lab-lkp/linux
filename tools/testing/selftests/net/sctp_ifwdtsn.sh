#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# SCTP partial reliability (RFC 3758): I-FORWARD-TSN handling with user
# message interleaving (RFC 8260), and in the _data tests FORWARD TSN with
# DATA.
#
# TOPO: CLI_NS (veth, 10.0.0.2) <---> (veth, 10.0.0.1) SRV_NS
#
# A large reliable message on stream 0 is sent interleaved with a PR-SCTP
# message on stream 1 that an nft rule in SRV_NS drops, so the sender
# abandons it and sends an I-FORWARD-TSN. The netem delay keeps the sender
# window-limited, so the two messages' fragments interleave. Most of the
# checks are done by sctp_ifwdtsn, see there.

source lib.sh

ALL_TESTS="
	test_ordered
	test_unordered
	test_leading_edge
	test_leading_edge_nopd
	test_uo_pd
	test_reset
	test_reset_pending_srv
	test_reset_pending_cli
	test_reset_skip_streams
	test_reset_skip_cli
	test_reset_skip_srv
	test_pdapi
	test_pdapi_uo
	test_unsent_tail
	test_unsent_tail_data
	test_unsent_tail_long
	test_unsent_tail_long_data
	test_unsent_tail_prio
	test_unsent_tail_prio_data
	test_unsent_tail_t3
	test_unsent_tail_t3_data
	test_unsent_tail_rtxq
	test_unsent_tail_rtxq_data
	test_rtt_abandon
	test_rtt_abandon_data
	test_rtt_abandon_t3
	test_rtt_abandon_prio
"

# nft matches on the first chunk of a packet: chunk type at byte 12 of the
# SCTP header, flags at byte 13, I-DATA stream id at byte 20, MID at byte
# 24 and FSN at byte 28 (the PPID in a B fragment). SCTP_MAXSEG limits
# fragments to 1000 bytes and GSO is limited to the MTU, so no two
# full-size fragments share a packet.
NFT_SCTP="meta l4proto sctp"
NFT_CHUNK_IDATA="@th,96,8 64"
NFT_CHUNK_IFWDTSN="@th,96,8 194"
NFT_CHUNK_FWDTSN="@th,96,8 192"
NFT_FLAG_B="@th,104,8 & 0x02 == 0x02"
NFT_FLAG_E="@th,104,8 & 0x01 == 0x01"
NFT_SID0="@th,160,16 0"
NFT_SID1="@th,160,16 1"
NFT_MID0="@th,192,32 0"
NFT_MID1="@th,192,32 1"
NFT_FSN5="@th,224,32 5"

# Run a setup command. The config file enables everything used here, so a
# failure fails the test, with the command and its output as the reason.
setup_cmd()
{
	local out

	out=$("$@" 2>&1) && return
	check_err 1 "$*: $out"
	return 1
}

setup()
{
	if ! setup_ns CLI_NS SRV_NS; then
		check_err 1 "setup_ns failed"
		return 1
	fi
	defer cleanup_all_ns

	setup_cmd ip -n "$SRV_NS" link add veth0 type veth peer name veth0 \
		netns "$CLI_NS" || return
	setup_cmd ip -n "$SRV_NS" addr add 10.0.0.1/24 dev veth0 || return
	setup_cmd ip -n "$CLI_NS" addr add 10.0.0.2/24 dev veth0 || return
	for ns in "$SRV_NS" "$CLI_NS"; do
		setup_cmd ip -n "$ns" link set veth0 gso_max_size 1500 up ||
			return
		setup_cmd tc -n "$ns" qdisc add dev veth0 root netem \
			delay "${NETEM_DELAY:-50ms}" || return
		setup_cmd ip netns exec "$ns" sysctl -wq \
			net.sctp.intl_enable=1 net.sctp.prsctp_enable=1 \
			net.sctp.reconf_enable=1 || return
	done
}

# $1: nft rules for the server's input hook (may be empty)
nft_rules()
{
	setup_cmd ip netns exec "$SRV_NS" nft -f - <<-EOF
		table ip sctp_test {
			set blk {
				type ipv4_addr
				flags dynamic
			}
			set hold {
				type ipv4_addr
				flags dynamic
				elements = { 10.0.0.2 }
			}
			chain input {
				type filter hook input priority 0;
				$1
			}
		}
	EOF
}

# $1: test name for sctp_ifwdtsn, $2: description, $3: nft rules (optional)
run_helper()
{
	RET=0
	retmsg=
	if ! setup || { [ -n "$3" ] && ! nft_rules "$3"; }; then
		log_test "$2"
		return
	fi
	ip netns exec "$SRV_NS" ./sctp_ifwdtsn "$CLI_NS" "$1"
	RET=$?
	[ "$RET" -eq "$ksft_skip" ] || [ "$RET" -eq 0 ] || RET=$ksft_fail
	log_test "$2"
}

# Fragments of the abandoned message must not take fragments of a live
# message below the New Cumulative TSN with them, and the abandoned
# message's own received fragments must be freed.
test_ordered()
{
	run_helper ordered \
		"abandoned message does not purge ordered message" \
		"$NFT_SCTP $NFT_CHUNK_IDATA $NFT_SID1 $NFT_FLAG_B drop"
}

test_unordered()
{
	run_helper unordered \
		"abandoned message does not purge unordered message" \
		"$NFT_SCTP $NFT_CHUNK_IDATA $NFT_SID1 $NFT_FLAG_B drop"
}

# Drop the abandoned message and every packet after it until one starting
# with the I-FORWARD-TSN arrives, so that its New Cumulative TSN is the
# highest TSN received. This must not abort the partial delivery of the
# message on stream 0.
test_leading_edge()
{
	run_helper leading_edge \
		"I-FORWARD-TSN at the highest TSN is not a reset" "
		$NFT_SCTP $NFT_CHUNK_IFWDTSN delete @blk { ip saddr }
		$NFT_SCTP $NFT_CHUNK_IDATA $NFT_SID1 add @blk { ip saddr } drop
		$NFT_SCTP ip saddr @blk drop"
}

# The same without partial delivery: the fragments of the message on
# stream 0 must not be freed.
test_leading_edge_nopd()
{
	run_helper leading_edge_nopd \
		"I-FORWARD-TSN at the highest TSN keeps other messages" "
		$NFT_SCTP $NFT_CHUNK_IFWDTSN delete @blk { ip saddr }
		$NFT_SCTP $NFT_CHUNK_IDATA $NFT_SID1 add @blk { ip saddr } drop
		$NFT_SCTP ip saddr @blk drop"
}

# Abandon an unordered message during its partial delivery: the partial
# delivery must be aborted, and the next unordered message on the stream
# must not be appended to it.
test_uo_pd()
{
	run_helper uo_pd "abandoned unordered partial delivery is aborted" \
		"$NFT_SCTP $NFT_CHUNK_IDATA $NFT_SID1 $NFT_FSN5 drop"
}

# An SSN/TSN association reset with interleaving completes and leaves a
# working association.
test_reset()
{
	run_helper reset "association reset with interleaving"
}

# Drop a fragment of the message on each stream and every
# I-FORWARD-TSN, so that both messages are left on the server when the
# reset is done. The reset must abort the partial delivery on stream 1
# and free both. sctp_ifwdtsn releases the hold after the reset, before
# it sends a new message on stream 0 that reuses MID 0.
NFT_PENDING="
	$NFT_SCTP ip saddr @hold $NFT_CHUNK_IFWDTSN drop
	$NFT_SCTP ip saddr @hold $NFT_CHUNK_IDATA $NFT_SID0 $NFT_FLAG_E drop
	$NFT_SCTP ip saddr @hold $NFT_CHUNK_IDATA $NFT_SID1 $NFT_FSN5 drop"

test_reset_pending_srv()
{
	run_helper reset_pending_srv \
		"association reset by the server frees pending data" \
		"$NFT_PENDING"
}

test_reset_pending_cli()
{
	run_helper reset_pending_cli \
		"association reset by the client frees pending data" \
		"$NFT_PENDING"
}

# Abandon an unordered message on stream 1, then reset. The reset restarts
# the unordered MIDs, so the next unordered message on stream 1 takes the
# skipped MID again, and the server must not drop it as a late fragment of
# the skipped one. nft drops stream 1's data until the reset is done.
NFT_SKIP="$NFT_SCTP ip saddr @hold $NFT_CHUNK_IDATA $NFT_SID1 drop"

test_reset_skip_streams()
{
	run_helper reset_skip_streams \
		"stream reset forgets a skipped unordered message" \
		"$NFT_SKIP"
}

test_reset_skip_cli()
{
	run_helper reset_skip_cli \
		"association reset by the client forgets a skipped unordered message" \
		"$NFT_SKIP"
}

test_reset_skip_srv()
{
	run_helper reset_skip_srv \
		"association reset by the server forgets a skipped unordered message" \
		"$NFT_SKIP"
}

# Abandon two messages on a stream, the first one in partial delivery,
# and let one I-FORWARD-TSN below the highest TSN received skip both. The
# partial delivery abort must name the first message. I-FORWARD-TSNs are
# dropped until the marker on stream 0, sent once both messages are
# abandoned, arrives; any later one was sent after it.
NFT_PDAPI="
	$NFT_SCTP $NFT_CHUNK_IDATA $NFT_SID0 delete @hold { ip saddr }
	$NFT_SCTP ip saddr @hold $NFT_CHUNK_IFWDTSN drop
	$NFT_SCTP $NFT_CHUNK_IDATA $NFT_SID1 $NFT_MID0 $NFT_FSN5 drop
	$NFT_SCTP $NFT_CHUNK_IDATA $NFT_SID1 $NFT_MID1 $NFT_FLAG_E drop"

test_pdapi()
{
	run_helper pdapi "ordered partial delivery abort names its message" \
		"$NFT_PDAPI"
}

test_pdapi_uo()
{
	run_helper pdapi_uo \
		"unordered partial delivery abort names its message" \
		"$NFT_PDAPI"
}

# A PR-SCTP message whose lifetime runs out after its first fragments were
# sent and acked: the rest are never sent, so the client must skip the
# message with a FORWARD TSN. Otherwise the server waits for it forever,
# and the next message on its stream is never delivered.
test_unsent_tail()
{
	run_helper unsent_tail \
		"expired message is skipped when only partly sent"
}

test_unsent_tail_data()
{
	run_helper unsent_tail_data \
		"expired message is skipped when only partly sent (DATA)"
}

# The same with more fragments than the server's TSN map holds. The FORWARD
# TSN, and the messages sent after it, must stay within the map.
test_unsent_tail_long()
{
	NETEM_DELAY=500ms run_helper unsent_tail_long \
		"expired message longer than the TSN map is skipped"
}

test_unsent_tail_long_data()
{
	NETEM_DELAY=500ms run_helper unsent_tail_long_data \
		"expired message longer than the TSN map is skipped (DATA)"
}

# The same with the message pruned for one of higher priority while its
# first fragments are in flight. They arrive and are acked, so again only
# a FORWARD TSN can skip the message.
test_unsent_tail_prio()
{
	NETEM_DELAY=50ms run_helper unsent_tail_prio \
		"pruned message is skipped when only partly sent"
}

test_unsent_tail_prio_data()
{
	NETEM_DELAY=50ms run_helper unsent_tail_prio_data \
		"pruned message is skipped when only partly sent (DATA)"
}

# The same with T3-rtx abandoning the message while its first fragments
# are still on their way. nft drops the one FORWARD TSN sent then, and
# the fragments arrive and are acked. Only a FORWARD TSN for the unsent
# rest of the message is then sent again, until it is acked.
test_unsent_tail_t3()
{
	NETEM_DELAY=5ms run_helper unsent_tail_t3 \
		"message abandoned by T3-rtx is skipped when only partly sent" \
		"$NFT_SCTP ip saddr @hold $NFT_CHUNK_IFWDTSN delete @hold { ip saddr } drop"
}

test_unsent_tail_t3_data()
{
	NETEM_DELAY=5ms run_helper unsent_tail_t3_data \
		"message abandoned by T3-rtx is skipped when only partly sent (DATA)" \
		"$NFT_SCTP ip saddr @hold $NFT_CHUNK_FWDTSN delete @hold { ip saddr } drop"
}

# The same with the lifetime running out while the first fragments wait
# on the retransmit queue after T3-rtx. The next send finds them expired
# there, before they are acked.
test_unsent_tail_rtxq()
{
	NETEM_DELAY=5ms run_helper unsent_tail_rtxq \
		"message expired on the retransmit queue is skipped"
}

test_unsent_tail_rtxq_data()
{
	NETEM_DELAY=5ms run_helper unsent_tail_rtxq_data \
		"message expired on the retransmit queue is skipped (DATA)"
}

# A PR-SCTP message is abandoned while the client is timing one of its
# chunks for RTT. The client must time later chunks, and pick up the
# higher RTT after the link delay goes up.
test_rtt_abandon()
{
	NETEM_DELAY=50ms run_helper rtt_abandon \
		"RTT is measured after the timed chunk is abandoned"
}

test_rtt_abandon_data()
{
	NETEM_DELAY=50ms run_helper rtt_abandon_data \
		"RTT is measured after the timed chunk is abandoned (DATA)"
}

# The same, with nft dropping the message so that T3-rtx abandons it.
test_rtt_abandon_t3()
{
	NETEM_DELAY=50ms run_helper rtt_abandon_t3 \
		"RTT is measured after T3-rtx abandons the timed chunk" \
		"$NFT_SCTP $NFT_CHUNK_IDATA $NFT_SID1 drop"
}

# The same, with the message pruned for one of higher priority when the
# send buffer is full.
test_rtt_abandon_prio()
{
	NETEM_DELAY=50ms run_helper rtt_abandon_prio \
		"RTT is measured after the timed chunk is pruned" \
		"$NFT_SCTP $NFT_CHUNK_IDATA $NFT_SID1 drop"
}

require_command nft
require_command tc
modprobe -q sctp
if [ ! -d /proc/net/sctp ]; then
	echo "SKIP: SCTP not available"
	exit "$ksft_skip"
fi

trap defer_scopes_cleanup EXIT

tests_run

exit "$EXIT_STATUS"
