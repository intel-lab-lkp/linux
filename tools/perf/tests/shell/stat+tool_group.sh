#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# perf stat tool events in an event group (no_mlock)

set -e
export LC_ALL=C

out=
stderr=
err=0
skipped=0

cleanup() {
  rm -f "${out}" "${stderr}"

  trap - EXIT TERM INT
}

trap_cleanup() {
  echo "Unexpected signal in ${FUNCNAME[1]}"
  cleanup
  exit 1
}
trap trap_cleanup EXIT TERM INT

out=$(mktemp /tmp/__perf_test.stat_tool_group.XXXXXX)
stderr=$(mktemp /tmp/__perf_test.stat_tool_group.XXXXXX)

# A tool event has no event in the kernel: perf reads it from a file such
# as /proc/stat, or computes it in perf itself, so it cannot be counted in
# a group that is opened with perf_event_open().  Such a group used to
# print the tool event and leave the rest of the group uncounted, so perf
# stat has to say what is wrong instead.
#
# A group led by a software PMU event is split by the parser: software,
# tracepoint and breakpoint events are software PMUs, so a tool member
# keeps its own PMU name and the two members end up in different groups.
# A group led by a hardware or uncore event is not split -- the member
# takes the PMU name of the leader -- so the cases below put the tool
# event before and after such a leader, and the check refuses both.

# A counted event has a number in the first column; an event perf stat
# could not open prints "<not supported>" instead.  Requiring the number
# keeps a "<not counted>" line from being read as a counted cycles.  On a
# hybrid machine perf prefixes the PMU name, as in cpu_core/cycles/u, so
# the name may be preceded by a PMU prefix.
counted() {
  local name="$1" pattern

  pattern="^[[:space:]]*[0-9][0-9,.]*[[:space:]]+([^/ ]+/)?(${name})"
  pattern="${pattern}([/:][^ ]*)?([[:space:]]+\\([^)]*%\\))?[[:space:]]*$"
  grep -qE "${pattern}" "${out}"
}

# Whether this kernel lets the user open a hardware event decides whether
# the accepted cases can show a measured value at all.  An event that is
# not supported prints a "<not supported>" line even when perf stat exits 0.
kernel_events=1
if ! perf stat -e cycles -o "${out}" -- true 2> /dev/null ||
   grep -q "<not supported>" "${out}" ||
   ! counted cycles; then
  kernel_events=0
fi

# CPU-wide events need root or perf_event_paranoid <= 0, so -a can fail even
# when a per-thread event works.
syswide=1
if ! perf stat -a -e cycles -o /dev/null -- true 2> /dev/null; then
  syswide=0
fi

refused() {
  local group="$1" tool="$2" rc=0
  shift 2

  echo "Testing that perf stat refuses ${group}$(if [ "$#" -gt 0 ]; then echo " $*"; fi)"
  perf stat "$@" -e "${group}" -o "${out}" -- true 2> "${stderr}" || rc=$?

  if [ "${rc}" = 0 ]; then
    echo "perf stat accepted ${group}  [Failed]"
    err=1
    return
  fi
  if [ "${rc}" != 22 ]; then
    echo "perf stat failed with ${rc}, expected 22  [Failed]"
    cat "${stderr}"
    err=1
  fi
  if ! grep -qE "^A tool event cannot be grouped with kernel events: (${tool})([/:][^ ]*)?$" \
      "${stderr}"; then
    echo "perf stat failed without naming ${tool} as a tool event  [Failed]"
    cat "${stderr}"
    err=1
  fi
  if ! grep -q "Put it outside the braces" "${stderr}"; then
    echo "perf stat failed without saying how to write it  [Failed]"
    cat "${stderr}"
    err=1
  fi
}

