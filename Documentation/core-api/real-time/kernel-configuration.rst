.. SPDX-License-Identifier: GPL-2.0

==============================
Real-Time Kernel configuration
==============================

.. contents:: Table of Contents
   :depth: 3
   :local:

Introduction
============

This document lists the kernel configuration options that might affect a
real-time kernel's worst-case latency.  It is intended for system integrators.

Configuration options
=====================

.. Please keep the configuration listings alphabetically ordered

CPU frequency governors
-----------------------

``CONFIG_CPU_FREQ``
^^^^^^^^^^^^^^^^^^^

:Expectation: enabled
:Severity: *high*

The CPU frequency scaling subsystem ensures that the processor can operate at
its maximum supported frequency.  While, in general, bootloaders are tasked
with setting the CPU clock to the highest speed on boot, some do not.  It is
thus desirable to keep this option enabled.

.. caution::

  A real-time kernel is not about being "as fast as possible", however
  real-time requirements may demand that the CPU is clocked at a particular
  speed.

``CONFIG_CPU_FREQ_DEFAULT_GOV_PERFORMANCE``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

:Expectation: enabled
:Severity: *high*

Real-Time workloads expect a fixed CPU frequency during execution.  Using the
performance governor is an easy way to achieve that purely from kernel
configuration.

This is not an absolute rule.  Some setups might prefer to clock the CPU to
lower speeds due to thermal packaging or other requirements.  The key is that
the CPU frequency remains constant once set.

Non-performance CPU frequency governors
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

:Expectation: disabled
:Severity: *medium*

To ensure reproducible system latency measurements, disable the
non-``PERFORMANCE`` CPU frequency governors whenever possible.  This avoids
the risk of unknown userspace tasks implicitly or explicitly setting a
different CPU frequency governor, and thereby changing latency behavior while
the system is running.

If disabling other frequency governors is not an option, use a governor that
keeps the CPU frequency fixed.  For example,
``CONFIG_CPU_FREQ_DEFAULT_GOV_USERSPACE`` can be enabled when userspace is
responsible for setting a *stable* frequency during system initialization.

If a low CPU frequency is desired, then
``CONFIG_CPU_FREQ_DEFAULT_GOV_POWERSAVE`` can be set.

The ``ONDEMAND`` governor should not be enabled on a real-time system.  Its
frequency changes depend on workload behavior and can significantly harm
determinism.

For more information, see Documentation/admin-guide/pm/cpufreq.rst

``CONFIG_CPU_IDLE``
-------------------

:Expectation: enabled
:Severity: *info*

CPU idle states (C-states) allow the processor to enter low-power modes during
periods of inactivity.  Very-low CPU idle states may require flushing the CPU
caches and lowering or disabling the clocking.  This can lower power
consumption, but it also increases the entry and exit latency from such
states.

While disabling this option eliminates cpuidle-related latencies, doing so can
significantly impact hardware longevity, warranty, and thermal behavior.
Users should cap the maximum C-state to C1 instead.  For ACPI platforms, this
can be achieved by using the boot parameter [1]_::

  processor.max_cstate=1

Higher C-states can be acceptable depending on the user workload's latency
requirements.  For ACPI-based platforms, use the ``cpupower idle-info``
command to inspect the available idle states.

For more information, please see:

- ``linux/tools/power/cpupower``
- Documentation/admin-guide/pm/cpuidle.rst
- Documentation/admin-guide/pm/index.rst

``CONFIG_DRM``
--------------

:Expectation: disabled
:Severity: *info*

GPU-accelerated workloads can share system resources with the CPU, including
last-level cache (LLC) and memory bandwidth.  Modern integrated GPUs optimize
graphics performance at the expense of CPU determinism.

Examples of affected platforms:

- Intel processors with integrated graphics (Gen9 and later)
- AMD APUs with Radeon Graphics
- Xilinx Zynq UltraScale+ MPSoC EG/EV series

If graphics workloads must run alongside real-time tasks, users must conduct
thorough stress testing using tools like ``glmark2`` while measuring the
overall system latency.

