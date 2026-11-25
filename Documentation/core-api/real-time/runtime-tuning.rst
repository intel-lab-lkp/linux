.. SPDX-License-Identifier: GPL-2.0

.. _real_time_runtime_tuning:

==============================
Real-time runtime tuning
==============================

.. contents:: Table of Contents
   :depth: 2
   :local:

Introduction
============

Kernel configuration options alone do not determine a real-time system's
worst-case latency.  Integrators commonly rely on boot parameters and
runtime tunables as well, to keep kernel housekeeping work away from
latency-sensitive tasks.  This document describes those runtime options;
the build-time options are covered in
Documentation/core-api/real-time/kernel-configuration.rst.

The parameters below complement the configuration options described in
that document.  Some of them correspond to a configuration option; the
configuration guide links to the relevant section here when necessary.
Each parameter is documented in detail in
Documentation/admin-guide/kernel-parameters.rst; the notes here focus on
the aspects that matter for real-time latency.  Consider these options
only when the workload suffers from the corresponding interference;
leave them disabled otherwise, as each of them trades flexibility or
power for a lower worst-case latency.

The notes below follow the decisions an integrator has to make: whether
to limit CPU idle states, whether to keep tasks off a CPU, whether to
stop its tick, and where interrupts should run.  For the full CPU
isolation model and its limitations, see
Documentation/admin-guide/cpu-isolation.rst.

.. _real_time_cpu_idle_limits:

CPU idle state limits
=====================

CPU idle states (C-states) allow the processor to enter low-power modes
during periods of inactivity.  Very-low CPU idle states may require
flushing the CPU caches and lowering or disabling the clocking.  This can
lower power consumption, but it also increases the entry and exit latency
from such states.

While disabling ``CONFIG_CPU_IDLE`` eliminates cpuidle-related latencies,
doing so can significantly impact hardware longevity, warranty, and
thermal behavior.  Users should cap the maximum C-state to C1 instead.
For ACPI platforms, this can be achieved by using the boot parameter::

  processor.max_cstate=1

On x86 systems using ``intel_idle``, the ``intel_idle.max_cstate=`` boot
parameter sets the maximum C-state depth.  A value of 0 disables
``intel_idle`` and falls back to ``acpi_idle``; it does not disable
C-states.

Higher C-states can be acceptable depending on the user workload's latency
requirements.  For ACPI-based platforms, use the ``cpupower idle-info``
command to inspect the available idle states.

For more information, please see:

- ``linux/tools/power/cpupower``
- Documentation/admin-guide/pm/cpuidle.rst
- Documentation/admin-guide/pm/index.rst

.. _real_time_efi_runtime:

EFI runtime services
====================

EFI is the standard boot and firmware interface for multiple architectures.
EFI runtime services provide callback functions to be called from the kernel;
e.g., as utilized by (``CONFIG_EFI_VARS*``) or (``CONFIG_RTC_DRV_EFI``).  For
the former, the kernel calls into EFI to update the EFI variables.

Calling into EFI means invoking firmware callbacks.  During such invocations,
the system might not be able to react to interrupts and will thus not be able
to perform a context switch.  This can cause significant latency spikes for
the real-time system.

``CONFIG_PREEMPT_RT`` enables ``CONFIG_EFI_DISABLE_RUNTIME`` by default.
If that option is disabled at build time, the following boot parameter may
be used to disable EFI runtime at boot up::

  efi=noruntime

Alternatively, confine EFI runtime service calls to a housekeeping CPU by
restricting the ``efi_runtime`` workqueue CPU affinity.  For example, set that
workqueue's affinity to CPU #0 and pin your RT tasks to a different CPU range.
See Documentation/core-api/workqueue.rst.

.. _real_time_cpu_isolation:

CPU isolation
=============

.. caution::

  CPU isolation is best effort.  Work that is explicitly bound to an
  isolated CPU, such as per-CPU kernel threads, bound workqueues, and
  interrupts, may still run there unless it is steered away.  Measure
  the resulting latency with tools such as ``osnoise``, ``timerlat``,
  and ``rtla`` rather than assuming that an isolated CPU is free of
  kernel noise.  See Documentation/timers/no_hz.rst and
  Documentation/tools/rtla/index.rst.

