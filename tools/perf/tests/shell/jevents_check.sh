#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# jevents_check: an unknown key in a table is reported (no_mlock)
#
# A key that is spelled differently is dropped without a word, so the keys of
# the tables are checked against the list jevents.py reads.

jevents=$(dirname "$0")/../../pmu-events/jevents.py
python=${PYTHON:-python3}

# An installed perf has the test but not the generator, and a python that
# cannot run the generator is not a failure of the check.
[ -r "${jevents}" ] || exit 2
command -v "${python}" > /dev/null || exit 2

tmp=$(mktemp -d)
trap 'rm -rf "${tmp}"' EXIT
tables="${tmp}/arch/x86/model"
mkdir -p "${tables}"

# Known keys pass.
printf '[{"EventName": "a", "EventCode": "0x1"}]\n' > "${tables}/events.json"
"${python}" "${jevents}" --check "${tmp}/arch" > /dev/null || exit 1

# A key the generator does not read is reported.
printf '[{"EventName": "a", "NotAKey": "x"}]\n' > "${tables}/events.json"
"${python}" "${jevents}" --check "${tmp}/arch" > /dev/null && exit 1

# A directory that is not there is an error, not a clean tree.
"${python}" "${jevents}" --check "${tmp}/nodir" > /dev/null 2>&1 && exit 1

# The key is an option, so "--check=DIR" works the same as "--check DIR".
printf '[{"EventName": "a", "EventCode": "0x1"}]\n' > "${tables}/events.json"
"${python}" "${jevents}" "--check=${tmp}/arch" > /dev/null || exit 1

exit 0