For more information, please check:

- Documentation/core-api/real-time/hardware.rst ("Regarding hardware" section)
- Documentation/filesystems/resctrl.rst
- `Real-Time and Graphics: A Contradiction? <https://web.archive.org/web/20221025085614/https://linutronix.de/PDF/Realtime_and_graphics-acontradiction2021.pdf>`_

``CONFIG_EFI_DISABLE_RUNTIME``
------------------------------

:Expectation: enabled
:Severity: *medium*

EFI is the standard boot and firmware interface for multiple architectures.
EFI runtime services provide callback functions to be called from the kernel;
e.g., as utilized by (``CONFIG_EFI_VARS*``) or (``CONFIG_RTC_DRV_EFI``).  For
the former, the kernel calls into EFI to update the EFI variables.

Calling into EFI means invoking firmware callbacks.  During such invocations,
the system might not be able to react to interrupts and will thus not be able
to perform a context switch.  This can cause significant latency spikes for
the real-time system.

``CONFIG_PREEMPT_RT`` enables this option by default.  If this option is
manually disabled at build time, the following boot parameter [1]_ may be used
to disable EFI runtime at boot up::

  efi=noruntime

Alternatively, confine EFI runtime service calls to a housekeeping CPU by
restricting the ``efi_runtime`` workqueue CPU affinity.  For example, set that
workqueue's affinity to CPU #0 and pin your RT tasks to a different CPU range.
See Documentation/core-api/workqueue.rst

``CONFIG_NO_HZ`` / ``CONFIG_NO_HZ_FULL``
----------------------------------------

:Expectation: disabled
:Severity: *medium*

Tickless operation can increase kernel-to-userspace transition latency due to
the extra accounting and state book-keeping.

*Guidance by real-time workload type:*

- For periodic workloads; e.g., control loops executing every 100 µs, avoid
  ``NO_HZ`` modes.  Consistent kernel ticks are preferable.

- For computation-intensive workloads; e.g. extended userspace execution,
  ``NO_HZ_FULL`` may be beneficial.  In such cases, users should offload the
  kernel housekeeping to dedicated CPUs and isolate compute cores.

See also Documentation/timers/no_hz.rst

``CONFIG_PREEMPT_RT``
---------------------

:Expectation: enabled
:Severity: **fatal**

This option must be enabled, or the resulting kernel will not be fully
preemptible and real-time capable.

``CONFIG_TRACING`` (and tracing options)
----------------------------------------

:Expectation: enabled
:Severity: *info*

Shipping kernels with tracing support enabled (but not actively running) is
highly recommended.  This will allow the users to extract more information if
latency problems arise.  Nonetheless, some tracers do incur latency overhead
just by being enabled.

.. caution::

  Users should *not* make use of tracers or trace events during production
  real-time kernel operation as they can add considerable overhead and degrade
  the system's latency.

``CONFIG_IRQSOFF_TRACER`` and ``CONFIG_PREEMPT_TRACER``
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

:Expectation: disabled
:Severity: *high*

These tracers do incur measurable latency overhead even when tracing is not
currently active.

Boot parameters and task isolation
==================================

Kernel configuration options alone do not determine a real-time system's
worst-case latency.  Integrators commonly rely on boot parameters and
runtime tunables as well, to keep kernel housekeeping work away from
latency-sensitive tasks.  The parameters below complement the options
described above.  Each one is documented in detail in
Documentation/admin-guide/kernel-parameters.rst; the notes here focus on
the aspects that matter for real-time latency.  For the full CPU
isolation model and its limitations, see
Documentation/admin-guide/cpu-isolation.rst.

.. caution::

  CPU isolation is best effort.  Unbound workqueues, kernel threads,
  timers, and interrupts may still run on isolated CPUs unless they are
  explicitly steered away.  Measure the resulting latency with tools
  such as ``osnoise``, ``timerlat``, and ``rtla`` rather than assuming
  that an isolated CPU is free of kernel noise.  See
  Documentation/timers/no_hz.rst and Documentation/tools/rtla/index.rst.