# The message may name either tool event of a group that holds two of them,
# so accept either name; the refusal itself still has to be there.
refused_either() {
  local group="$1" tool1="$2" tool2="$3" rc=0 pattern

  pattern="^A tool event cannot be grouped with kernel events: "
  pattern="${pattern}(${tool1}|${tool2})([/:][^ ]*)?\$"

  echo "Testing that perf stat refuses ${group}"
  perf stat -e "${group}" -o "${out}" -- true 2> "${stderr}" || rc=$?

  if [ "${rc}" != 22 ]; then
    echo "perf stat did not refuse ${group} with 22 (${rc})  [Failed]"
    cat "${stderr}"
    err=1
    return
  fi
  if ! grep -qE "${pattern}" "${stderr}"; then
    echo "perf stat refused ${group} without naming a tool event  [Failed]"
    cat "${stderr}"
    err=1
  fi
}

# A hybrid machine expands an unqualified cycles into one evsel per core PMU
# and counts only the core type the task ran on, so that name shows up both
# counted and as "<not counted>", possibly with a PMU prefix, a metric
# comment, and a running percentage after it.  Every name in the
# "<not counted>" column has to be counted somewhere for the group to have
# been counted at all; a group that counted nothing shows a name in the
# "<not counted>" column only, which is the regression to catch.
hybrid_core_types() {
  awk 'function bare(name) {
         gsub(/\/$/, "", name)
         sub(/^[^\/]*\//, "", name)
         return name
       }
       /<not counted>/ {
         sub(/[[:space:]]*\([^)]*%\)[[:space:]]*$/, "")
         sub(/#.*$/, "")
         if (NF > 1)
           uncounted[bare($NF)] = 1
         next
       }
       {
         sub(/[[:space:]]*\([^)]*%\)[[:space:]]*$/, "")
         sub(/#.*$/, "")
         if ($1 ~ /^[0-9][0-9,.]*$/ && NF > 1)
           counted[bare($NF)] = 1
       }
       END {
         for (name in uncounted)
           if (!(name in counted))
             exit 1
         exit 0
       }' "${out}"
}

# The events named after the group have to show up in the output.
# A retire-latency event takes no group fd, so it is not the event the check
# refuses, and a group that holds only tool events and one of them has no
# event perf opens with perf_event_open().  Counting it needs a PMU that
# reports retire latency, so only the refusal is checked here.
not_refused() {
  local group="$1" rc=0

  echo "Testing that perf stat accepts ${group}"
  perf stat -e "${group}" -o "${out}" -- true 2> "${stderr}" || rc=$?

  if [ "${rc}" = 22 ]; then
    echo "perf stat refused ${group}  [Failed]"
    cat "${stderr}"
    err=1
  elif grep -q "cannot be grouped with kernel events" "${stderr}"; then
    echo "perf stat refused ${group} and exited ${rc}  [Failed]"
    cat "${stderr}"
    err=1
  fi
}

# A group led by an event perf does not open leaves the members without a
# descriptor to open with, so it is refused and the leader is the event named.
refused_unopened() {
  local group="$1" name="$2" rc=0 pattern

  pattern="^An event perf does not open cannot be grouped with kernel events: "
  pattern="${pattern}(${name})([/:][^ ]*)?\$"

  echo "Testing that perf stat refuses ${group}"
  perf stat -e "${group}" -o "${out}" -- true 2> "${stderr}" || rc=$?

  if [ "${rc}" != 22 ]; then
    echo "perf stat did not refuse ${group} with 22 (${rc})  [Failed]"
    cat "${stderr}"
    err=1
    return
  fi
  if ! grep -qE "${pattern}" "${stderr}"; then
    echo "perf stat refused ${group} without naming ${name}  [Failed]"
    cat "${stderr}"
    err=1
  fi
  if ! grep -q "Put it outside the braces" "${stderr}"; then
    echo "perf stat refused ${group} without saying how to write it  [Failed]"
    cat "${stderr}"
    err=1
  fi
}

