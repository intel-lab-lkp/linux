#!/bin/bash -e
# CoreSight CPU filter (exclusive)

# SPDX-License-Identifier: GPL-2.0

# If CoreSight is not available, skip the test
perf list pmu | grep -q cs_etm || exit 2

if [ "$(id -u)" != 0 ]; then
	# Requires root for "-C 0" in record command
	echo "[Skip] No root permission"
	exit 2
fi

if ! tmpdir=$(mktemp -d /tmp/perf-cs-cpu-filter-test.XXXXXX); then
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
taskset --cpu-list 0 perf record -o "$tmpdir/data" -C 0 -e cs_etm//u -- \
	true > /dev/null 2>&1

# Only CPU 0 has trace, so -C 1 filters out every buffer
echo "Decoding CPU 1..."
perf script -i "$tmpdir/data" -C 1 -F cpu > "$tmpdir/cpu1"
if [ -s "$tmpdir/cpu1" ]; then
	echo "Unexpected samples on CPU 1"
	exit 1
fi

echo "Decoding CPU 0..."
perf script -i "$tmpdir/data" -C 0 -F cpu > "$tmpdir/cpu0"
if [ ! -s "$tmpdir/cpu0" ] || grep -qv '^ *\[000\] *$' "$tmpdir/cpu0"; then
	echo "Expected only samples on CPU 0"
	exit 1
fi

echo "CPU filter test passed"
