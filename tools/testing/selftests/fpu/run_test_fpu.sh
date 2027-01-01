#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Load kernel module for FPU tests

ksft_skip=4
test_file=/sys/kernel/debug/selftest_helpers/test_fpu
loaded=0
mounted=0

if (( EUID != 0 )); then
	echo "$0: Must be run as root"
	exit "$ksft_skip"
fi

cleanup()
{
	local ret=$?

	# A signal may have interrupted a batch.
	wait
	if (( loaded )); then
		rmmod test_fpu || ret=1
	fi
	if (( mounted )); then
		umount /sys/kernel/debug || ret=1
	fi
	exit "$ret"
}
trap cleanup EXIT

if ! grep -qs ' /sys/kernel/debug debugfs ' /proc/mounts; then
	mount -t debugfs none /sys/kernel/debug || exit "$ksft_skip"
	mounted=1
fi

if [[ ! -e $test_file && ! -d /sys/module/test_fpu ]]; then
	modprobe test_fpu || exit "$ksft_skip"
	loaded=1
fi

if [[ ! -r $test_file ]]; then
	echo "$0: Cannot access $test_file"
	exit "$ksft_skip"
fi

cpus=$(getconf _NPROCESSORS_ONLN)
(( cpus > 0 )) || cpus=1
echo "Running 1000 iterations with $cpus workers each..."

ret=0
for ((i = 0; i < 1000; i++)); do
	pids=()
	for ((c = 0; c < cpus; c++)); do
		./test_fpu &
		pids+=("$!")
	done

	for pid in "${pids[@]}"; do
		wait "$pid" || ret=1
	done
	(( ret == 0 )) || exit 1
done
