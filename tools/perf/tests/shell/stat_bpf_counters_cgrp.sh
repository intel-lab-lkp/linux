#!/bin/bash
# perf stat --bpf-counters --for-each-cgroup test (no_mlock)
# SPDX-License-Identifier: GPL-2.0

set -e

test_cgroups=
if [ "$1" = "-v" ]; then
	verbose="1"
fi

# skip if --bpf-counters --for-each-cgroup is not supported
check_bpf_counter()
{
	if ! perf stat -a --bpf-counters --for-each-cgroup / true > /dev/null 2>&1; then
		if [ "${verbose}" = "1" ]; then
			echo "Skipping: --bpf-counters --for-each-cgroup not supported"
			perf --no-pager stat -a --bpf-counters --for-each-cgroup / true || true
		fi
		exit 2
	fi
}

# find two cgroups to measure
find_cgroups()
{
	# try usual systemd slices first
	if [ -d /sys/fs/cgroup/system.slice ] && [ -d /sys/fs/cgroup/user.slice ]; then
		test_cgroups="system.slice,user.slice"
		return
	fi

	# try root and self cgroups
	find_cgroups_self_cgrp=$(grep perf_event /proc/self/cgroup | cut -d: -f3)
	if [ -z ${find_cgroups_self_cgrp} ]; then
		# cgroup v2 doesn't specify perf_event
		find_cgroups_self_cgrp=$(grep ^0: /proc/self/cgroup | cut -d: -f3)
	fi

	if [ -z ${find_cgroups_self_cgrp} ]; then
		test_cgroups="/"
	else
		test_cgroups="/,${find_cgroups_self_cgrp}"
	fi
}

# As cgroup events are cpu-wide, we cannot simply compare the result.
# Just check if it runs without failure and has non-zero results.
check_system_wide_counted()
{
	check_system_wide_counted_output=$(perf stat -a --bpf-counters --for-each-cgroup ${test_cgroups} -e cpu-clock -x, sleep 1  2>&1)
	if echo ${check_system_wide_counted_output} | grep -q -F "<not "; then
		echo "Some system-wide events are not counted"
		if [ "${verbose}" = "1" ]; then
			echo ${check_system_wide_counted_output}
		fi
		exit 1
	fi
}

# Missing flags in evlist__clone() resulted in different output.
# Just check the number of output lines for simple verification.
check_evlist_expand()
{
	normal_output=$(perf stat -a -x, true 2>&1 | wc -l)
	expand_output=$(perf stat -a -x, --bpf-counters --for-each-cgroup / true 2>&1 | wc -l)
	if [ "${normal_output}" != "${expand_output}" ]; then
		if [ "${verbose}" = "1" ]; then
			echo "Normal output has ${normal_output} lines, but it now has ${expand_output}"
		fi
		exit 1
	fi
}

# Verify multiplexed hardware counters are properly scaled (not <not counted>).
check_multiplexed_events()
{
	if ! multiplex_probe=$(perf stat -a --bpf-counters --for-each-cgroup / \
		-e cycles -x, true 2>&1); then
		return 0
	fi
	if echo "${multiplex_probe}" | grep -q -F "<not "; then
		return
	fi

	# Request 16 hardware events on root cgroup to force PMC multiplexing.
	# 200ms spans ~50 multiplexing ticks so every event is scheduled.
	multiplex_events=$(printf 'cycles,%.0s' {1..15})cycles
	if ! multiplex_output=$(perf stat -a --bpf-counters --for-each-cgroup / \
		-e "${multiplex_events}" -x, sleep 0.2 2>&1); then
		echo "Failed to run multiplexed events test"
		if [ "${verbose}" = "1" ]; then
			echo "${multiplex_output}"
		fi
		exit 1
	fi
	if echo "${multiplex_output}" | grep -q -F "<not "; then
		echo "Some multiplexed events were not counted"
		if [ "${verbose}" = "1" ]; then
			echo "${multiplex_output}"
		fi
		exit 1
	fi
}

# Verify >128 events stay on BPF counters when bpf_iter_num is supported.
check_many_events()
{
	if [ ! -r /sys/kernel/btf/vmlinux ]; then
		return 0
	fi
	if [ ! -r /proc/sys/net/core/bpf_jit_enable ] || \
	   [ "$(cat /proc/sys/net/core/bpf_jit_enable)" = "0" ]; then
		return 0
	fi
	IFS='.-' read -r kmaj kmin _ <<< "$(uname -r)"
	kmaj=${kmaj%%[!0-9]*}
	kmin=${kmin%%[!0-9]*}
	if [ -z "${kmaj}" ] || [ -z "${kmin}" ] || [ "${kmaj}" -lt 6 ] || \
	   { [ "${kmaj}" -eq 6 ] && [ "${kmin}" -lt 4 ]; }; then
		return 0
	fi

	# Skip when perf was built against libbpf < 1.2 or the kernel/arch JIT
	# rejects kfunc calls (-ENOTSUPP / -EOPNOTSUPP). Use >128 events on a
	# single CPU so cmd_stat() runs the bpf_iter_num probe.
	many_probe_events=$(printf 'cpu-clock,%.0s' {1..128})cpu-clock
	many_probe=$(perf stat -v -C 0 --bpf-counters --for-each-cgroup / \
		-e "${many_probe_events}" true 2>&1 || true)
	if echo "${many_probe}" | grep -q -F \
		-e "built without bpf_iter_num support" \
		-e "kernel does not support bpf_iter_num kfuncs"; then
		return 0
	fi

	many_events=$(printf 'cpu-clock,%.0s' {1..149})cpu-clock
	if ! many_output=$(perf stat -a --bpf-counters --for-each-cgroup / \
		-e "${many_events}" -x, true 2>&1); then
		echo "Failed to run 150-event cgroup test"
		if [ "${verbose}" = "1" ]; then
			echo "${many_output}"
		fi
		exit 1
	fi
	if echo "${many_output}" | grep -q -F "Disabling BPF counters"; then
		echo "BPF counters were disabled for 150-event cgroup run"
		if [ "${verbose}" = "1" ]; then
			echo "${many_output}"
		fi
		exit 1
	fi
	if echo "${many_output}" | grep -q -F "<not "; then
		echo "Some events in 150-event cgroup run were not counted"
		if [ "${verbose}" = "1" ]; then
			echo "${many_output}"
		fi
		exit 1
	fi
	many_lines=$(echo "${many_output}" | grep -c "cpu-clock" || true)
	if [ "${many_lines}" != "150" ]; then
		echo "Expected 150 cpu-clock lines, got ${many_lines}"
		if [ "${verbose}" = "1" ]; then
			echo "${many_output}"
		fi
		exit 1
	fi
}

check_bpf_counter
find_cgroups

check_system_wide_counted
check_evlist_expand
check_multiplexed_events
check_many_events

exit 0
