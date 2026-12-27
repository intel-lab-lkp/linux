#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# SCTP association restart by the peer in SHUTDOWN-RECEIVED state.
#
# TOPO: CLI_NS (veth0, 10.0.0.2) <---> (veth0, 10.0.0.1) SRV_NS
#
# The checks are done by sctp_restart, see there.

source lib.sh

ALL_TESTS="
	test_closed
	test_shutdown
	test_open
"

setup()
{
	setup_ns CLI_NS SRV_NS || return
	defer cleanup_all_ns

	ip -n "$SRV_NS" link add veth0 type veth peer name veth0 \
		netns "$CLI_NS" || return
	ip -n "$SRV_NS" addr add 10.0.0.1/24 dev veth0 || return
	ip -n "$CLI_NS" addr add 10.0.0.2/24 dev veth0 || return
	ip -n "$SRV_NS" link set veth0 up || return
	ip -n "$CLI_NS" link set veth0 up || return
}

# $1: what the server does with its socket, $2: description
run_helper()
{
	RET=0
	setup
	check_err $? "setup failed"
	if [ "$RET" -eq 0 ]; then
		ip netns exec "$SRV_NS" \
			./sctp_restart "$SRV_NS" "$CLI_NS" "$1"
		check_err $?
	fi
	log_test "$2"
}

test_closed()
{
	run_helper close "restart on a closed socket is shut down"
}

test_shutdown()
{
	run_helper shutdown "restart after shutdown(SHUT_WR) is shut down"
}

test_open()
{
	run_helper open "restart on an open socket stays up"
}

require_command tc
modprobe -q sctp
if [ ! -d /proc/net/sctp ]; then
	echo "SKIP: SCTP not available"
	exit "$ksft_skip"
fi

trap defer_scopes_cleanup EXIT

tests_run

exit "$EXIT_STATUS"
