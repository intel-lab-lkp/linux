#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# pmu-events.dir overlay and export tests (no_mlock)

set -e

shelldir=$(dirname "$0")
tmpdir=$(mktemp -d /tmp/__perf_test.pmu_events_dir.XXXXX)

cleanup() {
  rm -rf "${tmpdir}"
  trap - EXIT TERM INT
}

trap_cleanup() {
  cleanup
  exit 1
}
trap trap_cleanup EXIT TERM INT

test_export_roundtrip() {
  echo "perf list --export-dir round-trip test"
  perf list -j -o "${tmpdir}/baseline.json" sw metric metricgroup
  perf list --export-dir "${tmpdir}/export" sw metric metricgroup
  [ -d "${tmpdir}/export" ]

  cat > "${tmpdir}/export_config" <<EOF
[pmu-events]
	dir = ${tmpdir}/export
EOF

  PERF_CONFIG="${tmpdir}/export_config" \
    perf list -j -o "${tmpdir}/roundtrip.json" sw metric metricgroup
  diff -u "${tmpdir}/baseline.json" "${tmpdir}/roundtrip.json"

  perf list --export-dir "${tmpdir}/tp_export" tracepoint
  [ -d "${tmpdir}/tp_export" ]
  [ -z "$(ls -A "${tmpdir}/tp_export")" ]
  echo "perf list --export-dir round-trip test [Success]"
}

test_user_overlay() {
  echo "pmu-events.dir user overlay test"
  ov_ev="${tmpdir}/overlay/tool/events"
  ov_met="${tmpdir}/overlay/default_core/metrics"
  ov_mg="${tmpdir}/overlay/metricgroups"
  mkdir -p "${ov_ev}" "${ov_met}" "${ov_mg}"

  printf 'config=0x1\n' > "${ov_ev}/overlay_duration"
  printf 'Overlay custom duration event\n' > "${ov_ev}/overlay_duration.desc"
  printf 'Overridden duration_time description\n' > "${ov_ev}/duration_time.desc"

  printf 'duration_time * 2\n' > "${ov_met}/overlay_double_duration"
  printf '1ns\n' > "${ov_met}/overlay_double_duration.scale-unit"
  printf 'Custom doubled duration metric\n' > "${ov_met}/overlay_double_duration.desc"
  printf 'OverlayTestGroup\n' > "${ov_met}/overlay_double_duration.group"

  printf 'Custom overlay metric group\n' > "${ov_mg}/OverlayTestGroup.desc"

  cat > "${tmpdir}/overlay_config" <<EOF
[pmu-events]
	dir = ${tmpdir}/overlay
EOF

  PERF_CONFIG="${tmpdir}/overlay_config" perf list > "${tmpdir}/list_all.txt"
  grep -q "overlay_duration" "${tmpdir}/list_all.txt"
  grep -q "Overlay custom duration event" "${tmpdir}/list_all.txt"
  grep -q "Overridden duration_time description" "${tmpdir}/list_all.txt"

  PERF_CONFIG="${tmpdir}/overlay_config" perf list metric > "${tmpdir}/list_metric.txt"
  grep -q "overlay_double_duration" "${tmpdir}/list_metric.txt"
  grep -q "Custom doubled duration metric" "${tmpdir}/list_metric.txt"

  PERF_CONFIG="${tmpdir}/overlay_config" perf list metricgroup > "${tmpdir}/list_mg.txt"
  grep -q "OverlayTestGroup" "${tmpdir}/list_mg.txt"
  grep -q "Custom overlay metric group" "${tmpdir}/list_mg.txt"

  PERF_CONFIG="${tmpdir}/overlay_config" perf stat -e overlay_duration true >/dev/null 2>&1
  PERF_CONFIG="${tmpdir}/overlay_config" perf stat -M overlay_double_duration true >/dev/null 2>&1

  rm -f "${ov_ev}/duration_time.desc" \
        "${ov_ev}/overlay_duration" "${ov_ev}/overlay_duration.desc" \
        "${ov_met}/overlay_double_duration" "${ov_met}/overlay_double_duration.scale-unit" \
        "${ov_met}/overlay_double_duration.desc" "${ov_met}/overlay_double_duration.group" \
        "${ov_mg}/OverlayTestGroup.desc"

  PERF_CONFIG="${tmpdir}/overlay_config" perf list > "${tmpdir}/list_after_rm.txt"
  if grep -q "overlay_duration" "${tmpdir}/list_after_rm.txt"; then
    echo "Deleting overlay_duration failed to remove custom event"
    exit 1
  fi
  if grep -q "Overridden duration_time description" "${tmpdir}/list_after_rm.txt"; then
    echo "Deleting duration_time.desc failed to restore default description"
    exit 1
  fi
  grep -q "duration_time" "${tmpdir}/list_after_rm.txt"
  echo "pmu-events.dir user overlay test [Success]"
}

