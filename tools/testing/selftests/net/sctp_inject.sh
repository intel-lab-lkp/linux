#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# SCTP receive path, fed exact chunk sequences by a scripted peer: late
# fragments of skipped messages, and partial delivery with DATA.
#
# TOPO: PEER_NS (veth0, no address) <---> (veth0, 10.0.0.1) SRV_NS
#
# sctp_inject runs the receiver in SRV_NS and sends raw frames on veth0 in
# PEER_NS, which has no address, so that its own SCTP stack stays out of
# the way. See there for the sequences.

source lib.sh

ALL_TESTS="
	test_late_ordered_data
	test_late_ordered_idata
	test_early_ordered_data
	test_late_unordered_idata
	test_unordered_skip_highest
	test_unordered_skip_remembered
	test_unordered_skip_expires
	test_fwdtsn_beside_live_pd
	test_fwdtsn_skips_unordered_pd
	test_fwdtsn_reaches_unordered_pd
	test_fwdtsn_reaches_pd_start
	test_fwdtsn_skips_ordered_pd
	test_fwdtsn_names_ordered_pd
	test_fwdtsn_names_pd_only
	test_pd_waits_for_whole
	test_pd_waits_for_fragmented
	test_pd_other_stream
	test_pd_unordered
	test_pd_after_fwdtsn
	test_pd_ssn_ahead
	test_pd_after_gap
	test_pd_lobby_reaped
	test_pd_lobby_first
	test_restart_ends_pd
	test_restart_ends_pd_idata
"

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
	local mac

	if ! setup_ns PEER_NS SRV_NS; then
		RET=$ksft_skip
		retmsg="cannot create network namespaces"
		return 1
	fi
	defer cleanup_all_ns

	setup_cmd ip -n "$SRV_NS" link add veth0 type veth peer name veth0 \
		netns "$PEER_NS" || return
	setup_cmd ip -n "$SRV_NS" addr add 10.0.0.1/24 dev veth0 || return
	setup_cmd ip -n "$SRV_NS" link set veth0 up || return
	setup_cmd ip -n "$PEER_NS" link set veth0 up || return
	# The peer has no address to answer ARP with.
	mac=$(ip -n "$PEER_NS" -br link show veth0 | awk '{ print $3 }')
	setup_cmd ip -n "$SRV_NS" neigh add 10.0.0.2 lladdr "$mac" \
		dev veth0 || return
	setup_cmd ip netns exec "$SRV_NS" sysctl -wq net.sctp.intl_enable=1 \
		net.sctp.prsctp_enable=1 || return
}

# $1: test name for sctp_inject, $2: description
run_helper()
{
	RET=0
	retmsg=
	if ! setup; then
		log_test "$2"
		return
	fi
	ip netns exec "$SRV_NS" ./sctp_inject "$PEER_NS" "$1"
	RET=$?
	[ "$RET" -eq "$ksft_skip" ] || [ "$RET" -eq 0 ] || RET=$ksft_fail
	log_test "$2"
}

# A fragment of a skipped message can arrive after the FORWARD TSN that
# skips it. It must be dropped: neither taken as a protocol violation, nor
# held by the receiver.
test_late_ordered_data()
{
	run_helper late_ordered_data "late fragment of a skipped message"
}

test_late_ordered_idata()
{
	run_helper late_ordered_idata \
		"late fragment of a skipped message (I-DATA)"
}

# Fragments of the skipped message that arrived before the FORWARD TSN, above
# its cumulative TSN, must go too, or they hold up the next partial delivery.
test_early_ordered_data()
{
	run_helper early_ordered_data "early fragment of a skipped message"
}

test_late_unordered_idata()
{
	run_helper late_unordered_idata \
		"late fragments of a skipped unordered message (I-DATA)"
}

test_unordered_skip_highest()
{
	run_helper unordered_skip_highest \
		"newer unordered skip is kept (I-DATA)"
}

