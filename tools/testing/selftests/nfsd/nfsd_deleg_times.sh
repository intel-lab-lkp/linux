#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Timestamp delegations (RFC 9754) as a local process on the server sees
# them. An NFSv4.2 client mounts a tmpfs exported by an nfsd running in a
# private network and mount namespace, over loopback, and writes files
# under OPEN_DELEGATE_WRITE_ATTRS_DELEG delegations. A local process
# stats the exported files directly.
#
# - The client is the authority for the file's times while it holds the
#   delegation: its flushed WRITE doesn't move mtime, and when it returns
#   the delegation, the mtime the client gave its write is the file's
#   mtime. mtime never goes back below what a local process saw.
# - A time the client sets past the server's mtime is applied when the
#   delegation is returned.
#
# The server, its exports, mountd and its lease and grace settings live
# and die with the namespaces. LOCALIO, which would bypass nfsd for the
# client's I/O, can only be turned off for the whole host: it is off
# while the test runs, and restored afterwards.
#
# Needs root, unshare, ip, and nfs-utils (rpc.nfsd, rpc.mountd, exportfs,
# mount.nfs4).

SELF="$(readlink -f "$0")"
DIR="$(dirname "$SELF")"
source "${DIR}"/../kselftest/ktap_helpers.sh

# stat's decimal point and the messages matched below
export LC_ALL=C

NFSD=/proc/fs/nfsd
LOCALIO=/sys/module/nfs/parameters/localio_enabled
LOCK=/run/nfsd_deleg_times.lock
NS_ARG=--in-private-namespaces
WORK=
MOUNTD_PID=
NFSD_STARTED=
SAVED_LOCALIO=
DELEG=

skip_all() {
	ktap_skip_all "$*"
	exit "$KSFT_SKIP"
}

# Outside the namespaces: check what's needed, then run in new ones. An
# argument marks the run inside them, which an inherited environment
# can't do, and the run inside checks that they are new.
if [ "$1" != "$NS_ARG" ]; then
	ktap_print_header
	[ "$(id -u)" -eq 0 ] || skip_all "must be run as root"
	for cmd in unshare ip flock rpc.nfsd rpc.mountd exportfs mount.nfs4 \
		   stat timeout touch; do
		command -v $cmd > /dev/null || skip_all "$cmd not found"
	done
	# nfsd grants delegations only if leases are enabled
	[ "$(cat /proc/sys/fs/leases-enable 2> /dev/null)" != 0 ] ||
		skip_all "leases are disabled (fs.leases-enable)"
	unshare --net --mount true 2> /dev/null ||
		skip_all "can't create network and mount namespaces"
	# One instance at a time: LOCALIO is shared by the whole host
	exec 9> "$LOCK" || skip_all "can't create $LOCK"
	flock -n 9 || skip_all "another instance is running"
	exec unshare --net --mount --propagation private "$BASH" "$SELF" "$NS_ARG"
fi

# setup() overlays /run, /var/lib/nfs and the NFS configuration, and
# starts nfsd: do that only in namespaces of this test's own, whatever
# the argument says,
for ns in net mnt; do
	self=$(readlink /proc/self/ns/$ns) && init=$(readlink /proc/1/ns/$ns) &&
		[ "$self" != "$init" ] ||
		skip_all "$NS_ARG given outside new namespaces"
done
# and only with the instance lock, which the run outside passes on fd 9
flock -n 9 2> /dev/null || skip_all "$NS_ARG given without the instance lock"

cleanup() {
	# Restore LOCALIO first, and even if the runner's timeout fires
	# now, so that a stuck unmount can't leave it off host-wide
	trap '' HUP INT TERM
	[ -n "$SAVED_LOCALIO" ] && echo "$SAVED_LOCALIO" > "$LOCALIO"
	exec 3>&- 2>/dev/null
	if [ -n "$WORK" ]; then
		# A plain unmount lets the client's last RPCs, such as a
		# delayed CLOSE, finish while nfsd still answers them. TERM
		# is ignored here and the runner doesn't follow it with
		# KILL, so bound it, or a stuck one would hang the runner.
		timeout -s KILL 60 umount "$WORK/mnt" 2>/dev/null ||
			umount -f -l "$WORK/mnt" 2>/dev/null
		exportfs -u "127.0.0.1:$WORK/export" 2>/dev/null
	fi
	# All in this test's own network namespace
	[ -n "$NFSD_STARTED" ] && rpc.nfsd 0 2>/dev/null
	# mountd ignores TERM while it starts, and has nothing to save
	[ -n "$MOUNTD_PID" ] && kill -KILL "$MOUNTD_PID" 2>/dev/null &&
		wait "$MOUNTD_PID" 2>/dev/null
	if [ -n "$WORK" ]; then
		umount "$WORK/export" 2>/dev/null
		rm -rf "$WORK"
	fi
}