test_jevents_output_dir() {
  jevents="${shelldir}/../../pmu-events/jevents.py"
  archdir="${shelldir}/../../pmu-events/arch"
  if [ ! -f "${jevents}" ] || [ ! -d "${archdir}" ]; then
    echo "jevents.py --output-dir test [Skipped: source tree not present]"
    return 0
  fi

  py="${PYTHON:-}"
  if [ -z "${py}" ]; then
    python3 --version >/dev/null 2>&1 && py=python3
  fi
  if [ -z "${py}" ]; then
    python --version >/dev/null 2>&1 && py=python
  fi
  if [ -z "${py}" ]; then
    echo "jevents.py --output-dir test [Skipped: python not found]"
    return 0
  fi

  echo "jevents.py --output-dir CPUID symlink test"
  "${py}" "${jevents}" --output-dir "${tmpdir}/jevents-test" test all "${archdir}"
  [ -L "${tmpdir}/jevents-test/cpus/testcpu" ]
  [ -L "${tmpdir}/jevents-test/sys/v8" ]
  [ -z "$(find "${tmpdir}/jevents-test" -name 'mapfile.csv')" ]

  cat > "${tmpdir}/jevents_config" <<EOF
[pmu-events]
	dir = ${tmpdir}/jevents-test
EOF

  PERF_CPUID=testcpu PERF_CONFIG="${tmpdir}/jevents_config" \
    perf list > "${tmpdir}/jevents_list.txt" 2>/dev/null
  grep -q "bp_l1_btb_correct" "${tmpdir}/jevents_list.txt"
  grep -q "dcache_miss_cpi" "${tmpdir}/jevents_list.txt"

  "${py}" "${jevents}" --output-dir "${tmpdir}/jevents-common" common all "${archdir}"
  [ -f "${tmpdir}/jevents-common/default_core/events/cycles.legacy-terms" ]
  [ ! -e "${tmpdir}/jevents-common/default_core/events/cycles" ]

  synth_soc="${tmpdir}/synth_arch/arm64/vendor/soc"
  mkdir -p "${synth_soc}/sys"
  cat > "${tmpdir}/synth_arch/arm64/mapfile.csv" <<'EOF'
Family-model,Version,Filename,EventType
0x00000000480fd010,v1,vendor/soc,core
EOF
  cat > "${synth_soc}/branch.json" <<'EOF'
[
  {
    "EventName": "before_sys_ev",
    "EventCode": "0x11",
    "BriefDescription": "Event sorting before sys/"
  }
]
EOF
  cat > "${synth_soc}/sys/uncore.json" <<'EOF'
[
  {
    "Unit": "hisi_sccl,ddrc",
    "EventName": "sys_uncore_ev",
    "EventCode": "0x22",
    "Compat": "0x00000030",
    "BriefDescription": "System PMU event inside sys/"
  }
]
EOF
  cat > "${synth_soc}/virtual-memory.json" <<'EOF'
[
  {
    "EventName": "after_sys_ev",
    "EventCode": "0x33",
    "BriefDescription": "Event sorting after sys/"
  }
]
EOF

  "${py}" "${jevents}" --output-dir "${tmpdir}/jevents-synth" arm64 all "${tmpdir}/synth_arch"
  [ -f "${tmpdir}/jevents-synth/models/arm64/vendor/soc/default_core/events/before_sys_ev" ]
  [ -f "${tmpdir}/jevents-synth/models/arm64/vendor/soc/default_core/events/after_sys_ev" ]
  [ ! -e "${tmpdir}/jevents-synth/models/arm64/vendor/soc/sys/default_core/events/after_sys_ev" ]
  [ -f "${tmpdir}/jevents-synth/models/arm64/vendor/soc/sys/hisi_sccl,ddrc/events/sys_uncore_ev" ]
  [ -L "${tmpdir}/jevents-synth/cpus/0x00000000480fd010" ]
  [ -L "${tmpdir}/jevents-synth/sys/0x00000030" ]
  echo "jevents.py --output-dir CPUID symlink test [Success]"
}

