#!/bin/sh
# SPDX-License-Identifier: GPL-2.0

KSFT_SKIP=4

skip()
{
	printf 'SKIP: %s\n' "$1"
	exit "$KSFT_SKIP"
}

[ "$(id -u)" -eq 0 ] || skip "requires root to mount a disposable EXT4 image"

for command in mkfs.ext4 mount umount truncate e2fsck; do
	command -v "$command" >/dev/null 2>&1 || skip "missing $command"
done

test_dir=$(mktemp -d) || exit 1
mounted=0

cleanup()
{
	if [ "$mounted" -eq 1 ]; then
		umount "$test_dir/mnt" || true
	fi
	rm -rf "$test_dir"
}
trap cleanup EXIT INT TERM

truncate -s 32M "$test_dir/fs.img" || exit 1
mkfs.ext4 -q -F -b 1024 -O ea_inode -J size=1 "$test_dir/fs.img" || exit 1
mkdir "$test_dir/mnt" || exit 1
mount -t ext4 -o loop "$test_dir/fs.img" "$test_dir/mnt" || exit 1
mounted=1

test_bin="$(dirname "$0")/ext4_xattr_journal_credits"
"$test_bin" "$test_dir/mnt" || exit $?

umount "$test_dir/mnt" || exit 1
mounted=0
e2fsck -fn "$test_dir/fs.img"
