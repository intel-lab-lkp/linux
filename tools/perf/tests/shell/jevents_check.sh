#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# jevents_check: an unknown key in a table is reported (no_mlock)
#
# A key that is spelled differently is dropped without a word, so the keys of
# the tables are checked against the list jevents.py reads.

jevents=$(dirname "$0")/../../pmu-events/jevents.py
[ -r "${jevents}" ] || exit 2

tmp=$(mktemp -d)
trap 'rm -rf "${tmp}"' EXIT
tables="${tmp}/arch/x86/model"
mkdir -p "${tables}"

# Known keys pass.
printf '[{"EventName": "a", "EventCode": "0x1"}]\n' > "${tables}/events.json"
python3 "${jevents}" x86 all "${tmp}/arch" --check > /dev/null || exit 1

# A key the generator does not read is reported.
printf '[{"EventName": "a", "NotAKey": "x"}]\n' > "${tables}/events.json"
python3 "${jevents}" x86 all "${tmp}/arch" --check > /dev/null && exit 1

exit 0