test_export_cpuid() {
  echo "perf list --export-cpuid test"
  if perf list --export-cpuid testcpu >/dev/null 2>&1; then
    echo "--export-cpuid without --export-dir unexpectedly succeeded"
    exit 1
  fi
  if perf list --export-dir "${tmpdir}/bad_cpuid" \
       --export-cpuid no_such_cpuid_xyz >/dev/null 2>&1; then
    echo "--export-cpuid with unknown CPUID unexpectedly succeeded"
    exit 1
  fi

  perf list --export-dir "${tmpdir}/cpuid_test" --export-cpuid testarch
  [ -L "${tmpdir}/cpuid_test/cpus/testcpu" ]
  [ -L "${tmpdir}/cpuid_test/sys/v8" ]
  [ -f "${tmpdir}/cpuid_test/models/testarch/test_soc/cpu/default_core/events/bp_l1_btb_correct" ]
  [ -f "${tmpdir}/cpuid_test/models/testarch/test_soc/cpu/default_core/metrics/dcache_miss_cpi" ]

  printf 'Migrated testcpu metric description\n' \
    > "${tmpdir}/cpuid_test/models/testarch/test_soc/cpu/default_core/metrics/dcache_miss_cpi.desc"
  cat > "${tmpdir}/cpuid_test_config" <<EOF
[pmu-events]
	dir = ${tmpdir}/cpuid_test
EOF
  PERF_CPUID=testcpu PERF_CONFIG="${tmpdir}/cpuid_test_config" \
    perf list metric > "${tmpdir}/cpuid_test_metric.txt" 2>/dev/null
  grep -q "Migrated testcpu metric description" "${tmpdir}/cpuid_test_metric.txt"

  perf list --export-dir "${tmpdir}/cpuid_common" --export-cpuid common
  [ -f "${tmpdir}/cpuid_common/default_core/events/cycles.legacy-terms" ]

  if perf list --export-dir "${tmpdir}/cpuid_n2" \
       --export-cpuid 0x00000000411fd493 metric metricgroup >/dev/null 2>&1; then
    [ -L "${tmpdir}/cpuid_n2/cpus/0x00000000410fd490" ]
    [ -d "${tmpdir}/cpuid_n2/models/arm64/arm/neoverse-n2-v2/default_core/metrics" ]
    [ ! -d "${tmpdir}/cpuid_n2/models/arm64/arm/neoverse-n2-v2/default_core/events" ]
  fi
  if perf list --export-dir "${tmpdir}/cpuid_skl" \
       --export-cpuid x86/skylake metric >/dev/null 2>&1; then
    [ -L "${tmpdir}/cpuid_skl/cpus/GenuineIntel-6-4E" ]
    [ -L "${tmpdir}/cpuid_skl/cpus/GenuineIntel-6-5E" ]
  fi
  echo "perf list --export-cpuid test [Success]"
}

test_export_roundtrip
test_user_overlay
test_jevents_output_dir
test_export_cpuid
cleanup
exit 0
