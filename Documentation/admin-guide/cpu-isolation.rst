.. SPDX-License-Identifier: GPL-2.0

=============
CPU Isolation
=============

Introduction
============

"CPU Isolation" means leaving a CPU exclusive to a given workload
without any undesired code interference from the kernel.

Those interferences, commonly pointed out as "noise", can be triggered
by asynchronous events (interrupts, timers, scheduler preemption by
workqueues and kthreads, ...) or synchronous events (syscalls and page
faults).

Such noise usually goes unnoticed. After all, synchronous events are a
component of the requested kernel service. And asynchronous events are
either sufficiently well-distributed by the scheduler when executed
as tasks or reasonably fast when executed as interrupt. The timer
interrupt can even execute 1024 times per seconds without a significant
and measurable impact most of the time.

However some rare and extreme workloads can be quite sensitive to
those kinds of noise. This is the case, for example, with high
bandwidth network processing that can't afford losing a single packet
or very low latency network processing. Typically those use cases
involve DPDK, bypassing the kernel networking stack and performing
direct access to the networking device from userspace.

In order to run a CPU without or with limited kernel noise, the
related housekeeping work needs to be either shut down, migrated or
offloaded.

Housekeeping
============

In the CPU isolation terminology, housekeeping is the work, often
asynchronous, that the kernel needs to process in order to maintain
all its services. It matches the noises and disturbances enumerated
above except when at least one CPU is isolated. Then housekeeping may
make use of further coping mechanisms if CPU-tied work must be
offloaded.

Housekeeping CPUs are the non-isolated CPUs where the kernel noise
is moved away from isolated CPUs.

The isolation can be implemented in several ways depending on the
nature of the noise:

- Unbound work, where "unbound" means not tied to any CPU, can be
  simply migrated away from isolated CPUs to housekeeping CPUs.
  This is the case of unbound workqueues, kthreads and timers.

- Bound work, where "bound" means tied to a specific CPU, usually
  can't be moved away as-is by nature. Either:

	- The work must switch to a locked implementation. E.g.:
	  This is the case of RCU with CONFIG_RCU_NOCB_CPU.

	- The related feature must be shut down and considered
	  incompatible with isolated CPUs. E.g.: Lockup watchdog,
	  unreliable clocksources, etc...

	- An elaborate and heavyweight coping mechanism stands as a
	  replacement. E.g.: the timer tick is shut down on nohz_full
	  CPUs but with the constraint of running a single task on
	  them. A significant cost penalty is added on kernel entry/exit
	  and a residual 1Hz scheduler tick is offloaded to housekeeping
	  CPUs.

In any case, housekeeping work has to be handled, which is why there
must be at least one housekeeping CPU in the system, preferably more
if the machine runs a lot of CPUs. For example one per node on NUMA
systems.

Also CPU isolation often means a tradeoff between noise-free isolated
CPUs and added overhead on housekeeping CPUs, sometimes even on
isolated CPUs entering the kernel.

Isolation features
==================

Different levels of isolation can be configured in the kernel, each of
which has its own drawbacks and tradeoffs.

Scheduler domain isolation
--------------------------

This feature isolates a CPU from the scheduler topology. As a result,
the target isn't part of the load balancing. Tasks won't migrate
either from or to it unless affined explicitly.

As a side effect the CPU is also isolated from unbound workqueues and
unbound kthreads.

Requirements
~~~~~~~~~~~~

- CONFIG_CPUSETS=y for the cpusets-based interface

Tradeoffs
~~~~~~~~~

By nature, the system load is overall less distributed since some CPUs
are extracted from the global load balancing.

Interfaces
~~~~~~~~~~

- Documentation/admin-guide/cgroup-v2.rst cpuset isolated partitions are recommended
  because they are tunable at runtime.

- The 'isolcpus=' kernel boot parameter with the 'domain' flag is a
  less flexible alternative that doesn't allow for runtime
  reconfiguration.

IRQs isolation
--------------

Isolate the IRQs whenever possible, so that they don't fire on the
target CPUs.

Interfaces
~~~~~~~~~~

- The file /proc/irq/\*/smp_affinity as explained in detail in
  Documentation/core-api/irq/irq-affinity.rst page.

- The "irqaffinity=" kernel boot parameter for a default setting.

- The "managed_irq" flag in the "isolcpus=" kernel boot parameter
  tries a best effort affinity override for managed IRQs.

Full Dynticks (aka nohz_full)
-----------------------------

