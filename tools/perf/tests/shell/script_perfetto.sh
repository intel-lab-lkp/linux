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
decompressed=$(mktemp /tmp/__perf_test_script_perfetto.decompressed.XXXXX)

cleanup() {
  rm -f "${perfdata}" "${trace}" "${decompressed}"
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

# Checks that trace $1 has compression $2 and writes it decompressed to $3.
decompress() {
  "${PYTHON}" - "$@" <<'PYEOF'
import gzip, importlib, sys
path, compression, out = sys.argv[1:]
try:
    zstd = importlib.import_module('compression.zstd')
except ImportError:
    zstd = None
if compression == 'auto':
    compression = 'zstd' if zstd else 'gzip'
gzip_magic, zstd_magic = b'\x1f\x8b', b'\x28\xb5\x2f\xfd'
with open(path, 'rb') as f:
    data = f.read()
if compression == 'gzip' and data.startswith(gzip_magic):
    data = gzip.decompress(data)
elif compression == 'zstd' and zstd and data.startswith(zstd_magic):
    data = zstd.decompress(data)
elif compression != 'none' or data.startswith((gzip_magic, zstd_magic)):
    sys.exit(f'{path} does not have {compression} compression')
with open(out, 'wb') as f:
    f.write(data)
PYEOF
}

test_compression() {
  local compression=$1

  echo "Converting ${nr_samples} samples with ${compression} compression"
  if ! output=$("${PYTHON}" "${script}" --no-open --compression "${compression}" \
                -i "${perfdata}" -o "${trace}"); then
    echo "perf script perfetto test [Failed: ${compression} conversion]"
    return 1
  fi
  echo "${output}"

  if ! echo "${output}" | grep -q "Wrote ${nr_samples} samples"; then
    echo "perf script perfetto test [Failed: expected ${nr_samples} samples]"
    return 1
  fi

  if ! decompress "${trace}" "${compression}" "${decompressed}"; then
    echo "perf script perfetto test [Failed: ${compression} trace]"
    return 1
  fi

  # Interned strings are stored as is in the trace, so the source of the
  # samples, the event and the symbol of the workload must all be in there.
  for expected in linux.perf cpu-clock noploop; do
    if ! grep -qa "${expected}" "${decompressed}"; then
      echo "perf script perfetto test [Failed: no ${expected} in ${compression} trace]"
      return 1
    fi
  done
}

compressions="none gzip auto"
if "${PYTHON}" -c "import compression.zstd" 2> /dev/null; then
  compressions="${compressions} zstd"
fi
for compression in ${compressions}; do
  test_compression "${compression}" || exit 1
done

echo "perf script perfetto test [Success]"
exit 0
