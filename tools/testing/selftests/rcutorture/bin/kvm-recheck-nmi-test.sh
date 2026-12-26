#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Run the NMI coverage checker against synthetic console logs.
# Usage: kvm-recheck-nmi-test.sh
#
# Author: Kunwu Chan <kunwu.chan@gmail.com>

bindir="$(dirname "$0")"
t="$(mktemp -d -- "${TMPDIR:-/tmp}/kvm-recheck-nmi-test.XXXXXX")" || exit 1
trap 'rm -rf -- "$t"' EXIT
nfailed=0
ntested=0

check () {
	local name="$1" expected="$2" mode="$3" actual output_fd
	ntested=$((ntested + 1))
	cat > "$t/console.log" || exit 1
	exec {output_fd}> "$t/output" || exit 1
	bash "$bindir/kvm-recheck-nmi.sh" "$t" "$mode" >&"$output_fd" 2>&1
	actual=$?
	exec {output_fd}>&-
	if test "$actual" -ne "$expected"
	then
		echo "FAIL: $name returned $actual, expected $expected"
		cat "$t/output"
		nfailed=$((nfailed + 1))
	fi
}

check covered 0 both <<'EOF'
srcud-torture: NMI coverage: reads=3 samples=3 too-old=0 calls=2 callbacks=2
srcud-torture:--- End of test: SUCCESS
EOF
check no-nmi 4 both <<'EOF'
srcud-torture: NMI coverage: reads=0 samples=0 too-old=0 calls=0 callbacks=0
srcud-torture:--- End of test: SUCCESS
EOF
check callbacks-only-not-readers 4 both <<'EOF'
srcud-torture: NMI coverage: reads=0 samples=0 too-old=0 calls=2 callbacks=2
srcud-torture:--- End of test: SUCCESS
EOF
check readers-only-not-callbacks 4 both <<'EOF'
srcud-torture: NMI coverage: reads=3 samples=3 too-old=0 calls=0 callbacks=0
srcud-torture:--- End of test: SUCCESS
EOF
check no-object-sample 4 readers <<'EOF'
srcud-torture: NMI coverage: reads=3 samples=0 too-old=0 calls=2 callbacks=2
srcud-torture:--- End of test: SUCCESS
EOF
check readers-only 0 readers <<'EOF'
srcud-torture: NMI coverage: reads=3 samples=3 too-old=0 calls=0 callbacks=0
srcud-torture:--- End of test: SUCCESS
EOF
check callbacks-only 0 calls <<'EOF'
rcu-torture: NMI coverage: reads=0 samples=0 too-old=0 calls=2 callbacks=2
rcu-torture:--- End of test: SUCCESS
EOF
check too-old 1 readers <<'EOF'
srcud-torture: NMI coverage: reads=3 samples=3 too-old=1 calls=2 callbacks=2
srcud-torture:--- End of test: SUCCESS
EOF
check too-old-in-calls-mode 1 calls <<'EOF'
srcud-torture: NMI coverage: reads=3 samples=3 too-old=1 calls=2 callbacks=2
srcud-torture:--- End of test: SUCCESS
EOF
check missing-callback 1 both <<'EOF'
srcud-torture: NMI coverage: reads=3 samples=3 too-old=0 calls=2 callbacks=1
srcud-torture:--- End of test: SUCCESS
EOF
check missing-callback-without-readers 1 both <<'EOF'
srcud-torture: NMI coverage: reads=0 samples=0 too-old=0 calls=2 callbacks=1
srcud-torture:--- End of test: SUCCESS
EOF
check excess-callback 1 calls <<'EOF'
srcud-torture: NMI coverage: reads=3 samples=3 too-old=0 calls=0 callbacks=1
srcud-torture:--- End of test: SUCCESS
EOF

if test "$nfailed" -ne 0
then
	exit 1
fi
echo "PASS: $ntested NMI coverage checker cases"
