#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# perf stat tool events in an event group (no_mlock)

set -e

out=$(mktemp /tmp/__perf_test.stat_tool_group.XXXXXX)
stderr=$(mktemp /tmp/__perf_test.stat_tool_group.XXXXXX)
err=0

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

# A tool event reads /proc/stat, or keeps its value in perf itself, so it
# cannot be a member of a group that is opened with perf_event_open().  Such
# a group used to print the tool event and leave the rest of the group
# uncounted, so perf stat has to say what is wrong instead.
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
  if ! grep -qE "A tool event cannot be grouped with kernel events: (${tool})" \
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
    if ! grep -q -- "${name}" "${out}"; then
      echo "perf stat did not print ${name}  [Failed]"
      cat "${out}"
      err=1
    fi
  done
}

# The tool event as the leader and as a member, a common group that puts
# the tool event last, a weak group led by a kernel event (it opens and
# then fails its group read), and a weak group led by a tool event that
# has no descriptor to fail with.
refused '{user_time,cycles}' user_time
refused '{cycles,user_time}' user_time
refused '{duration_time,instructions}' duration_time
refused '{cycles,instructions,duration_time}' duration_time
refused '{cycles,user_time}:W' user_time
refused '{duration_time,cycles}:W' duration_time

# The tool event in the middle of a group, and the first of two tool
# events, which is the one the message names.
refused '{cycles,user_time,instructions}' user_time
refused '{user_time,system_time,cycles}' user_time

# evlist__check_cpu_maps() takes duration_time out of this group (it is
# read on one CPU only), which leaves cycles and user_time apart in the
# evlist; the tool event has to be found anyway.  On a machine with one
# CPU there is nothing to split, so either tool event can be the first.
refused '{cycles,duration_time,user_time}' 'user_time|duration_time' -a

# A group of tool events only is read by perf itself, a single event in
# braces is not a group, a tool event outside the braces is not a member,
# and a weak group led by user_time or system_time is split by the weak
# group handling.
accepted '{user_time,system_time}' user_time system_time
accepted '{duration_time,user_time}' duration_time user_time
accepted '{user_time}' user_time
accepted '{cycles,instructions},duration_time' duration_time
accepted '{user_time,cycles}:W' user_time cycles
accepted '{system_time,cycles}:W' system_time cycles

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

if [ "${err}" = 0 ]; then
  echo "perf stat tool event group test [Success]"
else
  echo "perf stat tool event group test [Failed]"
fi

exit "${err}"
