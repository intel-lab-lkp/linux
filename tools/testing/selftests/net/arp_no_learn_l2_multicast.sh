#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Check that with arp_no_learn_l2_multicast set, ARP packets received in
# link-layer broadcast frames do not change neighbour entries, while
# requests for local addresses are still answered and unicast replies
# are still learned.
#
#   victim (veth0, 192.0.2.2) <-> attacker (veth1, uses gateway 192.0.2.1)

source lib.sh

VICTIM_ADDR=192.0.2.2
GW_ADDR=192.0.2.1
GW_MAC=02:00:00:00:00:01
ATTACKER_MAC=02:00:00:00:00:66

ret=0

cleanup()
{
	cleanup_ns "${VICTIM_NS}" "${ATTACKER_NS}"
}

setup()
{
	local conf knob ns

	setup_ns VICTIM_NS ATTACKER_NS || exit "$ksft_skip"

	if ! ip netns exec "${VICTIM_NS}" sysctl -q \
		net.ipv4.conf.all.arp_no_learn_l2_multicast >/dev/null 2>&1; then
		echo "SKIP: arp_no_learn_l2_multicast is not supported"
		exit "$ksft_skip"
	fi

	# A new netns may inherit conf/{all,default} from init_net, and the
	# veth devices inherit conf/default. Clear the knobs that affect the
	# checks below so that host settings cannot change the results.
	for ns in "${VICTIM_NS}" "${ATTACKER_NS}"; do
		for conf in all default; do
			for knob in arp_no_learn_l2_multicast drop_gratuitous_arp \
				    arp_ignore arp_filter; do
				ip netns exec "${ns}" \
					sysctl -qw "net.ipv4.conf.${conf}.${knob}=0"
			done
		done
	done

	ip link add veth0 netns "${VICTIM_NS}" type veth \
		peer name veth1 netns "${ATTACKER_NS}"
	ip -n "${VICTIM_NS}" addr add "${VICTIM_ADDR}/24" dev veth0
	ip -n "${VICTIM_NS}" link set veth0 up
	ip -n "${ATTACKER_NS}" link set veth1 address "${ATTACKER_MAC}"
	ip -n "${ATTACKER_NS}" addr add "${GW_ADDR}/24" dev veth1
	ip -n "${ATTACKER_NS}" link set veth1 up
}

set_knob()
{
	ip netns exec "${VICTIM_NS}" \
		sysctl -qw net.ipv4.conf.veth0.arp_no_learn_l2_multicast="$1"
}

seed_gw()
{
	ip -n "${VICTIM_NS}" neigh replace "${GW_ADDR}" lladdr "${GW_MAC}" \
		dev veth0 nud stale
}

gw_lladdr()
{
	ip -n "${VICTIM_NS}" neigh show "${GW_ADDR}" dev veth0 | \
		awk '{for (i = 1; i < NF; i++) if ($i == "lladdr") print $(i + 1)}'
}

check_lladdr()
{
	local desc=$1
	local expected=$2
	local got

	got=$(gw_lladdr)
	if [ "${got}" = "${expected}" ]; then
		echo "TEST: ${desc} [ OK ]"
	else
		echo "TEST: ${desc} [FAIL] (got '${got}', expected '${expected}')"
		ret=1
	fi
}

# Gratuitous ARP (sip == tip), which overrides an existing entry regardless of
# locktime when it is accepted. The exit status is not checked: the arping
# variants differ there (Thomas Habets' arping exits 1 when no reply comes
# back), so the knob=0 test serves as the positive control instead.
send_garp()
{
	ip netns exec "${ATTACKER_NS}" \
		arping -A -c1 -I veth1 "${GW_ADDR}" >/dev/null 2>&1
	# A fixed delay, since the negative checks wait for an update that
	# must not happen
	sleep 0.5
}

test_disabled()
{
	set_knob 0
	seed_gw
	send_garp
	check_lladdr "knob disabled: broadcast ARP updates entry" \
		"${ATTACKER_MAC}"
}

test_bcast_garp_ignored()
{
	set_knob 1
	seed_gw
	send_garp
	check_lladdr "broadcast ARP does not update entry" "${GW_MAC}"
}

test_bcast_request_answered()
{
	local desc="broadcast request for local address is answered"

	set_knob 1
	seed_gw
	if ip netns exec "${ATTACKER_NS}" \
		arping -c1 -w2 -I veth1 "${VICTIM_ADDR}" >/dev/null 2>&1; then
		echo "TEST: ${desc} [ OK ]"
	else
		echo "TEST: ${desc} [FAIL]"
		ret=1
	fi
	check_lladdr "broadcast request does not update entry" "${GW_MAC}"
}

test_bcast_request_no_create()
{
	local desc="broadcast request does not create entry"

	set_knob 1
	ip -n "${VICTIM_NS}" neigh flush dev veth0
	# The reply shows that the victim processed the request
	if ! ip netns exec "${ATTACKER_NS}" \
		arping -c1 -w2 -I veth1 "${VICTIM_ADDR}" >/dev/null 2>&1; then
		echo "TEST: ${desc} [FAIL] (no reply)"
		ret=1
	elif [ -n "$(ip -n "${VICTIM_NS}" neigh show "${GW_ADDR}" dev veth0)" ]; then
		echo "TEST: ${desc} [FAIL]"
		ret=1
	else
		echo "TEST: ${desc} [ OK ]"
	fi
}

test_unicast_reply_learned()
{
	set_knob 1
	ip -n "${VICTIM_NS}" neigh flush dev veth0
	ip netns exec "${VICTIM_NS}" ping -c1 -W2 "${GW_ADDR}" >/dev/null 2>&1
	check_lladdr "unicast reply is learned" "${ATTACKER_MAC}"
}

if [ "$(id -u)" -ne 0 ]; then
	echo "SKIP: Need root privileges"
	exit "$ksft_skip"
fi

if [ ! -x "$(command -v arping)" ]; then
	echo "SKIP: Could not run test without arping tool"
	exit "$ksft_skip"
fi

trap cleanup EXIT
setup

# Positive control first: without the knob, broadcast ARP does update entries
test_disabled
test_bcast_garp_ignored
test_bcast_request_answered
test_bcast_request_no_create
test_unicast_reply_learned

exit "${ret}"
