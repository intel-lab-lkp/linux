#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# 'perf data convert --to-pprof' command test

set -e

if ! perf check feature -q zlib; then
	echo "SKIP: perf built without zlib support"
	exit 2
fi

err=0
perfdata=$(mktemp /tmp/__perf_test.perf.data.XXXXXX)
result=$(mktemp /tmp/__perf_test.output.pprof.XXXXXX)
result_lazy=$(mktemp /tmp/__perf_test.output.pprof.lazy.XXXXXX)

cleanup()
{
	rm -f "${perfdata}" "${result}" "${result_lazy}"
	trap - EXIT TERM INT
}
trap cleanup EXIT TERM INT

validate_pprof()
{
	file="$1"
	label="$2"

	if ! gzip -t "$file" 2>/dev/null; then
		echo "$label: invalid gzip stream [FAILED]"
		err=1
		return
	fi

	raw_size=$(gzip -dc "$file" | wc -c)
	if [ "$raw_size" -le 0 ]; then
		echo "$label: empty decompressed payload [FAILED]"
		err=1
		return
	fi

	if command -v go >/dev/null 2>&1; then
		if ! go tool pprof -top "$file" >/dev/null 2>&1; then
			echo "$label: go tool pprof -top failed [FAILED]"
			err=1
			return
		fi
		if ! go tool pprof -traces "$file" >/dev/null 2>&1; then
			echo "$label: go tool pprof -traces failed [FAILED]"
			err=1
			return
		fi
	fi

	echo "$label [SUCCESS]"
}

test_pprof_convert()
{
	perf record -o "$perfdata" -F 99 -g -- perf test -w noploop
	perf data convert --to-pprof "$result" --force -i "$perfdata"
	validate_pprof "$result" "pprof file conversion"
}

test_pprof_lazy_parity()
{
	perf data convert --to-pprof "$result_lazy" --lazy-load-symbols \
		--force -i "$perfdata"
	validate_pprof "$result_lazy" "pprof --lazy-load-symbols conversion"

	if ! cmp -s "$result" "$result_lazy"; then
		echo "pprof eager vs --lazy-load-symbols mismatch [FAILED]"
		err=1
		return
	fi
	echo "pprof eager vs --lazy-load-symbols parity [SUCCESS]"
}

test_pprof_dwarf()
{
	if ! perf check feature -q libdw-dwarf-unwind &&
	   ! perf check feature -q libunwind; then
		echo "pprof DWARF call-graph skipped (no DWARF unwind support)"
		return
	fi
	if ! perf record -o "$perfdata" -F 99 --call-graph dwarf -- \
	     perf test -w noploop >/dev/null 2>&1; then
		echo "pprof DWARF call-graph skipped (record unsupported)"
		return
	fi
	perf data convert --to-pprof "$result" --force -i "$perfdata"
	validate_pprof "$result" "pprof DWARF call-graph conversion"

	if command -v go >/dev/null 2>&1; then
		# Verify DWARF unwinding produced multi-frame stacks (>1 frame).
		if ! go tool pprof -traces "$result" | awk '
			/^---/ { if (n > 1) ok = 1; n = 0; next }
			/^[[:space:]]+/ { n++ }
			END { exit !(ok || n > 1) }'; then
			echo "pprof DWARF call-graph: expected multi-frame stacks [FAILED]"
			err=1
			return
		fi
	fi
	echo "pprof DWARF call-graph multi-frame check [SUCCESS]"
}

test_pprof_pipe()
{
	perf record -o - -F 99 -g -- perf test -w noploop | \
		perf data convert --to-pprof - -i - > "$result"
	validate_pprof "$result" "pprof pipe conversion"

	perf record -o - -F 99 -g -- perf test -w noploop | \
		perf data convert --to-pprof "$result" --force
	validate_pprof "$result" "pprof pipe conversion (implicit stdin)"
}

test_pprof_convert
test_pprof_lazy_parity
test_pprof_dwarf
test_pprof_pipe

exit ${err}
