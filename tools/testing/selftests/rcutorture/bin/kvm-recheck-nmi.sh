#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Usage: kvm-recheck-nmi.sh resdir [readers|calls|both]
# Exit codes are 0 for coverage, 1 for failure, and 4 for untested.
#
# Author: Kunwu Chan <kunwu.chan@gmail.com>

resdir="${1-}"
mode="${2-both}"
case "$mode" in
readers|calls|both) ;;
*) echo "Usage: $0 resdir [readers|calls|both]" >&2; exit 1 ;;
esac
if test -z "$resdir" || test ! -f "$resdir/console.log" ||
   test ! -r "$resdir/console.log"
then
	echo "FAIL: unreadable console.log in $resdir" >&2
	exit 1
fi

LC_ALL=C awk -v mode="$mode" '
function fail(message) { print "FAIL: " message; exit 1 }
function skip(message) { print "SKIP: " message; exit 4 }
{
	sub(/\r$/, "")
	sub(/^\[[[:space:]]*[0-9]+\.[0-9]+\][[:space:]]*/, "")
	sub(/^\[[[:space:]]*[CT][0-9]+\][[:space:]]*/, "")
}
/printk messages dropped/ { dropped = 1 }
/^[^[:space:]]+-torture:[[:space:]]+NMI coverage:([[:space:]]|$)/ {
	if (++summaries != 1 || results || NF != 8 ||
	    $4 !~ /^reads=(0|[1-9][0-9]*)$/ ||
	    $5 !~ /^samples=(0|[1-9][0-9]*)$/ ||
	    $6 !~ /^too-old=[01]$/ ||
	    $7 !~ /^calls=(0|[1-9][0-9]*)$/ ||
	    $8 !~ /^callbacks=(0|[1-9][0-9]*)$/) {
		malformed = 1
		next
	}
	flavor = $1
	reads = substr($4, 7)
	samples = substr($5, 9)
	too_old = ($6 == "too-old=1")
	calls = substr($7, 7)
	callbacks = substr($8, 11)
}
/^[^[:space:]]+-torture:(---)?[[:space:]]+End of test:/ {
	result_flavor = $1
	sub(/---$/, "", result_flavor)
	if (++results != 1 || result_flavor != flavor || $5 !~ /^SUCCESS:?$/)
		bad_result = 1
}
END {
	if (dropped) fail("console reports dropped printk messages")
	if (!summaries) fail("missing final NMI coverage summary")
	if (malformed) fail("invalid, duplicate or misplaced NMI coverage summary")
	if (bad_result || !results) fail("missing matching successful test completion")
	if (too_old) fail("NMI reader observed a too-old object")
	# Compare decimal strings exactly, including counts beyond awk precision.
	if (length(samples) > length(reads) ||
	    (length(samples) == length(reads) && "n" samples > "n" reads))
		fail("NMI object samples exceed reader count")
	if (mode != "readers" && "n" calls != "n" callbacks)
		fail("NMI callback count differs after cleanup")
	if (mode != "calls" && samples == "0")
		skip("no protected object sampled from NMI")
	if (mode != "readers" && calls == "0")
		skip("no callback submitted from NMI")
	printf "PASS: NMI reads=%s object-samples=%s calls=%s callbacks=%s\n", \
		reads, samples, calls, callbacks
}' < "$resdir/console.log"