CPU isolation
-------------

``isolcpus=``
  Format: ``[flag-list,]<cpu-list>``.  Isolates the listed CPUs from the
  disturbances selected by the flag list (default: ``domain``):

  ``domain``
    Remove the CPUs from the scheduler domains.  This is the default
    when no flag is given.  Domain isolation cannot be undone at
    runtime; use cpusets when the isolated CPU set must change
    dynamically.  Isolated CPUs remain usable through CPU affinity or
    cpusets.

  ``nohz``
    Stop the tick when a single task runs and offload kernel noise,
    including RCU callbacks.  This is equivalent to ``nohz_full=``.
    The residual 1 Hz tick is offloaded to workqueues, which must be
    affined to housekeeping CPUs through the global workqueue
    ``cpumask`` (/sys/devices/virtual/workqueue/cpumask); by default
    that workqueue may run on any CPU.

  ``managed_irq``
    Prevent managed interrupts from being targeted at isolated CPUs
    when their automatically computed affinity mask also contains
    housekeeping CPUs.  This is best effort and has no effect when the
    mask contains isolated CPUs only.  See
    Documentation/core-api/irq/managed_irq.rst.

  Apart from the best-effort managed IRQ redirection, these flags do
  not stop kernel threads, timers, or interrupts that are already
  affined to the isolated CPUs.  A practical configuration therefore
  combines ``isolcpus=`` with ``nohz_full=``, ``rcu_nocbs=``, an
  interrupt affinity mask, and a C-state limit.
``nohz_full=``
  Format: ``<cpu-list>``.  Requires ``CONFIG_NO_HZ_FULL=y``.  Stops the
  scheduler tick on the listed CPUs whenever possible.  The boot CPU is
  forced outside the range to maintain timekeeping, and the RCU
  callbacks of the listed CPUs are offloaded as if they had been
  passed to ``rcu_nocbs=``.  This parameter takes precedence over
  ``CONFIG_RCU_NOCB_CPU_DEFAULT_ALL``.

  Tickless operation can increase the kernel-to-userspace transition
  latency, so it is most useful for workloads that execute in
  userspace for long periods with few syscalls.  Periodic workloads
  with short periods may prefer a consistent tick instead.

RCU callback offloading
-----------------------

``rcu_nocbs[=cpu-list]``
  In kernels built with ``CONFIG_RCU_NOCB_CPU=y``, move RCU callback
  invocation for the listed CPUs out of softirq context and into
  per-CPU ``rcuo`` kthreads.  This reduces OS jitter on the offloaded
  CPUs.  If the argument is omitted, no CPU is offloaded at boot, but
  the mode can be toggled at runtime through cpusets.  ``nohz_full=``
  implies the same offload for the CPUs it lists.

``rcu_nocb_poll``
  Make the ``rcuo`` kthreads poll for callbacks instead of requiring
  the offloaded CPUs to wake them.  This improves the real-time
  response at the cost of higher power consumption, because the
  kthreads wake up periodically to do the polling.

Interrupt affinity
------------------