Full dynticks extends the dynticks idle mode, which stops the tick when
the CPU is idle, to CPUs running a single task in userspace. That is,
the timer tick is stopped if the environment allows it.

Global timer callbacks are also isolated from the nohz_full CPUs.

Requirements
~~~~~~~~~~~~

- CONFIG_NO_HZ_FULL=y

Constraints
~~~~~~~~~~~

- The isolated CPUs must run a single task only. Multitask requires
  the tick to maintain preemption. This is usually fine since the
  workload usually can't stand the latency of random context switches.

- No call to the kernel from isolated CPUs, at the risk of triggering
  random noise.

- No use of POSIX CPU timers on isolated CPUs.

- Architecture must have a stable and reliable clocksource (no
  unreliable TSC that requires the watchdog).


Tradeoffs
~~~~~~~~~

In terms of cost, this is the most invasive isolation feature. It is
assumed to be used when the workload spends most of its time in
userspace and doesn't rely on the kernel except for preparatory
work because:

- RCU adds more overhead due to the locked, offloaded and threaded
  callbacks processing (the same that would be obtained with "rcu_nocbs"
  boot parameter).

- Kernel entry/exit through syscalls, exceptions and IRQs are more
  costly due to fully ordered RmW operations that maintain userspace
  as RCU extended quiescent state. Also the CPU time is accounted on
  kernel boundaries instead of periodically from the tick.

- Housekeeping CPUs must run a 1Hz residual remote scheduler tick
  on behalf of the isolated CPUs.

Checklist
=========

You have set up each of the above isolation features but you still
observe jitters that trash your workload? Make sure to check a few
elements before proceeding.

Some of these checklist items are similar to those of real-time
workloads:

- Use mlock() to prevent your pages from being swapped away. Page
  faults are usually not compatible with jitter sensitive workloads.

- Avoid SMT to prevent your hardware thread from being "preempted"
  by another one.

- CPU frequency changes may induce subtle sorts of jitter in a
  workload. Cpufreq should be used and tuned with caution.

- Deep C-states may result in latency issues upon wake-up. If this
  happens to be a problem, C-states can be limited via kernel boot
  parameters such as processor.max_cstate or intel_idle.max_cstate.
  More finegrained tunings are described in
  Documentation/admin-guide/pm/cpuidle.rst page

- Your system may be subject to firmware-originating interrupts - x86 has
  System Management Interrupts (SMIs) for example. Check your system BIOS
  to disable such interference, and with some luck your vendor will have
  a BIOS tuning guidance for low-latency operations.


Full isolation example
======================

In this example, the system has 8 CPUs and the 8th is to be fully
isolated. Since CPUs start from 0, the 8th CPU is CPU 7.

Kernel parameters
-----------------

Set the following kernel boot parameters to disable SMT and setup tick
and IRQ isolation:

- Full dynticks: nohz_full=7

- IRQs isolation: irqaffinity=0-6

- Managed IRQs isolation: isolcpus=managed_irq,7

- Prevent SMT: nosmt

The full command line is then:

  nohz_full=7 irqaffinity=0-6 isolcpus=managed_irq,7 nosmt

CPUSET configuration (cgroup v2)
--------------------------------

Assuming cgroup v2 is mounted to /sys/fs/cgroup, the following script
isolates CPU 7 from scheduler domains.

::

  cd /sys/fs/cgroup
  # Activate the cpuset subsystem
  echo +cpuset > cgroup.subtree_control
  # Create partition to be isolated
  mkdir test
  cd test
  echo +cpuset > cgroup.subtree_control
  # Isolate CPU 7
  echo 7 > cpuset.cpus
  echo "isolated" > cpuset.cpus.partition

The userspace workload
----------------------

Fake a pure userspace workload, the program below runs a dummy
userspace loop on the isolated CPU 7.

::

  #include <stdio.h>
  #include <fcntl.h>
  #include <unistd.h>
  #include <errno.h>
  int main(void)
  {
      // Move the current task to the isolated cpuset (bind to CPU 7)
      int fd = open("/sys/fs/cgroup/test/cgroup.procs", O_WRONLY);
      if (fd < 0) {
          perror("Can't open cpuset file...\n");
          return 0;
      }

      write(fd, "0\n", 2);
      close(fd);

      // Run an endless dummy loop until the launcher kills us
      while (1)
      ;

      return 0;
  }

Build it and save for later step:

::

  # gcc user_loop.c -o user_loop

The launcher
------------

The below launcher runs the above program for 10 seconds and traces
the noise resulting from preempting tasks and IRQs.

