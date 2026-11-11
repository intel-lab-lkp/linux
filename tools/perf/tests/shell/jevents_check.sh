#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# perf jevents tests: --check reports a key the generator does not read, and an
# architecture that is not there is an error rather than a clean tree.

set -e

shelldir=$(dirname "$0")
jevents="${shelldir}/../../pmu-events/jevents.py"
python=${PYTHON:-python3}
tmpdir=$(mktemp -d "${TMPDIR:-/tmp}/jevents-check.XXXXXX") || exit 2
trap 'rm -rf "${tmpdir}"' EXIT

# An installed perf has the test but not the generator, and a python that cannot
# run the generator is not a failure of the check.
[ -r "${jevents}" ] || exit 2
"${python}" -c 'import sys; sys.exit(sys.version_info[0] != 3)' 2>/dev/null ||
	exit 2

mkdir -p "${tmpdir}/x86/model" "${tmpdir}/empty" "${tmpdir}/common" \
	"${tmpdir}/test"

# The name of a metricgroup is not a key, even when it is spelled like one.
printf '{"Unit": "a description"}\n' \
	> "${tmpdir}/x86/model/events-metricgroups.json"
printf '[{"EventName": "test", "EventCode": "0x1", "BriefDescription": "b"}]\n' \
	> "${tmpdir}/x86/events.json"

rc=0
"${python}" "${jevents}" --check x86 all "${tmpdir}" 2>"${tmpdir}/stderr" ||
	rc=$?
if [ "${rc}" -ne 0 ]; then
	cat "${tmpdir}/stderr"
	echo "a clean tree was reported, status ${rc}"
	exit 1
fi

printf '[{"EventName": "test", "BriefDeuxcription": "b"}]\n' \
	> "${tmpdir}/x86/events.json"

rc=0
"${python}" "${jevents}" --check x86 all "${tmpdir}" 2>"${tmpdir}/stderr" ||
	rc=$?
if [ "${rc}" -ne 1 ]; then
	cat "${tmpdir}/stderr"
	echo "expected 1 for an unknown key, got ${rc}"
	exit 1
fi
grep -q 'unknown key "BriefDeuxcription"' "${tmpdir}/stderr" ||
	{ echo "the unknown key was not named"; exit 1; }

for arch in x86typo .. empty; do
	rc=0
	"${python}" "${jevents}" --check "${arch}" all "${tmpdir}" 2>/dev/null ||
		rc=$?
	if [ "${rc}" -ne 2 ]; then
		echo "expected 2 for the architecture '${arch}', got ${rc}"
		exit 1
	fi
done

exit 0
