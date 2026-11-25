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

# Whether this kernel lets the user open a hardware event decides whether
# the accepted cases can show a measured value at all.  An event that is
# not supported prints a "<not supported>" line even when perf stat exits 0.
kernel_events=1
if ! perf stat -e cycles -o "${out}" -- true 2> /dev/null ||
   grep -q "<not supported>" "${out}" ||
   ! grep -q "cycles" "${out}"; then
  kernel_events=0
fi

# CPU-wide events need root or perf_event_paranoid <= 0, so -a can fail even
# when a per-thread event works.
syswide=1
if ! perf stat -a -e cycles -o /dev/null -- true 2> /dev/null; then
  syswide=0
fi

# An hwmon event is read by perf from a sysfs file rather than opened with
# perf_event_open(), so it is in the same position as a tool event in a
# group.  Not every system has an hwmon PMU, and the name differs per chip.
hwmon=
for dir in /sys/bus/event_source/devices/hwmon_*; do
  if [ -e "${dir}" ]; then
    hwmon=$(basename "${dir}")
    break
  fi
done

refused() {
  local group="$1" tool="$2" rc=0
  shift 2

  echo "Testing that perf stat refuses ${group} $*"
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
  if ! grep -qE "cannot be grouped with kernel events: (${tool})" \
      "${stderr}"; then
    echo "perf stat failed without naming ${tool}  [Failed]"
    cat "${stderr}"
    err=1
  fi
  if ! grep -q "Put it outside the braces" "${stderr}"; then
    echo "perf stat failed without saying how to write it  [Failed]"
    cat "${stderr}"
    err=1
  fi
}

# The events named after the group have to show up in the output.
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
    # When no hardware cycles event can be counted, cycles falls back to
    # task-clock and the evsel is renamed, so it need not appear.
    case "${name}" in
      cycles|cycles:*|instructions|instructions:*)
        [ "${kernel_events}" = 0 ] && continue ;;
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
    # A hybrid machine counts only the core type the task ran on, so an
    # unqualified cycles or instructions has one uncounted copy next to a
    # counted one.  That is the machine, not the group.  A group that
    # counted nothing at all is the regression this test is for, so count
    # only the numbered lines that are not the footer or a tool event.
    if [ "${kernel_events}" = 1 ] &&
       awk '$1 ~ /^[0-9][0-9,.]*$/ && $2 != "seconds" &&
	    $2 !~ /^(user_time|system_time|duration_time)/ { found = 1 }
	    END { exit !found }' "${out}"; then
      echo "perf stat counted only one core type of ${group}  [Skipped]"
      skipped=$((skipped + 1))
    else
      echo "perf stat did not count an event in ${group}  [Failed]"
      cat "${out}"
      err=1
    fi
  fi
}

# The tool event as the leader and as a member, a common group that puts
# the tool event last, and a weak group led by a kernel event, which is
# refused the same way.
refused '{user_time,cycles}' user_time
refused '{cycles,user_time}' user_time
refused '{duration_time,instructions}' duration_time
refused '{cycles,instructions,duration_time}' duration_time
refused '{cycles,user_time}:W' user_time

# The tool event in the middle of a group, and the first of two tool
# events, which is the one the message names.
refused '{cycles,user_time,instructions}' user_time
refused '{user_time,system_time,cycles}' user_time

# The leader is the event perf stat does not open: a retire-latency leader
# keeps no fd array at all, and a strong group is refused before the open.
# On x86 the parser sorts the retire-latency event after the leader, so the
# case there checks that it counts as a kernel event either way.
refused '{cycles:R,user_time}' user_time
refused '{user_time,cycles:R}' user_time

# -p keeps the any-CPU map of the plain case, but without enable_on_exec perf
# stat enables and disables the group itself, so the refusal has to come
# before the open.
refused '{user_time,cycles}' user_time -p $$

