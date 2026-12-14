#!/bin/bash
# CoreSight Java JIT source lines and code address reuse
# SPDX-License-Identifier: GPL-2.0

set -e
set -o pipefail

script_dir=$(dirname "$0")

# perf inject needs libdw to add source lines to the JIT ELF files.
perf check feature -q dwarf || exit 2
perf list pmu | grep cs_etm > /dev/null || exit 2

# Require TRBE so that the trace always has virtual timestamps.
if ! ls /sys/bus/coresight/devices/trbe* > /dev/null 2>&1; then
	echo "No TRBE sinks, skipping"
	exit 2
fi
command -v java > /dev/null || exit 2
command -v javac > /dev/null || exit 2
for lib in "${LIBJVMTI:-}" \
	"$(dirname "$(readlink -f "$(type -P perf)")")/libperf-jvmti.so" \
	"$(dirname "$(readlink -f "$(type -P perf)")")/../lib64/libperf-jvmti.so" \
	"$(dirname "$(readlink -f "$(type -P perf)")")/../lib/libperf-jvmti.so" \
	"${PREFIX:-/usr}/lib64/libperf-jvmti.so" "${PREFIX:-/usr}/lib/libperf-jvmti.so"; do
	if [ -f "$lib" ]; then
		LIBJVMTI=$(readlink -f "$lib")
		break
	fi
done
[ -f "${LIBJVMTI:-}" ] || { echo "SKIP: missing libperf-jvmti.so"; exit 2; }

tmpdir=$(mktemp -d /tmp/__perf_test.coresight_java_jit.XXXXX)

cleanup() {
	rm -rf "${tmpdir}"
	trap - EXIT TERM INT
}

trap_cleanup() {
	cleanup
	exit 1
}
trap trap_cleanup EXIT TERM INT

javac -g --release 11 -d "$tmpdir" "$script_dir/lib/PerfJit.java"
mkfifo "$tmpdir/ctl" "$tmpdir/ack"
export JITDUMPDIR="$tmpdir" JITDUMP_USE_ARCH_TIMESTAMP=1

# A small code cache and class unloading encourage address reuse.
perf record -o "$tmpdir/data" -e cs_etm//u -D -1 \
	--control "fifo:$tmpdir/ctl,$tmpdir/ack" -- \
	java -Xbatch -XX:-TieredCompilation -XX:CompileThreshold=100 \
	-XX:+UnlockDiagnosticVMOptions -XX:+DebugNonSafepoints \
	'-XX:CompileCommand=compileonly,PerfJit$*::run' \
	-XX:ReservedCodeCacheSize=4m -XX:+UseSerialGC \
	-agentpath:"$LIBJVMTI" -cp "$tmpdir" PerfJit "$tmpdir/ctl" "$tmpdir/ack"

perf inject --jit -b \
	-i "$tmpdir/data" -o "$tmpdir/injected.data"

perf script \
	-i "$tmpdir/injected.data" --itrace=i1i -F ip,srcline \
	--symbols 'PerfJit$First.run(),PerfJit$Second.run()' > "$tmpdir/script"

# The workload runs eight pairs of First.run() and Second.run().
awk '/\/\/ TRACE$/ { lines = lines "PerfJit.java:" NR "\n" }
     END { for (i = 0; i < 8; i++) printf "%s", lines }' \
	"$script_dir/lib/PerfJit.java" > "$tmpdir/expected"

# Ignore entry/return lines and retain the order of the marked Java lines.
sed -n 's/^.*PerfJit\.java:/PerfJit.java:/p' "$tmpdir/script" | uniq > "$tmpdir/lines"
grep -Fxf "$tmpdir/expected" "$tmpdir/lines" > "$tmpdir/actual" || true
diff -u "$tmpdir/expected" "$tmpdir/actual"
echo "Java JIT source lines match the expected sequence"

cleanup
exit 0
