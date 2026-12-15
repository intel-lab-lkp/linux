#!/bin/bash
# SPDX-License-Identifier: GPL-2.0

. "$(cd "$(dirname "$0")" && pwd)"/test_common.sh

ERR_CODE=0
CANCEL_PROG="$(_ublk_test_top_dir)/ublk_cancel_ready"

if ! _have_feature "QUIESCE"; then
	exit "$UBLK_SKIP_CODE"
fi

_prep_test "recover" "cancel commands arriving after the quiesce scan"

late_commit()
{
	local id pid state busy i ret=255

	id=$(_add_ublk_dev -t fault_inject -q 1 -d 2 -r 1 \
		--no_auto_part_scan --delay_us 3000000) || return $?
	# One busy tag and one idle FETCH let QUIESCE_DEV finish its scan
	# while fault_inject is still delaying the first I/O's COMMIT.
	timeout 15 dd if=/dev/zero of="/dev/ublkb$id" oflag=direct \
		bs=4k count=1 > "$UBLK_TMP" 2>&1 &
	pid=$!
	for ((i = 0; i < 40; i++)); do
		busy=$(awk '{ print $1 + $2 }' "/sys/block/ublkb$id/inflight")
		[ "$busy" -gt 0 ] && break
		kill -0 "$pid" 2>/dev/null || break
		sleep 0.05
	done
	if [ "$busy" -gt 0 ] && kill -0 "$pid" 2>/dev/null && \
		"$UBLK_PROG" quiesce -n "$id"; then
		if wait "$pid"; then
			pid=""
			for ((i = 0; i < 50; i++)); do
				state=$(_get_ublk_dev_state "$id")
				[ "$state" = "QUIESCED" ] && break
				sleep 0.1
			done
			if [ "$state" = "QUIESCED" ]; then
				echo "delayed COMMIT: write completed, device QUIESCED"
				ret=0
			else
				echo "delayed COMMIT left device $state"
			fi
		fi
	else
		echo "could not quiesce while the delayed write was in flight"
	fi
	if [ -n "$pid" ]; then
		kill "$pid" 2>/dev/null
		wait "$pid" 2>/dev/null
	fi
	[ "$ret" -eq 0 ] || cat "$UBLK_TMP"
	# Do not let cleanup's second cancel scan satisfy the assertion above.
	"$UBLK_PROG" del -n "$id" >/dev/null 2>&1
	return "$ret"
}

late_commit || ERR_CODE=255
if _have_feature "NEED_GET_DATA"; then
	timeout 20 "$CANCEL_PROG" late_get_data || ERR_CODE=255
fi

if _have_feature "ZERO_COPY"; then
	timeout 20 "$CANCEL_PROG" held_commit || ERR_CODE=255
fi

_cleanup_test
_show_result "$TID" "$ERR_CODE"
