#!/bin/bash -e
# CoreSight per-thread CPU attribution (exclusive)

# SPDX-License-Identifier: GPL-2.0

# If CoreSight is not available, skip the test
perf list pmu | grep -q cs_etm || exit 2

if ! tmpdir=$(mktemp -d /tmp/perf-cs-per-thread-test.XXXXXX); then
	echo "mktemp failed"
	exit 1
fi

cleanup_files()
{
	rm -rf "$tmpdir"
	trap - EXIT TERM INT
}

trap cleanup_files EXIT
trap 'cleanup_files; exit 1' TERM INT

echo "Recording..."
perf record -o "$tmpdir/data" -e cs_etm//u --per-thread -- \
	taskset --cpu-list 0 taskset --cpu-list 1 taskset --cpu-list 2 true > /dev/null 2>&1

echo "Decoding..."
perf script -i "$tmpdir/data" --itrace=b -F comm,cpu 2> /dev/null | \
	grep -Eo '(taskset|true).*(\[[0-9]+\])' | \
	uniq > "$tmpdir/script" 2>/dev/null


# Check that the decode says it ran on CPU 0, 1, 2, in that order. With
# virtual timestamps the process name is also accurate.
check_line()
{
	if ! sed -n "${1}p" "$tmpdir/procs" | grep -Eqx "$2"; then
		echo "FAIL: per-thread output doesn't match expected on line $1:"
		cat "$tmpdir/script"
		exit 1
	fi
}

if grep -qx '1' /sys/bus/coresight/devices/et*0/ts_source 2>/dev/null; then
	tail -n 4 "$tmpdir/script" > "$tmpdir/procs"
	check_line 1 'taskset \[000\]'
	check_line 2 'taskset \[001\]'
	check_line 3 'taskset \[002\]'
	check_line 4 'true \[002\]'
else
	# No virtual timestamps means decoding is in order of AUX records, which
	# are not guaranteed to be in order of COMM records. The last 'true'
	# will be correct because tracing is always stopped after the last
	# process was started.
	tail -n 3 "$tmpdir/script" > "$tmpdir/procs"
	check_line 1 '(true|taskset) \[000\]'
	check_line 2 '(true|taskset) \[001\]'
	check_line 3 'true \[002\]'
fi

exit 0
