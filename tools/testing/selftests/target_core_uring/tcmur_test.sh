#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Export a target_core_uring device through tcm_loop, serve it with
# tcmur_server and check the resulting SCSI disk against the backing file.

DIR=$(dirname "$(readlink -f "$0")")
KSFT_SKIP=4
T=/sys/kernel/config/target
C=$T/core/uring_70/tcmur_test
WWN=naa.5001405074636d75
L=$T/loopback/$WWN/tpgt_1
SIZE=$((256 << 20))
IMG=$(mktemp /tmp/tcmur_test.XXXXXX)
PAT=$(mktemp /tmp/tcmur_test.XXXXXX)
server=
dev=
fail=0

[ "$(id -u)" = 0 ] || { echo "SKIP: need root"; exit $KSFT_SKIP; }
modprobe -q target_core_uring && modprobe -q tcm_loop ||
	{ echo "SKIP: need target_core_uring and tcm_loop"; exit $KSFT_SKIP; }

check() {	# <name> <command...>
	local name=$1; shift

	if "$@"; then
		echo "ok $name"
	else
		echo "not ok $name"
		fail=1
	fi
}

# setup <control parameters> <serve|idle> [server arguments...]
setup() {
	local params=$1 serve=$2 before cdev; shift 2

	truncate -s 0 "$IMG"; truncate -s $SIZE "$IMG"
	mkdir -p $C
	echo "dev_size=$SIZE,nr_queues=2,queue_depth=32$params" > $C/control
	echo 1 > $C/enable
	echo 1 > $C/attrib/emulate_tpu
	echo 1 > $C/attrib/emulate_tpws
	echo 1 > $C/attrib/emulate_write_cache
	cdev=$(grep -o '/dev/tcmur[0-9]*' $C/info)
	udevadm settle

	if [ "$serve" = serve ]; then
		"$DIR"/tcmur_server "$@" "$cdev" "$IMG" &
		server=$!
		sleep 1
	fi

	before=$(lsblk -dno NAME | sort)
	mkdir -p $L
	echo naa.5001405074636d76 > $L/nexus
	mkdir $L/lun/lun_0
	ln -s $C $L/lun/lun_0/tcmur_test
	for _ in $(seq 40); do
		dev=$(comm -13 <(echo "$before") <(lsblk -dno NAME | sort) | head -1)
		[ -n "$dev" ] && break
		sleep 0.5
	done
	udevadm settle
	dev=/dev/$dev
}

teardown() {
	rm $L/lun/lun_0/tcmur_test
	rmdir $L/lun/lun_0 $L $T/loopback/$WWN
	rmdir $C "$(dirname $C)"
	# Wait for the server, which exits when the device goes
	if [ -n "$server" ]; then
		wait $server 2>/dev/null
		server=
	fi
}

same_as_image() {	# <offset MiB> <count MiB> <file>
	cmp -s <(dd if="$IMG" bs=1M skip="$1" count="$2" status=none) "$3"
}

test_io() {	# <name> [server arguments...]
	local name=$1 blocks; shift

	setup "" serve "$@"
	dd if=/dev/urandom of="$PAT" bs=1M count=8 status=none

	dd if="$PAT" of=$dev bs=1M seek=16 oflag=direct status=none
	check "$name write" same_as_image 16 8 "$PAT"
	check "$name read" cmp -s \
		<(dd if=$dev bs=1M skip=16 count=8 iflag=direct status=none) "$PAT"
	check "$name flush" dd if="$PAT" of=$dev bs=1M seek=32 conv=fsync \
		status=none

	blocks=$(stat -c %b "$IMG")
	blkdiscard -o $((16 << 20)) -l $((8 << 20)) $dev
	check "$name unmap" [ "$(stat -c %b "$IMG")" -lt "$blocks" ]

	if command -v sg_write_same > /dev/null; then
		dd if=/dev/zero of="$PAT" bs=1M count=1 status=none
		sg_write_same --in=/dev/zero --lba=$((32 << 11)) --num=2048 \
			--xferlen=512 $dev > /dev/null 2>&1
		check "$name write same" same_as_image 32 1 "$PAT"
	else
		echo "ok $name write same # SKIP no sg_write_same"
	fi
	teardown
}

test_io copy
test_io "zero copy" -z

# Check that a new server takes over after the first one is killed
setup "" serve
kill -9 $server; wait $server 2>/dev/null
for _ in $(seq 20); do
	"$DIR"/tcmur_server "$(grep -o '/dev/tcmur[0-9]*' $C/info)" "$IMG" \
		2>/dev/null &
	server=$!
	sleep 0.5
	kill -0 $server 2>/dev/null && break
done
check "server restart" dd if=$dev of=/dev/null bs=1M count=8 iflag=direct \
	status=none
teardown

# Check that commands fail after cmd_time_out seconds without a server
setup ",cmd_time_out=1" idle
start=$(date +%s)
dd if=$dev of=/dev/null bs=4k count=1 iflag=direct status=none 2>/dev/null
check "command timeout" [ $? -ne 0 -a $(($(date +%s) - start)) -lt 30 ]
teardown

rm -f "$IMG" "$PAT"
exit $fail