``irqaffinity=``
  Format: ``<cpu-list>``.  Sets the default affinity mask for
  interrupts that do not have an explicit affinity.  Managed
  interrupts, such as MSI-X queue interrupts, derive their affinity
  from the device queue mask instead and cannot be changed through
  ``/proc/irq/*``.  Combine ``irqaffinity=`` with the ``managed_irq``
  flag of ``isolcpus=`` to keep interrupts away from isolated CPUs
  where possible.  See Documentation/core-api/irq/managed_irq.rst.

Idle state limits
-----------------

``processor.max_cstate=``
  ACPI platforms only.  Limits the deepest C-state the processor may
  enter.  ``processor.max_cstate=1`` caps the processor at C1 and
  avoids the entry and exit latency, cache flushing, and clock effects
  of deeper states.  A value of 9 overrides any DMI blacklist limit.

``intel_idle.max_cstate=``
  x86 platforms using ``intel_idle`` only.  A value between 1 and 9
  specifies the maximum C-state depth.  A value of 0 disables
  ``intel_idle`` and falls back to ``acpi_idle``; it does not disable
  C-states.

Deeper C-states save power but increase wakeup latency.  Choose the
shallowest state that still meets the platform's power and thermal
requirements, and validate the result with the tools listed above.

Real-time throttling
--------------------

``kernel.sched_rt_runtime_us``
  Together with ``kernel.sched_rt_period_us``, this sysctl defines the
  total bandwidth available to SCHED_DEADLINE entities.  When
  ``CONFIG_RT_GROUP_SCHED`` is enabled, it also limits the bandwidth of
  the real-time scheduling groups.  The default runtime equals the
  period (1000000 us), so no bandwidth is subtracted from deadline
  tasks by default.

  Without ``CONFIG_RT_GROUP_SCHED``, SCHED_FIFO and SCHED_RR tasks are
  no longer throttled through this interface.  Instead, a per-CPU fair
  deadline server keeps non-real-time tasks running by providing
  50 ms of runtime per 1000 ms period.  That reservation is not
  disabled by setting this sysctl to -1; the server parameters are
  exposed under /sys/kernel/debug/sched/fair_server/cpuX/.

  A value of -1 removes the total deadline bandwidth limit, that is,
  runtime equals period.  Do this only after validating the workload,
  because runaway real-time tasks can then starve the rest of the
  system.  See Documentation/scheduler/sched-rt-group.rst for RT group
  scheduling details.

Kernel Debug Options
====================

Most kernel debug options add runtime overhead that increases the worst-case
latency.

.. caution::

  During development and early testing, users are encouraged to run their
  real-time workloads and peripherals with lockdep (:ref:`lockdep`) and other
  kernel debug options enabled, for a considerable amount of time.  Such
  workloads might trigger kernel code paths that were not triggered during the
  internal Linux real-time kernel development, thus helping to uncover locking
  and other types of kernel bugs.

``CONFIG_DEBUG_ATOMIC_SLEEP``
-----------------------------

:Expectation: allowed

This sanity check catches common kernel programming errors with a tolerable
latency cost.  It also increases overall scheduling as each ``might_sleep()``
can lead to a context switch.

``CONFIG_DEBUG_BUGVERBOSE`` and ``CONFIG_DEBUG_INFO*``
------------------------------------------------------

:Expectation: allowed

These options increase the kernel image size but have no latency impact.  They
are also essential for meaningful BUG logs, crash dumps, and profiling.

``CONFIG_DEBUG_FS``
-------------------

:Expectation: allowed

This is safe to include in real-time kernels, *provided that debugfs is not
accessed during production runtime*.

``CONFIG_DEBUG_KERNEL``
-----------------------

:Expectation: allowed

Meta-option which allows debug features to be enabled.  It has no runtime
impact, but beware of any debug features that it may have implicitly enabled.

``CONFIG_LOCKUP_DETECTOR``
--------------------------

:Expectation: disabled
:Severity: *high*

The lockup detector creates kernel timer callbacks that execute every few
seconds, in hard-IRQ context, even on real-time kernels.  These periodic
interrupts can cause latency spikes.

Users should use hardware watchdogs instead, which will provide a similar
functionality without the software-induced latency.

.. _lockdep:

``CONFIG_PROVE_LOCKING``
------------------------

:Expectation: disabled
:Severity: *high*

Proving the correctness of all kernel locking adds substantial overhead and
significantly increases worst-case latency.

Summary
=======

There is no "one size fits all" solution for configuring a real-time Linux
system.  Beginning with the system real-time requirements, integrators must
consider the features and functions of the system's hardware, kernel, and
userspace.  All such components must be properly configured in order to
establish and constrain the system's maximum latency.

With that in mind, any incorrect real-time kernel configuration could cause a
new maximum latency that shows up at the wrong time and is catastrophic for
the real-time system's latency.

References
==========

.. [1] See Documentation/admin-guide/kernel-parameters.rst