# A file's mtime in nanoseconds, as stat(2) reports it
mtime_ns() {
	local t

	t=$(stat -c %.9Y "$1") || return 1
	echo $(( ${t%.*} * 1000000000 + 10#${t#*.} ))
}

ns_to_ts() {
	printf '%d.%09d' $(( $1 / 1000000000 )) $(( $1 % 1000000000 ))
}

deleg_state() {
	grep -h "type: deleg" $NFSD/clients/*/states 2>/dev/null | grep "\"/$1\""
}

# Open $1 on the client as fd 3 until the open gets a write delegation,
# and set DELEG to its state line. Grace has to end first. Not run in a
# subshell, which would close fd 3.
open_with_deleg() {
	for _ in $(seq 1 60); do
		exec 3<>"$WORK/mnt/$1"
		DELEG=$(deleg_state "$1")
		[ -n "$DELEG" ] && return 0
		exec 3>&-
		sleep 1
	done
	return 1
}

# Break the client's delegation on $1 with a local open, which waits for
# the client to return it, then wait until nfsd no longer lists it.
return_deleg() {
	timeout 60 cat "$WORK/export/$1" > /dev/null || return 1
	for _ in $(seq 1 30); do
		[ -z "$(deleg_state "$1")" ] && return 0
		sleep 1
	done
	return 1
}

# Open $1 with a timestamp delegation, or report why the test can't
# run. Returns 1 for a failure, 2 for a skip, after reporting either.
open_with_ts_deleg() {
	local name=$1 what=$2

	if ! open_with_deleg "$name"; then
		ktap_test_fail "$what: no write delegation"
		return 1
	fi
	case "$DELEG" in
	*"access: wa"*) return 0 ;;
	esac
	exec 3>&-
	ktap_test_skip "$what: client didn't get a timestamp delegation"
	return 2
}

setup() {
	local err saved

	ip link set lo up || return 1
	# Private copies of the state nfs-utils keeps in files
	mount -t tmpfs tmpfs /run || return 1
	mount -t tmpfs tmpfs /var/lib/nfs || return 1
	mkdir -p /var/lib/nfs/v4recovery
	touch /var/lib/nfs/etab /var/lib/nfs/rmtab
	# And empty configuration: the host's could put that state outside
	# the masks (state-directory-path), reapply its own lease and grace
	# times, or move the server or the mount off what this test expects
	: > /run/empty.conf || return 1
	for conf in /etc/nfs.conf /etc/nfsmount.conf; do
		if [ -e "$conf" ]; then
			mount --bind /run/empty.conf "$conf" || return 1
		fi
		if [ -d "$conf.d" ]; then
			mount -t tmpfs tmpfs "$conf.d" || return 1
		fi
	done

	modprobe nfsd 2> /dev/null
	# Without a mount of its own, $NFSD would be the host's
	mount -t nfsd nfsd $NFSD 2> /dev/null || skip_all "can't mount nfsd"
	[ -e $NFSD/threads ] || skip_all "nfsd not available"
	[ -e $NFSD/versions ] && grep -q "+4" $NFSD/versions ||
		skip_all "nfsd has no NFSv4 support"
	modprobe nfsv4 2> /dev/null
	grep -qw nfs4 /proc/filesystems || skip_all "no NFSv4 client"

	if [ -e "$LOCALIO" ]; then
		saved=$(cat "$LOCALIO") || return 1
		echo N > "$LOCALIO" || skip_all "can't turn LOCALIO off"
		# Restore only what was turned off
		SAVED_LOCALIO=$saved
	fi

	WORK=$(mktemp -d) || return 1
	mkdir "$WORK/export" "$WORK/mnt" || return 1
	mount -t tmpfs -o size=64M tmpfs "$WORK/export" || return 1

	echo 10 > $NFSD/nfsv4leasetime || return 1
	echo 10 > $NFSD/nfsv4gracetime || return 1
	exportfs -o rw,no_root_squash,fsid=0,insecure,no_subtree_check \
		"127.0.0.1:$WORK/export" || return 1
	# NFSv4 only: no rpcbind, no MOUNT protocol, no lockd. Without the
	# instance lock, so that a mountd left behind can't hold it.
	rpc.mountd -F -N 2 -N 3 9>&- &
	MOUNTD_PID=$!
	rpc.nfsd -N 2 -N 3 4 2> /dev/null || rpc.nfsd -N 3 4 || return 1
	NFSD_STARTED=1

	if ! err=$(mount -t nfs4 -o vers=4.2 127.0.0.1:/ "$WORK/mnt" 2>&1); then
		case "$err" in
		*"not supported"*) skip_all "no NFSv4.2 client: $err" ;;
		esac
		ktap_print_msg "$err"
		return 1
	fi
}

# While the client holds the delegation, its flushed WRITE doesn't move
# the file's mtime. Once the delegation is returned, the mtime the client
# gave its write is the file's mtime, so mtime doesn't go back below
# anything a local process saw.
test_flushed_write() {
	local what="flushed write" before client during after

	open_with_ts_deleg f1 "$what" || return
	before=$(mtime_ns "$WORK/export/f1") ||
		{ ktap_test_fail "$what: stat failed"; return; }
	# A stamp of the WRITE would differ from the mtime at create
	sleep 0.1
	printf 'data' >&3 || { ktap_test_fail "$what: write failed"; return; }
	sync "$WORK/mnt/f1" || { ktap_test_fail "$what: sync failed"; return; }
	client=$(mtime_ns "$WORK/mnt/f1") &&
		during=$(mtime_ns "$WORK/export/f1") ||
		{ ktap_test_fail "$what: stat failed"; return; }

	return_deleg f1 ||
		{ ktap_test_fail "$what: delegation not returned"; return; }
	after=$(mtime_ns "$WORK/export/f1") ||
		{ ktap_test_fail "$what: stat failed"; return; }
	exec 3>&-

	ktap_print_msg "local mtime at open $(ns_to_ts "$before")," \
		"after the flushed write $(ns_to_ts "$during")," \
		"client mtime $(ns_to_ts "$client")," \
		"after return $(ns_to_ts "$after")"
	if [ "$during" -ne "$before" ]; then
		ktap_test_fail "$what: mtime moved while the client held the delegation"
	elif [ "$client" -le "$before" ]; then
		ktap_test_fail "$what: client's mtime didn't move with its write"
	elif [ "$after" -ne "$client" ]; then
		ktap_test_fail "$what: client's mtime not applied on return"
	else
		ktap_test_pass "$what: client's mtime applied on return"
	fi
}

# A time the client sets past the server's mtime is applied on return.
test_newer_client_time() {
	local what="newer client time" server want before after

	open_with_ts_deleg f2 "$what" || return
	printf 'data' >&3 || { ktap_test_fail "$what: write failed"; return; }
	sync "$WORK/mnt/f2" || { ktap_test_fail "$what: sync failed"; return; }
	server=$(mtime_ns "$WORK/export/f2") ||
		{ ktap_test_fail "$what: stat failed"; return; }
	# Half a second past the server's mtime, and in the past by the return
	want=$(( server + 500000000 ))
	sleep 1
	touch -m -d "@$(ns_to_ts "$want")" "$WORK/mnt/f2" ||
		{ ktap_test_fail "$what: touch failed"; return; }

	# The time must still be the client's alone, under its delegation
	before=$(mtime_ns "$WORK/export/f2") ||
		{ ktap_test_fail "$what: stat failed"; return; }
	if [ -z "$(deleg_state f2)" ] || [ "$before" -eq "$want" ]; then
		ktap_test_fail "$what: delegation returned before the recall"
		return
	fi

	return_deleg f2 ||
		{ ktap_test_fail "$what: delegation not returned"; return; }
	after=$(mtime_ns "$WORK/export/f2") ||
		{ ktap_test_fail "$what: stat failed"; return; }
	exec 3>&-

	ktap_print_msg "server mtime $(ns_to_ts "$server")," \
		"client set $(ns_to_ts "$want"), after return $(ns_to_ts "$after")"
	if [ "$after" -eq "$want" ]; then
		ktap_test_pass "$what: applied on return"
	else
		ktap_test_fail "$what: applied on return"
	fi
}

trap cleanup EXIT
setup || ktap_exit_fail_msg "setting up the NFS export failed"
ktap_set_plan 2
test_flushed_write
test_newer_client_time
# If neither test got a timestamp delegation, nothing was tested
if [ "$KTAP_CNT_SKIP" -eq "$KSFT_NUM_TESTS" ]; then
	ktap_print_totals
	exit "$KSFT_SKIP"
fi
ktap_finished
