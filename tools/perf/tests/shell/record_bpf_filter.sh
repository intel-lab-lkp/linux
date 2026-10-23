#!/bin/bash
# perf record sample filtering (by BPF) tests
# SPDX-License-Identifier: GPL-2.0

set -e

err=0
perfdata=$(mktemp /tmp/__perf_test.perf.data.XXXXX)

cleanup() {
  rm -f "${perfdata}"
  rm -f "${perfdata}".old
  trap - EXIT TERM INT
}

trap_cleanup() {
  cleanup
  exit 1
}
trap trap_cleanup EXIT TERM INT

test_bpf_filter_priv() {
  echo "Checking BPF-filter privilege"

  if ! perf record -e task-clock --filter 'period > 1' \
	  -o /dev/null --quiet true 2>&1
  then
    if [ "$(id -u)" != 0 ]
    then
      echo "try 'sudo perf record --setup-filter pin' first."
      echo "bpf-filter test [Skipped permission]"
      err=2
      return
    fi
    echo "bpf-filter test [Skipped missing BPF support]"
    err=2
    return
  fi
}

test_bpf_filter_basic() {
  echo "Basic bpf-filter test"

  if ! perf record -e task-clock -c 10000 --filter 'ip < 0xffffffff00000000' \
	  -o "${perfdata}" true 2> /dev/null
  then
    echo "Basic bpf-filter test [Failed record]"
    err=1
    return
  fi
  if perf script -i "${perfdata}" -F ip | grep 'ffffffff[0-9a-f]*'
  then
    if uname -r | grep -q ^6.2
    then
      echo "Basic bpf-filter test [Skipped unsupported kernel]"
      err=2
      return
    fi
    echo "Basic bpf-filter test [Failed invalid output]"
    err=1
    return
  fi
  echo "Basic bpf-filter test [Success]"
}

test_bpf_filter_fail() {
  echo "Failing bpf-filter test"

  # 'cpu' requires PERF_SAMPLE_CPU flag
  if ! perf record -e task-clock --filter 'cpu > 0' \
	  -o /dev/null true 2>&1 | grep -q PERF_SAMPLE_CPU
  then
    echo "Failing bpf-filter test [Failed forbidden CPU]"
    err=1
    return
  fi

  if ! perf record --sample-cpu -e task-clock --filter 'cpu > 0' \
	  -o /dev/null true 2>/dev/null
  then
    echo "Failing bpf-filter test [Failed should succeed]"
    err=1
    return
  fi

  echo "Failing bpf-filter test [Success]"
}

test_bpf_filter_group() {
  echo "Group bpf-filter test"

  if ! perf record -e task-clock --filter 'period > 1000, ip > 0' \
	  -o /dev/null true 2>/dev/null
  then
    echo "Group bpf-filter test [Failed should succeed]"
    err=1
    return
  fi

  if ! perf record -e task-clock --filter 'period > 1000 , cpu > 0 || ip > 0' \
	  -o /dev/null true 2>&1 | grep -q PERF_SAMPLE_CPU
  then
    echo "Group bpf-filter test [Failed forbidden CPU]"
    err=1
    return
  fi

  if ! perf record -e task-clock --filter 'period > 0 || code_pgsz > 4096' \
	  -o /dev/null true 2>&1 | grep -q PERF_SAMPLE_CODE_PAGE_SIZE
  then
    echo "Group bpf-filter test [Failed forbidden CODE_PAGE_SIZE]"
    err=1
    return
  fi

  echo "Group bpf-filter test [Success]"
}

test_bpf_filter_multi() {
  echo "Multiple bpf-filter test"

  if ! perf record -e task-clock --filter 'period > 100000' \
       -e page-faults --filter 'ip < 0xffffffff00000000' \
       -o "${perfdata}" true 2> /dev/null
  then
    echo "Multiple bpf-filter test [Failed record]"
    err=1
    return
  fi

  if ! perf script -i "${perfdata}" -F period,event | grep task-clock | \
	  awk '{ if (int($1) <= 100000) { print $0; exit(1); } }'
  then
    echo "Multiple bpf-filter test [Failed task-clock period]"
    err=1
    return
  fi

  if perf script -i "${perfdata}" -F event,ip | grep page-fault | \
	  grep 'ffffffff[0-9a-f]*'
  then
    echo "Multiple bpf-filter test [Failed page-faults ip]"
    err=1
    return
  fi

  echo "Multiple bpf-filter test [Success]"
}

test_bpf_filter_cgroup() {
  echo "Cgroup bpf-filter test"

  if ! perf record -e task-clock --filter 'cgroup == /' \
       -a --all-cgroups --synth=cgroup -o "${perfdata}" true 2> /dev/null
  then
    echo "Cgroup bpf-filter test [Skipped cgroup not supported]"
    return
  fi

  # 'cgroup' requires PERF_SAMPLE_CGROUP flag
  if ! perf record -e task-clock --filter 'cgroup == /' \
	  -o /dev/null true 2>&1 | grep -q PERF_SAMPLE_CGROUP
  then
    echo "Cgroup bpf-filter test [Failed CGROUP requires --all-cgroups]"
    err=1
    return
  fi

  if ! perf report -i "${perfdata}" -s cgroup -q | grep -q -F '100.00%'
  then
    echo "Cgroup bpf-filter test [Failed root cgroup does not have 100%]"
    err=1
    return
  fi

  echo "Cgroup bpf-filter test [Success]"
}

