#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Check the order of arguments emitted by identify_qemu_args().
# Usage: functions-test.sh [functions.sh]
#
# Author: Kunwu Chan <kunwu.chan@gmail.com>

set -efu

scriptdir="$(cd -- "$(dirname -- "$0")" && pwd)"
. "${1:-$scriptdir/functions.sh}"

TORTURE_QEMU_INTERACTIVE=
TORTURE_QEMU_MAC=
console=/tmp/functions-test-console.log
serial="-serial file:$console"
nchecks=0
nerrors=0

check_qemu_args () {
	local label="$1"
	local qemu="$2"
	local expected="$3"
	local args

	shift 3
	args=$(identify_qemu_args "$qemu" "$console" "$@")
	# Normalize whitespace as when the harness writes qemu-cmd.
	set -- $args
	nchecks=$((nchecks + 1))
	if test "$*" = "$expected"
	then
		echo "ok $nchecks - $label"
	else
		echo "not ok $nchecks - $label"
		printf '# expected: %s\n# got:      %s\n' "$expected" "$*"
		nerrors=$((nerrors + 1))
	fi
}

for arch in x86_64 i386 aarch64
do
	case "$arch" in
	x86_64)
		cpu=kvm64
		machine=q35,accel=kvm
		;;
	i386)
		cpu=kvm32
		machine=q35,accel=kvm
		;;
	aarch64)
		cpu=host
		machine=virt,gic-version=host
		;;
	esac
	tail="-machine $machine $serial"
	check_qemu_args "$arch default CPU" "qemu-system-$arch" "-cpu $cpu $tail"
	args="-smp 4 -net none -nodefaults"
	check_qemu_args "$arch unrelated options" \
		"qemu-system-$arch" "-cpu $cpu $args $tail" "$args"
	args="-smp 4 -cpu host,pmu=on -nodefaults"
	check_qemu_args "$arch explicit CPU" \
		"qemu-system-$arch" "-cpu $cpu $args $tail" "$args"
done

tail="-machine q35,accel=kvm $serial"
check_qemu_args "CPU token as guest name" qemu-system-x86_64 \
	"-cpu kvm64 -name -cpu $tail" "-name -cpu"
check_qemu_args "guest name and tab-separated --cpu" qemu-system-x86_64 \
	"-cpu kvm64 -name -cpu --cpu host,pmu=on $tail" $'-name -cpu\t--cpu\thost,pmu=on'
args="-cpu host,pmu=off --cpu host,pmu=on"
check_qemu_args "multiple explicit CPU options" qemu-system-x86_64 \
	"-cpu kvm64 $args $tail" "$args"
args="-machine q35,usb=off -serial none"
check_qemu_args "machine and serial ordering" qemu-system-x86_64 \
	"-cpu kvm64 $args $tail" "$args"
check_qemu_args "custom QEMU command" /opt/qemu/bin/qemu-system-x86_64 \
	"-name test $serial" "-name test"
ppc="-M pseries -nodefaults -device spapr-vscsi"
check_qemu_args "ppc64 defaults" qemu-system-ppc64 "$ppc $serial"

TORTURE_QEMU_INTERACTIVE=1
serial="-monitor stdio -serial pty -S"
check_qemu_args "x86_64 interactive" qemu-system-x86_64 \
	"-cpu kvm64 -cpu host,pmu=on -machine q35,accel=kvm $serial" "-cpu host,pmu=on"
TORTURE_QEMU_MAC=02:00:00:00:00:01
ppc="$ppc -device spapr-vlan,netdev=net0,mac=$TORTURE_QEMU_MAC"
check_qemu_args "ppc64 interactive with MAC" qemu-system-ppc64 \
	"$ppc -netdev bridge,br=br0,id=net0 $serial"

echo "1..$nchecks"
test "$nerrors" -eq 0