accepted() {
  local group="$1" name rc=0

  shift
  echo "Testing that perf stat accepts ${group}"
  perf stat -e "${group}" -o "${out}" -- true 2> "${stderr}" || rc=$?

  if [ "${rc}" != 0 ]; then
    cat "${stderr}"
    echo "perf stat failed for ${group} (${rc})  [Failed]"
    err=1
    return
  fi
  if grep -q "cannot be grouped with kernel events" "${stderr}"; then
    cat "${stderr}"
    echo "perf stat refused ${group}  [Failed]"
    err=1
    return
  fi
  for name in "$@"; do
    case "${name}" in
      cycles|cycles:*|instructions|instructions:*)
        # When no hardware cycles event can be counted, cycles falls back to
        # task-clock and the evsel is renamed, so it need not appear.
        [ "${kernel_events}" = 0 ] && continue ;;
      *)
        # perf reads a tool event itself, so the kernel's permissions do not
        # decide whether it is counted: "<not supported>" here is a bug.
        if ! counted "${name}"; then
          echo "perf stat did not count ${name}  [Failed]"
          cat "${out}"
          err=1
        fi
        continue ;;
    esac
    if ! grep -q -- "${name}" "${out}"; then
      echo "perf stat did not print ${name}  [Failed]"
      cat "${out}"
      err=1
    fi
  done
  if grep -q "<not supported>" "${out}"; then
    if [ "${kernel_events}" = 1 ]; then
      echo "perf stat could not open an event in ${group}  [Failed]"
      cat "${out}"
      err=1
    else
      paranoid=$(cat /proc/sys/kernel/perf_event_paranoid 2>/dev/null || echo unknown)
      echo "perf stat could not open an event in ${group} (paranoid=${paranoid})  [Skipped]"
      skipped=$((skipped + 1))
    fi
  elif grep -q "<not counted>" "${out}"; then
    if [ "${kernel_events}" = 1 ] && hybrid_core_types; then
      echo "perf stat counted only one core type of ${group}  [Skipped]"
      skipped=$((skipped + 1))
    else
      echo "perf stat did not count an event in ${group}  [Failed]"
      cat "${out}"
      err=1
    fi
  fi
}

# The tool event first among the refused cases, then it as a member of a
# group led by a hardware event: the check does not depend on the order
# within a group the parser keeps together.
refused '{user_time,cycles}' user_time
refused '{user_time,instructions}' user_time
refused '{duration_time,instructions}' duration_time
refused '{duration_time,cycles,user_time}' duration_time
refused '{user_time,cycles,instructions}' user_time
# A retire-latency event is a member of a group like any other, so a group
# that holds one and tool events is accepted; a group it leads is refused,
# as the members would have no descriptor to open with.  Whether the open
# reads such a group cannot be checked without a PMU that reports retire
# latency, so the acceptance is a refusal check only.
not_refused '{user_time,system_time,cycles:R}'
refused_unopened '{cycles:R,cycles}' cycles:R

# A group led by a kernel event keeps the tool member: it takes the PMU
# name of the leader, so the parser does not split the group and the check
# has to refuse it.
refused '{cycles,user_time}' user_time
refused '{cycles,duration_time}' duration_time
refused '{cycles,instructions,duration_time}' duration_time

# Every group is checked, not only the first one: a group that mixes them
# behind a group that does not has to be refused as well.
refused '{user_time,system_time},{user_time,cycles}' user_time

# A weak group led by a kernel event has no member that fails to open, so
# nothing splits it and it is refused like a strong one.
refused '{cycles,user_time}:W' user_time

# A group led by a software PMU event is split by the parser before the
# check gets to it, in either order: a software leader does not hand its
# PMU name to a tool member, so the two are no longer one group.
accepted '{task-clock,user_time}' user_time
accepted '{user_time,task-clock}' user_time

# -p keeps the any-CPU map of the plain case, but without enable_on_exec perf
# stat enables and disables the group itself, so the refusal has to come
# before the open.
refused '{user_time,cycles}' user_time -p $$