::

  TRACING=/sys/kernel/tracing/
  # Make sure tracing is off for now
  echo 0 > $TRACING/tracing_on
  # Flush previous traces
  echo > $TRACING/trace
  # Record disturbance from other tasks
  echo 1 > $TRACING/events/sched/sched_switch/enable
  # Record disturbance from interrupts
  echo 1 > $TRACING/events/irq_vectors/enable
  # Now we can start tracing
  echo 1 > $TRACING/tracing_on
  # Run the dummy user_loop for 10 seconds on CPU 7
  ./user_loop &
  USER_LOOP_PID=$!
  sleep 10
  kill $USER_LOOP_PID
  # Disable tracing and save traces from CPU 7 in a file
  echo 0 > $TRACING/tracing_on
  cat $TRACING/per_cpu/cpu7/trace > trace.7

If no specific problem arose, the output of trace.7 should look like
the following:

::

  <idle>-0 [007] d..2. 1980.976624: sched_switch: prev_comm=swapper/7 prev_pid=0 prev_prio=120 prev_state=R ==> next_comm=user_loop next_pid=1553 next_prio=120
  user_loop-1553 [007] d.h.. 1990.946593: reschedule_entry: vector=253
  user_loop-1553 [007] d.h.. 1990.946593: reschedule_exit: vector=253

That is, no specific noise triggered between the first trace and the
second during 10 seconds when user_loop was running.

Debugging
=========

Of course things are never so easy, especially on this matter.
Chances are that actual noise will be observed in the aforementioned
trace.7 file.

The best way to investigate further is to enable finer grained
tracepoints such as those of subsystems producing asynchronous
events: workqueue, timer, irq_vector, etc... It also can be
interesting to enable the tick_stop event to diagnose why the tick is
retained when that happens.

Some tools may also be useful for higher level analysis:

- Documentation/tools/rtla/rtla.rst provides a suite of tools to analyze
  latency and noise in the system. For example Documentation/tools/rtla/rtla-osnoise.rst
  runs a kernel tracer that analyzes and output a summary of the noises.

- cpunoise does something similar to rtla-osnoise but in userspace. It is available
  at https://git.kernel.org/pub/scm/linux/kernel/git/frederic/cpunoise.git

Runtime IRQ isolation
=====================

While at least one ``cpuset.cpus.partition=isolated`` partition is active
at runtime, genirq keeps the placement of unmanaged interrupts off the
runtime-isolated CPUs.  The runtime set is ``HK_TYPE_DOMAIN_BOOT`` minus
``HK_TYPE_DOMAIN``, so boot-time ``isolcpus=domain`` CPUs behave exactly
as they do on a kernel without runtime isolation.

The kernel closes the placement windows which userspace cannot see: a
late ``request_irq()``, ``ndo_open()``/``pci_alloc_irq_vectors()``, a
ring reset, the initial x86 APIC vector, an SR-IOV VF spawn, a multi-CPU
affinity mask and the CPU hotplug fallbacks.  It deliberately does not
evict an interrupt which was already placed before the partition was
created.  Userspace which creates an isolated partition has to migrate
the pre-existing unmanaged interrupts with
``/proc/irq/N/smp_affinity`` before it starts the latency-sensitive
workload; a partition created while interrupts are already running can
keep them on the isolated CPUs until the next placement event, which is
the control-plane transition.

This is best-effort avoidance, not a hard guarantee: an explicit request,
an emergency ``-ENOSPC`` fallback, the activation fallback and a deferred
hardware move (``IRQCHIP_MOVE_DEFERRED``) can still deliver to an isolated
CPU until the next interrupt completes the move.

Which interrupts are filtered
-----------------------------

Only delivery chips which advertise ``IRQCHIP_AFFINITY_FILTERABLE``
participate; today that is the x86 APIC vector chip, GICv3/ITS is not
enabled yet.  The walk starts at the descriptor's ``irq_data`` and
follows ``parent_data`` to the delivery chip; every forwarding level
between the two which implements ``.irq_set_affinity`` must be marked
``IRQCHIP_AFFINITY_PASSTHROUGH``, unless it uses the generic
``irq_chip_set_affinity_parent()`` forwarder, which needs no mark; an
unmarked level disables filtering for the whole chain, and the parent
levels beyond the delivery chip are never walked.  The
per-interrupt file ``/sys/kernel/debug/irq/irqs/<number>`` prints the
decision as ``isolation: filterable`` or ``isolation: unfiltered``.
Per-CPU and managed interrupts are never filtered.