test_bpf_filter_lock_held() {
  echo "Lock-held bpf-filter test"
  lock_sym="cgroup_mutex"

  if [ -r /proc/kallsyms ] && ! grep -qw "${lock_sym}" /proc/kallsyms
  then
    lock_sym="slab_mutex"
  fi

  if ! perf record -e task-clock --filter "lock_held(${lock_sym})" \
       -o "${perfdata}" true 2> /dev/null
  then
    if [ "$(id -u)" != 0 ]
    then
      echo "Lock-held bpf-filter test [Skipped permission]"
      return
    fi
    if [ -r /proc/kallsyms ] && ! grep -qw "${lock_sym}" /proc/kallsyms
    then
      echo "Lock-held bpf-filter test [Skipped missing ${lock_sym}]"
      return
    fi
    echo "Lock-held bpf-filter test [Failed ${lock_sym}]"
    err=1
    return
  fi

  if ! perf record -e task-clock --filter "!lock_held(${lock_sym})" \
       -o "${perfdata}" true 2> /dev/null
  then
    echo "Lock-held bpf-filter test [Failed !lock_held(${lock_sym})]"
    err=1
    return
  fi

  if ! perf record -e task-clock --filter 'lock_held(&dentry)' \
       -o "${perfdata}" true 2> /dev/null
  then
    echo "Lock-held bpf-filter test [Failed &dentry]"
    err=1
    return
  fi

  if ! perf record -e task-clock --filter 'lock_held(mmap_lock)' \
       -o "${perfdata}" perf bench mem mmap -t 2 -l 10 2> /dev/null
  then
    echo "Lock-held bpf-filter test [Failed mmap_lock]"
    err=1
    return
  fi

  if ! perf record -e task-clock --filter 'lock_held(rq_lock) || lock_held(spinlock)' \
       -o "${perfdata}" true 2> /dev/null
  then
    if ! perf record -e task-clock --filter 'lock_held(rq_lock) || lock_held(spinlock)' \
         -o /dev/null true 2>&1 | grep -q "Kernel BTF lacks required"
    then
      echo "Lock-held bpf-filter test [Failed rq_lock/spinlock]"
      err=1
      return
    fi
  fi

  if ! perf record -e task-clock --filter 'lock_held(mutex) || lock_held(rwsem)' \
       -o "${perfdata}" true 2> /dev/null
  then
    echo "Lock-held bpf-filter test [Failed lock type]"
    err=1
    return
  fi

  if ! perf record -e task-clock --filter 'lock_held_write(rcu) || lock_held(srcu)' \
       -o "${perfdata}" true 2> /dev/null
  then
    echo "Lock-held bpf-filter test [Failed rcu:W/srcu]"
    err=1
    return
  fi

  if ! perf record -e task-clock --filter 'lock_held_read(rcu)' \
       -o "${perfdata}" true 2> /dev/null
  then
    if ! perf record -e task-clock --filter 'lock_held_read(rcu)' \
         -o /dev/null true 2>&1 | grep -q CONFIG_PREEMPT_RCU
    then
      echo "Lock-held bpf-filter test [Failed lock_held_read(rcu)]"
      err=1
      return
    fi
  fi

  if ! perf record -e task-clock \
       --filter 'lock_held_read(mmap_lock) || lock_held_write(mmap_lock)' \
       -o "${perfdata}" true 2> /dev/null
  then
    echo "Lock-held bpf-filter test [Failed lock_held_read/write(mmap_lock)]"
    err=1
    return
  fi

  if ! perf record -e task-clock --filter 'lock_held(mmap_lock:R) || lock_held(mmap_lock:W)' \
       -o "${perfdata}" true 2> /dev/null
  then
    echo "Lock-held bpf-filter test [Failed mmap_lock:R/:W]"
    err=1
    return
  fi

  if perf list tracepoint 2> /dev/null | grep -q kmem:mm_page_alloc
  then
    if ! perf record -e kmem:mm_page_alloc --filter 'lock_held(mutex) || lock_held(rwsem)' \
         -o "${perfdata}" true 2> /dev/null
    then
      echo "Lock-held bpf-filter test [Failed tracepoint kmem:mm_page_alloc]"
      err=1
      return
    fi
  fi

  if perf record -e task-clock --filter 'lock_held_read(rq_lock)' \
       -o /dev/null true 2> /dev/null
  then
    echo "Lock-held bpf-filter test [Failed lock_held_read(rq_lock) should fail]"
    err=1
    return
  fi

  if perf record -e task-clock --filter 'lock_held(nonexistent_lock_xyz)' \
       -o /dev/null true 2> /dev/null
  then
    echo "Lock-held bpf-filter test [Failed nonexistent lock should fail]"
    err=1
    return
  fi

  echo "Lock-held bpf-filter test [Success]"
}

test_bpf_filter_priv

if [ $err = 0 ]; then
  test_bpf_filter_basic
fi

if [ $err = 0 ]; then
  test_bpf_filter_fail
fi

if [ $err = 0 ]; then
  test_bpf_filter_group
fi

if [ $err = 0 ]; then
  test_bpf_filter_multi
fi

if [ $err = 0 ]; then
  test_bpf_filter_cgroup
fi

if [ $err = 0 ]; then
  test_bpf_filter_lock_held
fi

cleanup
exit $err