# -C keeps the CPU map the user asked for.  With one CPU both the tool event
# and the kernel event sit on it, so evlist__check_cpu_maps() has nothing to
# split and the group reaches the check.  An unqualified cycles expands into
# one evsel per core PMU on a hybrid machine, and what a PMU does not cover
# is dropped from the group before the check, so name the core PMU that
# covers the CPU and take the CPU from that PMU's own CPUs.
core_pmu=
core_cpu=
pmu_cpus_files=0
for f in /sys/bus/event_source/devices/*/cpus; do
  [ -r "${f}" ] || continue
  pmu_cpus_files=$((pmu_cpus_files + 1))
  cpu=$(awk -v pmu="$(cat "${f}")" \
           -v online="$(cat /sys/devices/system/cpu/online 2>/dev/null)" '
         function add(set, spec,   parts, n, i, range, lo, hi, c) {
           n = split(spec, parts, ",")
           for (i = 1; i <= n; i++) {
             if (split(parts[i], range, "-") == 2) {
               lo = range[1] + 0
               hi = range[2] + 0
               for (c = lo; c <= hi; c++)
                 set[c] = 1
             } else if (parts[i] ~ /^[0-9]+$/) {
               set[parts[i] + 0] = 1
             }
           }
         }
         BEGIN {
           add(pmumask, pmu)
           add(onlmask, online)
           for (c in pmumask)
             if ((c in onlmask) && (!found || c + 0 < low)) {
               low = c + 0
               found = 1
             }
           if (found)
             print low
         }')
  [ -n "${cpu}" ] || continue
  core_pmu=$(basename "$(dirname "${f}")")
  core_cpu=${cpu}
  break
done

if [ -n "${core_cpu}" ]; then
  refused "{duration_time,${core_pmu}/cycles/}" duration_time -C "${core_cpu}"
elif [ "${pmu_cpus_files}" = 0 ]; then
  # A single core PMU has no cpus file and covers every online CPU, so an
  # unqualified event keeps the user's CPU map and reaches the check.
  cpu=$(awk -F'[-,]' '{print $1; exit}' /sys/devices/system/cpu/online 2>/dev/null)
  if [ -n "${cpu}" ]; then
    refused '{duration_time,cycles}' duration_time -C "${cpu}"
  else
    echo "No online CPU found, cannot test -C  [Skipped]"
    skipped=$((skipped + 1))
  fi
else
  echo "No core PMU covers an online CPU, cannot test -C  [Skipped]"
  skipped=$((skipped + 1))
fi

# evlist__check_cpu_maps() may take duration_time out of this group (it is
# read on one CPU only), which leaves cycles and user_time apart in the
# evlist; the tool event has to be found anyway.  On a machine with one
# CPU there is nothing to split, so either tool event can be the first.
# Whether the group is refused or split depends on the machine, and the
# test accepts both, but it must not reach the tool event through a
# member with no descriptor either way.
rc=0
perf stat -a -e '{cycles,duration_time,user_time}' -o "${out}" -- true \
  2> "${stderr}" || rc=$?
if [ "${rc}" -ge 128 ]; then
  echo "perf stat crashed on -a  [Failed]"
  err=1
elif [ "${rc}" -eq 0 ]; then
  if [ "${syswide}" = 1 ] && [ "${kernel_events}" = 1 ]; then
    # -a opens every evsel on the CPUs of its own PMU, so a hybrid machine
    # does not leave a copy uncounted here the way a per-task run does.
    if grep -q "<not supported>" "${out}"; then
      echo "perf stat could not open an event on -a  [Failed]"
      cat "${out}"
      err=1
    elif grep -q "<not counted>" "${out}"; then
      echo "perf stat left an event uncounted on -a  [Failed]"
      cat "${out}"
      err=1
    elif ! counted user_time; then
      echo "perf stat dropped user_time from -a  [Failed]"
      cat "${out}"
      err=1
    fi
  else
    echo "perf stat counted -a without full access  [Skipped]"
    skipped=$((skipped + 1))
  fi
elif [ "${rc}" -eq 22 ]; then
  if ! grep -qE "A tool event cannot be grouped with kernel events: (user_time|duration_time)" \
      "${stderr}" ||
     ! grep -q "Put it outside the braces" "${stderr}"; then
    echo "perf stat refused -a without the full message  [Failed]"
    cat "${stderr}"
    err=1
  fi
elif [ "${rc}" -ne 0 ]; then
  echo "perf stat left -a with ${rc}  [Failed]"
  cat "${stderr}"
  err=1
fi

# A weak group led by a tool event.  The check leaves it to the weak group
# handling, so the refusal here would be a regression: get_group_fd()
# returning -2 for the tool leader is what fails with EINVAL and splits
# the group, and nothing before the open may refuse it.  What the run must
# not do either is crash on a member whose descriptor was freed.
if [ "${syswide}" = 0 ]; then
  echo "perf stat cannot use -a here, weak tool group case  [Skipped]"
  skipped=$((skipped + 1))
else
  rc=0
  perf stat -a -e '{user_time,cycles:k}:W' -o "${out}" -- true \
    2> "${stderr}" || rc=$?
  if [ "${rc}" -ge 128 ]; then
    echo "perf stat crashed on a weak tool group under -a  [Failed]"
    cat "${stderr}"
    err=1
  elif [ "${rc}" -eq 22 ]; then
    echo "perf stat refused a weak group led by a tool event  [Failed]"
    cat "${stderr}"
    err=1
  elif [ "${kernel_events}" = 1 ] && [ "${rc}" != 0 ]; then
    echo "perf stat left a weak tool group under -a with ${rc}  [Failed]"
    cat "${stderr}"
    err=1
  fi
fi

# A retire-latency event is read by the TPEBS reader rather than opened with
# perf_event_open(), so it keeps no descriptor even while it is a member of
# the group.  A weak group led by a tool event is not split when such a
# member fails to open, so the member stays in the group, and enabling or
# disabling the group used to walk to it and dereference the NULL
# descriptor.  -a and -p walk the group around the workload; a workload
# that starts with enable_on_exec does not, so this case needs -a, and is
# skipped where -a cannot be used.  A crash is the failure: the event needs
# a PMU that reports retire latency, and the run is free to count nothing.
if [ "${syswide}" = 0 ]; then
  echo "perf stat cannot use -a here, retire-latency case  [Skipped]"
  skipped=$((skipped + 1))
else
  rc=0
  perf stat -a -e '{user_time,cycles:R}:W' -o "${out}" -- true \
    2> "${stderr}" || rc=$?
  if [ "${rc}" -ge 128 ]; then
    echo "perf stat crashed on a retire-latency member in a tool group  [Failed]"
    cat "${stderr}"
    err=1
  elif [ "${rc}" -eq 22 ]; then
    echo "perf stat refused a retire-latency tool group  [Failed]"
    cat "${stderr}"
    err=1
  elif [ "${rc}" -ne 0 ]; then
    echo "perf stat left a retire-latency tool group with ${rc}  [Failed]"
    cat "${stderr}"
    err=1
  elif ! counted user_time; then
    echo "perf stat dropped user_time from a retire-latency tool group  [Failed]"
    cat "${out}"
    err=1
  fi
fi

accepted '{user_time,system_time}' user_time system_time
accepted '{duration_time,user_time}' duration_time user_time
accepted '{user_time}' user_time
accepted '{system_time,cycles}:W' system_time cycles
accepted '{duration_time,cycles}:W' duration_time cycles
accepted '{cycles,instructions},duration_time' duration_time cycles instructions

echo "Testing that a tool event on its own is accepted"
if ! perf stat -e user_time -o "${out}" -- true; then
  echo "perf stat rejected a tool event on its own  [Failed]"
  err=1
elif ! counted user_time; then
  echo "perf stat did not print user_time  [Failed]"
  cat "${out}"
  err=1
fi

echo "Testing that the default events still work"
rc=0
perf stat -o "${out}" -- true 2> "${stderr}" || rc=$?
if [ "${rc}" != 0 ]; then
  echo "perf stat failed on default events (${rc})  [Failed]"
  cat "${stderr}"
  err=1
fi

cleanup

if [ "${err}" = 0 ] && [ "${skipped}" -gt 0 ]; then
  echo "perf stat tool event group test [Success] (${skipped} skipped)"
elif [ "${err}" = 0 ]; then
  echo "perf stat tool event group test [Success]"
else
  echo "perf stat tool event group test [Failed]"
fi

exit "${err}"