``isolcpus=``
  Format: ``[flag-list,]<cpu-list>``.  Isolates the listed CPUs from the
  disturbances selected by the flag list (default: ``domain``):

  ``domain``
    Remove the CPUs from the scheduler domains.  This is the default
    when no flag is given.  Domain isolation cannot be undone at
    runtime; use cpusets when the isolated CPU set must change
    dynamically.  Isolated CPUs remain usable through CPU affinity or
    cpusets.  Unbound workqueues and unbound kernel threads are
    confined to the housekeeping CPUs as a side effect.  Consider it
    for CPUs dedicated to a latency-sensitive workload.

  ``nohz``
    Equivalent to ``nohz_full=``; see below.  The residual 1 Hz tick is
    offloaded to workqueues, which must be affine to the housekeeping
    CPUs through the global workqueue ``cpumask``
    (/sys/devices/virtual/workqueue/cpumask).  By default the global
    workqueue runs on all CPUs; configure this cpumask manually after
    boot, or use the ``domain`` flag to confine unbound workqueues.

  A practical configuration therefore combines ``isolcpus=`` with
  ``nohz_full=``, ``rcu_nocbs=``, an interrupt affinity mask, and, on
  x86 systems, a C-state limit.

  Timer placement follows the same choice.  By default a migratable
  timer expires on the CPU that armed it; with ``nohz`` (or
  ``nohz_full=``), timers and hrtimers armed on the isolated CPUs are
  migrated to housekeeping CPUs.

``nohz_full=``
  Format: ``<cpu-list>``.  Requires ``CONFIG_NO_HZ_FULL=y``.  Stops the
  scheduler tick on the listed CPUs whenever possible.  The boot CPU is
  forced outside the range to maintain timekeeping, and the RCU
  callbacks of the listed CPUs are offloaded as if they had been
  passed to ``rcu_nocbs=``; see the RCU callback offloading section
  below.  This parameter takes precedence over
  ``CONFIG_RCU_NOCB_CPU_DEFAULT_ALL``.

  The trade-off between tickless operation and the kernel-to-userspace
  transition latency is described in the ``CONFIG_NO_HZ`` /
  ``CONFIG_NO_HZ_FULL`` section in
  Documentation/core-api/real-time/kernel-configuration.rst.

``CONFIG_NO_HZ`` and ``CONFIG_NO_HZ_FULL`` in
Documentation/core-api/real-time/kernel-configuration.rst control the
build-time support for these parameters.

.. _real_time_rcu_offload:

RCU callback offloading
=======================

``CONFIG_RCU_NOCB_CPU`` in
Documentation/core-api/real-time/kernel-configuration.rst enables support
for offloading RCU callback invocation from selected CPUs to per-CPU
``rcuo`` kthreads.  The offload is selected with ``rcu_nocbs=``, implied
by ``nohz_full=``, or enabled for all CPUs by
``CONFIG_RCU_NOCB_CPU_DEFAULT_ALL`` when neither parameter is given.

``rcu_nocbs[=cpu-list]``
  Offload RCU callback invocation from the listed CPUs to the
  corresponding ``rcuo`` kthread, which can run on a housekeeping CPU.
  This reduces callback-processing jitter on the CPU that enqueued them.
  On a non-real-time kernel this also moves invocation out of softirq
  context; with PREEMPT_RT, callbacks already run in kthread context
  because ``rcutree.use_softirq`` is false, and the offload only changes
  where they run.  If the parameter is given without a CPU list, no CPU
  is offloaded at boot; the mode can still be toggled at runtime through
  cpusets.  The parameter takes precedence over
  ``CONFIG_RCU_NOCB_CPU_DEFAULT_ALL``.

``rcu_nocb_poll``
  Make the ``rcuo`` kthreads poll for callbacks instead of requiring the
  offloaded CPUs to wake them.  This improves the real-time response at
  the cost of higher power consumption, because the kthreads wake up
  periodically to do the polling.  Consider this option only when wakeup
  latency matters more than power.

.. _real_time_irq_affinity:

Interrupt affinity
==================

``irqaffinity=``
  Format: ``<cpu-list>``.  Sets the default affinity mask for
  interrupts that do not have an explicit affinity, steering them to
  the housekeeping CPUs.  Managed interrupts are not affected by this
  setting and cannot be redirected through ``/proc/irq/*``.  Verify
  the resulting placement in ``/proc/interrupts``.  See
  Documentation/core-api/irq/managed_irq.rst.