# evlist__check_cpu_maps() takes duration_time out of this group (it is
# read on one CPU only), which leaves cycles and user_time apart in the
# evlist; the tool event has to be found anyway.  On a machine with one
# CPU there is nothing to split, so either tool event can be the first.
# When a core PMU covers only part of the CPUs (hybrid x86, big.LITTLE
# arm64), -a gives the leader a subset of the CPUs and takes the tool
# event out of the group as well, which leaves no group to refuse.  The
# command is then counted instead of refused, and either way it must not
# reach the tool event through a member with no descriptor.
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
    elif ! grep -q -- "user_time" "${out}"; then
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

# A group of tool events only is read by perf itself, a single event in
# braces is not a group, a tool event outside the braces is not a member,
# and a weak group led by a tool event is split by the weak group
# handling.  The member of such a group must never be enabled through a
# descriptor that was freed; that used to crash under -a when the open of
# the member failed outside the split conditions.
rc=0
perf stat -a -e '{user_time,cycles:k}:W' -o "${out}" -- true \
  2> "${stderr}" || rc=$?
if [ "${rc}" -ge 128 ]; then
  echo "perf stat crashed on a weak tool group under -a  [Failed]"
  err=1
elif [ "${rc}" -ne 0 ]; then
  echo "perf stat left a weak tool group under -a with ${rc}  [Failed]"
  cat "${stderr}"
  err=1
elif ! grep -q -- "user_time" "${out}"; then
  echo "perf stat dropped user_time from a weak tool group under -a  [Failed]"
  cat "${out}"
  err=1
fi

# A retire-latency event is read by the TPEBS reader rather than opened with
# perf_event_open(), so it keeps no descriptor even while it is a member of
# the group.  A weak group led by a tool event is not split when such a
# member fails to open, so the member stays in the group, and enabling or
# disabling the group used to walk to it and dereference the NULL
# descriptor.  -a and -p walk the group around the workload; a workload
# that starts with enable_on_exec does not, so this case needs -a.  Only a
# crash counts as a failure: the event needs a PMU that reports retire
# latency, and the run is otherwise free to succeed or to be refused.
rc=0
perf stat -a -e '{user_time,cycles:R}:W' -o "${out}" -- true \
  2> "${stderr}" || rc=$?
if [ "${rc}" -ge 128 ]; then
  echo "perf stat crashed on a retire-latency member in a tool group  [Failed]"
  cat "${stderr}"
  err=1
elif [ "${rc}" -eq 0 ]; then
  if ! grep -q -- "user_time" "${out}"; then
    echo "perf stat dropped user_time from a retire-latency tool group  [Failed]"
    cat "${out}"
    err=1
  elif ! awk '$1 ~ /^[0-9][0-9,.]*$/ && $1 + 0 > 0 && $2 ~ /^cycles:R$/ { found = 1 }
	      END { exit !found }' "${out}"; then
    echo "perf stat read no retire latency here  [Skipped]"
    skipped=$((skipped + 1))
  fi
fi

# An hwmon event reads a sysfs file, so the group is refused the same way.
# The message differs from the tool one, and the PMU has to be there to
# exercise it.
if [ -n "${hwmon}" ]; then
  refused "{cycles,${hwmon}}" "${hwmon}"
else
  echo "Testing that perf stat refuses a group of an hwmon event and cycles  [Skipped]"
  skipped=$((skipped + 1))
fi

accepted '{user_time,system_time}' user_time system_time
accepted '{duration_time,user_time}' duration_time user_time
accepted '{user_time}' user_time
accepted '{cycles,instructions},duration_time' duration_time cycles instructions
accepted '{user_time,cycles}:W' user_time cycles
accepted '{system_time,cycles}:W' system_time cycles
accepted '{duration_time,cycles}:W' duration_time cycles

echo "Testing that a tool event on its own is accepted"
if ! perf stat -e user_time -o "${out}" -- true; then
  echo "perf stat rejected a tool event on its own  [Failed]"
  err=1
elif ! grep -q "user_time" "${out}"; then
  echo "perf stat did not print user_time  [Failed]"
  cat "${out}"
  err=1
fi

echo "Testing that the default events still work"
if ! perf stat -o "${out}" -- true; then
  echo "perf stat without -e failed  [Failed]"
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
