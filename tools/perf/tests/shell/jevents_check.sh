#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Check that jevents.py reports unread json keys and refuses a broken table

shelldir=$(dirname "$0")
. "${shelldir}"/lib/setup_python.sh

# The check reads the tables and needs no build and no hardware, but an
# installed perf has no pmu-events/ next to the binary.
pmudir=$(readlink -f "${shelldir}/../../pmu-events")
if [ ! -f "${pmudir}/jevents.py" ] || [ ! -f "${pmudir}/metric.py" ]; then
	echo "Skipping: no pmu-events/jevents.py under ${pmudir}"
	exit 2
fi

workdir=$(mktemp -d /tmp/jevents_check.XXXXXX)
trap 'rm -rf "${workdir}"' EXIT

# A table with one key jevents.py reads and one event, so that a clean run
# says nothing and exits 0.
mkdir -p "${workdir}/arch/x86/model"
cat > "${workdir}/arch/x86/model/events.json" <<'JSON'
[
  {
    "EventName": "CHECK_TEST_EVENT",
    "EventCode": "0x1",
    "BriefDescription": "a table the check should accept"
  }
]
JSON

run_check() {
	"${PYTHON}" "${pmudir}/jevents.py" --check x86 all "${workdir}/arch"
}

run_check
if [ $? -ne 0 ]; then
	echo "pmu-events json keys [Failed: a clean table was reported]"
	exit 1
fi

# A near miss for a name jevents.py reads is reported, and the status is 1.
sed -i 's/"BriefDescription"/"BriefDescript6ion"/' \
	"${workdir}/arch/x86/model/events.json"
output=$(run_check 2>&1)
ret=$?
case "${ret}" in
1) ;;
*)	echo "pmu-events json keys [Failed: a misspelled key exited ${ret}]"
	exit 1 ;;
esac
if ! echo "${output}" | grep -q "BriefDescript6ion"; then
	echo "pmu-events json keys [Failed: the misspelled key was not reported]"
	exit 1
fi

# A table that does not parse is a failure of the check and not a finding:
# the status is 2, which this script must not pass on as a skip.
echo '{ "truncated": ' > "${workdir}/arch/x86/model/broken.json"
run_check >/dev/null 2>&1
ret=$?
if [ "${ret}" -ne 2 ]; then
	echo "pmu-events json keys [Failed: an unreadable table exited ${ret}]"
	exit 1
fi

echo "pmu-events json keys [Success]"
exit 0
