#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# perf script perfetto tests

set -e

shelldir=$(dirname "$0")
# shellcheck source=lib/setup_python.sh
. "${shelldir}"/lib/setup_python.sh

# An uninstalled perf has the python module next to it, as in python-use.sh.
module_dir=$(dirname "$(which perf)")/python
if [ -d "${module_dir}" ]; then
  export PYTHONPATH="${module_dir}${PYTHONPATH:+:${PYTHONPATH}}"
fi

# Find perfetto.py in the install directory or, failing that, the source tree.
script="${PERF_EXEC_PATH}/python/perfetto.py"
if [ ! -f "${script}" ]; then
  script="${shelldir}/../../python/perfetto.py"
fi

perfdata=$(mktemp /tmp/__perf_test_script_perfetto.perf.data.XXXXX)
trace=$(mktemp /tmp/__perf_test_script_perfetto.pftrace.XXXXX)

cleanup() {
  rm -f "${perfdata}" "${trace}"
  trap - EXIT TERM INT
}

trap_cleanup() {
  echo "Unexpected signal in ${FUNCNAME[1]}"
  cleanup
  exit 1
}
trap trap_cleanup TERM INT
trap cleanup EXIT

if ! "${PYTHON}" -c "import perf" 2> /dev/null; then
  echo "perf script perfetto test [Skipped: no perf python module]"
  exit 2
fi

if ! perf record -o "${perfdata}" -e cpu-clock -g -- perf test -w noploop > /dev/null 2>&1; then
  echo "perf script perfetto test [Skipped: failed to record cpu-clock]"
  exit 2
fi
nr_samples=$(perf script -i "${perfdata}" -F tid | wc -l)

echo "Converting ${nr_samples} samples"
if ! output=$("${PYTHON}" "${script}" --no-open -i "${perfdata}" -o "${trace}"); then
  echo "perf script perfetto test [Failed: conversion]"
  exit 1
fi
echo "${output}"

if ! echo "${output}" | grep -q "Wrote ${nr_samples} samples"; then
  echo "perf script perfetto test [Failed: expected ${nr_samples} samples]"
  exit 1
fi

# Interned strings are stored as is in the trace, so the source of the samples,
# the event and the symbol of the workload must all be in there.
for expected in linux.perf cpu-clock noploop; do
  if ! grep -q "${expected}" "${trace}"; then
    echo "perf script perfetto test [Failed: no ${expected} in trace]"
    exit 1
  fi
done

echo "perf script perfetto test [Success]"
exit 0