``IRQF_NOBALANCING`` makes the filter inert once the no-balancing state
is visible, but it does not exempt the activation placement: upstream
applies the flag after ``irq_activate()``, so a request set before
``request_irq()`` is filtered while the vector is assigned; the request
itself is preserved.  To keep an exact target, pre-mark the interrupt
with ``irq_set_status_flags(irq, IRQ_NO_BALANCING)`` before activation or
use ``irq_force_affinity()`` afterwards; an ``MSI_FLAG_ACTIVATE_EARLY``
descriptor was activated first, so only ``irq_force_affinity()`` after
``enable_irq()`` works.

Explicit pins and automatic placement
-------------------------------------

Default placement and affinity hints are automatic: when the filter
changes the programmed mask, the placed mask becomes the recorded
affinity, and ``/proc/irq/N/smp_affinity`` and the affinity notifier
report it.

When the emergency ``-ENOSPC`` fallback cannot program the widened
mask, the request is recorded instead (the chip keeps its current
placement).

A ``/proc`` write is explicit and authoritative; it is
preserved if all its online CPUs are runtime-isolated, and the file keeps
reporting the request while the chip is programmed with the non-isolated
subset.  ``irq_force_affinity()`` bypasses the filter.  An in-kernel
``irq_set_affinity()`` is explicit too: the filter subtracts the isolated
CPUs while another online target remains, but the request is never
widened.  ``irq_set_affinity_and_hint()`` stays automatic, and
``irq_restore_affinity_auto()`` restores a recorded placement without
turning a pin set in the meantime back into an automatic one (the NAPI
restore is the in-tree user).  The notifier reports the recorded
affinity, including after a deferred move: the move is programmed from
interrupt context, the placed mask is recorded when it completes and the
notifier is scheduled again with it.

irqbalance must be disabled before the runtime partition is created,
preferably from boot: it writes single-CPU ``/proc`` masks which are
explicit pins, so stopping it later does not restore their automatic
placement.  Either disable it from boot or use a balancer which reads
``cpuset.cpus.isolated``.  A broad mask written back through ``/proc``
still avoids the isolated CPUs, but stays explicit: if every online CPU
in it is isolated, the IRQ cannot fall back to housekeeping CPUs.

CPU hotplug
-----------

Taking a housekeeping CPU offline must not spill its unmanaged interrupts
into the partition.  When every CPU of a request goes offline, the
CPU-offline path breaks the affinity; the filtered
``irq_do_set_affinity()`` subtracts the runtime-isolated CPUs from that
emergency mask, so the interrupt does not land on one of them unless the
whole system is isolated.  The kernel replaced the request, so the new
placement is recorded as automatic and a later placement event may move
it again.

A CPU coming online leaves unmanaged interrupts alone, as upstream
does: an explicit request which lost its online targets to runtime
isolation is not rebound on the online event, and converges on the next
placement event instead (a new request, a ``/proc/irq/N/smp_affinity``
write or another hotplug event).

The one window is a change of the isolated set while its CPU is offline:
the cpuset side defers the housekeeping update to a work item, and a CPU
which comes online before that item runs is still reported as
housekeeping.  The kernel does not re-evaluate pre-existing placements
when the housekeeping masks change, so a placement made in that window is
not evicted later.  There is no completion notification for the deferred
housekeeping update, and ``cpuset.cpus.isolated`` is updated before it
runs: userspace has to re-assert the affinity after the CPU has come
online and verify (``/proc/irq/N/effective_affinity_list``) that the
interrupt has left the CPU, retrying the write if it has not.  A boot-time
``isolcpus=domain`` CPU keeps its historical IRQ semantics: it stays part
of that emergency mask as before, while the emergency ``-ENOSPC``
widening never adds it.  A request which itself names such a CPU is still
retried as the last resort when the widened mask cannot be programmed;
the widening and the request retry are separate.

Threaded interrupts
-------------------

On ``CONFIG_PREEMPT_RT`` most handlers run in threaded context.  The IRQ
thread follows the effective affinity through the existing
``IRQTF_AFFINITY`` lazy update, so an idle thread runs its next handler on
a housekeeping CPU; a handler already running finishes on the old CPU.
An interrupt placed before the partition was created keeps its thread on
the isolated CPU until userspace migrates it, the same boundary as the
delivery.  Keep latency-critical RT tasks above the threaded IRQ default
(``SCHED_FIFO`` 50), or let the device settle first; a housekeeping CPU
cannot be added to the task's affinity inside an isolated partition.