test_unordered_skip_remembered()
{
	run_helper unordered_skip_remembered \
		"skipped unordered MID is remembered (I-DATA)"
}

# The skip is forgotten long before its MID can be used again.
test_unordered_skip_expires()
{
	run_helper unordered_skip_expires \
		"skipped unordered MID can be used again (I-DATA)"
}

# A FORWARD TSN about an earlier message must not abort the partial
# delivery of a live one, even when it is sent again.
test_fwdtsn_beside_live_pd()
{
	run_helper fwdtsn_beside_live_pd \
		"FORWARD TSN keeps a live partial delivery"
}

# A FORWARD TSN that does skip the message in partial delivery must abort
# it, once.
test_fwdtsn_skips_unordered_pd()
{
	run_helper fwdtsn_skips_unordered_pd \
		"FORWARD TSN aborts the unordered partial delivery it skips"
}

# The same when the FORWARD TSN only reaches the last fragment delivered,
# as from a sender that freed the rest without TSNs.
test_fwdtsn_reaches_unordered_pd()
{
	run_helper fwdtsn_reaches_unordered_pd \
		"FORWARD TSN at the last fragment aborts partial delivery"
}

test_fwdtsn_reaches_pd_start()
{
	run_helper fwdtsn_reaches_pd_start \
		"FORWARD TSN at the first fragment aborts partial delivery"
}

test_fwdtsn_skips_ordered_pd()
{
	run_helper fwdtsn_skips_ordered_pd \
		"FORWARD TSN aborts the ordered partial delivery it skips"
}

# The same when the FORWARD TSN names the message but stops below the
# fragments handed over.
test_fwdtsn_names_ordered_pd()
{
	run_helper fwdtsn_names_ordered_pd \
		"FORWARD TSN reaching the first fragment handed over aborts partial delivery"
}

test_fwdtsn_names_pd_only()
{
	run_helper fwdtsn_names_pd_only \
		"FORWARD TSN naming the message below it aborts partial delivery"
}

# Partial delivery of an ordered message must not start before the
# messages ahead of it on its stream, and must go on once they arrive.
test_pd_waits_for_whole()
{
	run_helper pd_waits_for_whole \
		"partial delivery waits for a whole message ahead"
}

test_pd_waits_for_fragmented()
{
	run_helper pd_waits_for_fragmented \
		"partial delivery waits for a fragmented message ahead"
}

test_pd_other_stream()
{
	run_helper pd_other_stream \
		"partial delivery beside a gap on another stream"
}

test_pd_unordered()
{
	run_helper pd_unordered "unordered message beside a gap"
}

test_pd_after_fwdtsn()
{
	run_helper pd_after_fwdtsn \
		"partial delivery once a FORWARD TSN fills the gap"
}

test_pd_ssn_ahead()
{
	run_helper pd_ssn_ahead "message is not handed over ahead of its SSN"
}

test_pd_after_gap()
{
	run_helper pd_after_gap \
		"partial delivery goes on after a whole message fills the gap"
}

test_pd_lobby_reaped()
{
	run_helper pd_lobby_reaped \
		"message released by a FORWARD TSN waits for partial delivery"
}

# Messages that waited in the lobby during partial delivery are
# delivered before what the reassembly queue then releases.
test_pd_lobby_first()
{
	run_helper pd_lobby_first \
		"lobby is delivered first when partial delivery ends"
}

# A restart frees the message in partial delivery, so it must end it, or
# the messages after the restart wait for it forever.
test_restart_ends_pd()
{
	run_helper restart_ends_pd "a restart ends partial delivery"
}

test_restart_ends_pd_idata()
{
	run_helper restart_ends_pd_idata \
		"a restart ends partial delivery (I-DATA)"
}

modprobe -q sctp
if [ ! -d /proc/net/sctp ]; then
	echo "SKIP: SCTP not available"
	exit "$ksft_skip"
fi

trap defer_scopes_cleanup EXIT

tests_run

exit "$EXIT_STATUS"
