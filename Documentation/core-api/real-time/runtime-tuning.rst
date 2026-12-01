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

The notes below cover CPU idle state limits, EFI runtime services, and
RCU callback offloading.  CPU isolation and interrupt affinity are
documented in Documentation/admin-guide/cpu-isolation.rst; this guide
links to that document instead of duplicating its content.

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

CPU isolation and the parameters that control it, including
``isolcpus=``, ``nohz_full=``, and ``irqaffinity=``, are documented in
Documentation/admin-guide/cpu-isolation.rst.  That guide covers the
housekeeping model, managed interrupts, and the limitations of CPU
isolation; use it together with the build-time options in
Documentation/core-api/real-time/kernel-configuration.rst.

For example, on a four-CPU system, a common PREEMPT_RT setup is to use
CPU 0 for housekeeping and CPUs 1-3 for latency-sensitive tasks::

  isolcpus=1-3 rcu_nocbs=1-3 irqaffinity=0

This is only a starting point; the CPU isolation documentation explains
the full model and its limitations.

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
  offloaded CPUs to wake them.  This removes the wakeup from ``call_rcu()``
  when the callback list was empty, shortening the time spent in its
  IRQ-disabled critical section; the benefit is likely small except on
  small systems.  However, the kthreads poll every jiffy, so callback and
  grace-period processing can be delayed by up to one jiffy, and polling
  also increases power consumption.
