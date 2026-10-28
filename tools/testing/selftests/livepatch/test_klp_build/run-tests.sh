#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Run the klp-build tests with less output than "make run_tests": one line
# per test case, the details of any failure, and the totals.
#
# Usage: run-tests.sh [test-*.sh...]

cd "$(dirname "$0")" || exit 1

tests=("$@")
[[ ${#tests[@]} -eq 0 ]] && tests=(test-*.sh)

pass=0
fail=0
skip=0

echo "TAP version 13"

for test in "${tests[@]}"; do
	name="${test%.sh}"
	failed=0
	cases=0
	status=0

	out="$(./"$test" 2>&1)" || status=$?

	if [[ $status -eq 4 ]]; then
		echo "ok - $name # SKIP $(sed -n 's/^SKIP: //p' <<< "$out")"
		skip=$((skip + 1))
		continue
	fi

	while IFS= read -r line; do
		case "$line" in
		"TEST: "*" ... ok")
			line="${line#TEST: }"
			echo "ok - $name: ${line% ... ok}"
			pass=$((pass + 1))
			cases=$((cases + 1))
			;;
		"TEST: "*" ... not ok")
			line="${line#TEST: }"
			echo "not ok - $name: ${line% ... not ok}"
			failed=1
			cases=$((cases + 1))
			;;
		"ERROR: klp-build kselftest(s) failed" | "")
			;;
		*)
			[[ $failed -eq 1 ]] && echo "#   $line"
			;;
		esac
	done <<< "$out"

	if [[ $failed -eq 0 && ( $status -ne 0 || $cases -eq 0 ) ]]; then
		echo "not ok - $name: exited with status $status after $cases test case(s)"
		sed 's/^/#   /' <<< "$out"
		failed=1
	fi

	fail=$((fail + failed))
done

echo "1..$((pass + fail + skip))"
echo "# pass:$pass fail:$fail skip:$skip"

[[ $fail -eq 0 ]]
