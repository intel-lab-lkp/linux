#!/bin/bash
# SPDX-License-Identifier: GPL-2.0

ALL_TESTS="
	test_set_remote
	test_change_mc_remote
	test_src_vni
"
source lib.sh

check_remotes()
{
	local what=$1; shift
	local N=$(bridge fdb sh dev vx | grep 00:00:00:00:00:00 | wc -l)

	((N == 2))
	check_err $? "expected 2 remotes after $what, got $N"
}

# Check FDB default-remote handling across "ip link set".
test_set_remote()
{
	RET=0

	adf_ip_link_add vx up type vxlan id 2000 dstport 4789
	bridge fdb ap dev vx 00:00:00:00:00:00 dst 192.0.2.20 self permanent
	bridge fdb ap dev vx 00:00:00:00:00:00 dst 192.0.2.30 self permanent
	check_remotes "fdb append"

	ip link set dev vx type vxlan remote 192.0.2.30
	check_remotes "link set"

	log_test 'FDB default-remote handling across "ip link set"'
}

fmt_remote()
{
	local addr=$1; shift

	if [[ $addr == 224.* ]]; then
		echo "group $addr"
	else
		echo "remote $addr"
	fi
}

change_remote()
{
	local remote=$1; shift

	ip link set dev vx type vxlan $(fmt_remote $remote) dev v1
}

check_membership()
{
	local check_vec=("$@")

	local memberships
	memberships=$(
	    netstat -n --groups |
		sed -n '/^v1\b/p' |
		grep -o '[^ ]*$'
	)
	check_err $? "Couldn't obtain group memberships"

	local item
	for item in "${check_vec[@]}"; do
		eval "local $item"
		echo "$memberships" | grep -q "\b$group\b"
		check_err_fail $fail $? "$group is_ex reported in IGMP query response"
	done
}

test_change_mc_remote()
{
	check_command netstat || return

	adf_ip_link_add v1 up type veth peer name v2
	adf_ip_link_set_up v2

	RET=0

	adf_ip_link_add vx up type vxlan dstport 4789 \
		local 192.0.2.1 $(fmt_remote 224.1.1.1) dev v1 vni 1000

	check_membership "group=224.1.1.1 fail=0" \
			 "group=224.1.1.2 fail=1" \
			 "group=224.1.1.3 fail=1"

	log_test "MC group report after VXLAN creation"

	RET=0

	change_remote 224.1.1.2
	check_membership "group=224.1.1.1 fail=1" \
			 "group=224.1.1.2 fail=0" \
			 "group=224.1.1.3 fail=1"

	log_test "MC group report after changing VXLAN remote MC->MC"

	RET=0

	change_remote 192.0.2.2
	check_membership "group=224.1.1.1 fail=1" \
			 "group=224.1.1.2 fail=1" \
			 "group=224.1.1.3 fail=1"

	log_test "MC group report after changing VXLAN remote MC->UC"
}

# Without "external" the device has one VNI. An entry added with another
# source VNI is still found, replaced and deleted without one.
test_src_vni()
{
	local mac=02:00:00:00:0b:01
	local dump n
	local what="FDB entry added with a source VNI"

	RET=0

	if ! adf_ip_link_add vx up type vxlan id 2000 dstport 4789; then
		check_err 1 "could not create vx"
		log_test "$what"
		return
	fi

	bridge fdb add $mac dev vx self dst 192.0.2.20 src_vni 3000
	check_err $? "add with a source VNI failed"

	bridge fdb get $mac dev vx self &> /dev/null
	check_err $? "get did not find the entry"

	bridge fdb add $mac dev vx self dst 192.0.2.30 &> /dev/null
	check_fail $? "a second add of the same MAC was accepted"

	bridge fdb replace $mac dev vx self dst 192.0.2.40
	check_err $? "replace failed"
	dump=$(bridge fdb show dev vx)
	check_err $? "FDB dump after replace failed"
	n=$(grep -c "^$mac " <<< "$dump")
	((n == 1))
	check_err $? "expected 1 entry after replace, got $n"
	grep -Fq "$mac dst 192.0.2.40 " <<< "$dump"
	check_err $? "replace did not change the remote"

	bridge fdb del $mac dev vx self &> /dev/null
	check_err $? "del did not find the entry"
	dump=$(bridge fdb show dev vx)
	check_err $? "FDB dump after del failed"
	n=$(grep -c "^$mac " <<< "$dump")
	((n == 0))
	check_err $? "expected no entry after del, got $n"

	log_test "$what"
}

trap defer_scopes_cleanup EXIT

tests_run

exit $EXIT_STATUS
