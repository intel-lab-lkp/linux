.. SPDX-License-Identifier: GPL-2.0

========================
RISC-V TLB Flush Tracing
========================

Overview
========

The RISC-V Linux kernel provides the
``riscv_tlb:riscv_tlb_flush_request`` trace event to observe TLB
invalidation requests at the architecture-specific implementation.
The event records the virtual address range, stride, ASID, target CPU
mask, and derived request scope.

This information can help correlate TLB invalidation requests with
memory management, scheduler, IPI, and firmware activity. The event
reports the request before dispatch; it does not identify the mechanism
used to carry it out or confirm that a particular hart invalidated its
TLB. In particular, it does not distinguish SBI RFENCE from Linux
cross-CPU coordination.

Event fields
============

``start``
    Starting virtual address supplied with the invalidation request.
    It is not a meaningful range boundary for a full global flush.
    Requests involving kernel mappings may contain kernel virtual
    addresses.

``size``
    Size of the requested range in bytes. ``FLUSH_TLB_MAX_SIZE``
    denotes a full-range invalidation.

``stride``
    Invalidation granularity supplied to the RISC-V implementation.
    It may be zero for a full global flush.

``asid``
    Address-space identifier, or ``FLUSH_TLB_NO_ASID`` when no ASID
    is specified. ASIDs can be reused and must not be treated as
    persistent identifiers of address spaces.

``has_mm``
    Whether the request is associated with an ``mm_struct``.

``target_cpus``
    CPU mask associated with the request. For an mm-associated
    request, it reflects the relevant address-space CPU mask.
    For batched invalidations, it reflects the accumulated batch
    CPU mask. For global and kernel-range flushes, it reflects
    the online CPU mask. It does not prove which CPUs or harts
    actually performed an invalidation.

``target_mask_weight``
    Number of CPUs in the recorded ``target_cpus`` bitmap.

``scope``
    Derived invalidation scope:

    * ``single``: a range no larger than one stride.
    * ``range``: a range larger than one stride.
    * ``address-space``: a full-range request with an associated
      ``mm_struct``.
    * ``all``: a full-range request without an associated
      ``mm_struct``. It does not necessarily target all online CPUs.

Using the event
===============

The event is available through tracefs when kernel event tracing is
configured. The commands below assume tracefs is mounted at
``/sys/kernel/tracing`` and are run with sufficient privileges.

Inspect the available event fields::

    # cat /sys/kernel/tracing/events/riscv_tlb/riscv_tlb_flush_request/format

To record requests, clear the current trace buffer and enable the event::

    # cd /sys/kernel/tracing
    # echo > trace
    # echo 1 > events/riscv_tlb/riscv_tlb_flush_request/enable

Run a workload that changes memory mappings or permissions, for example
one using ``munmap()`` or ``mprotect()``. Then disable the event and
read the buffer::

    # echo 0 > events/riscv_tlb/riscv_tlb_flush_request/enable
    # cat trace

``trace_pipe`` can be used instead of ``trace`` to consume events as
they occur. Clearing ``trace`` affects the current tracing instance;
avoid doing so while another tracing session is using it.

Example output
==============

The following lines were captured in separate QEMU ``virt`` test runs.
Addresses, ASIDs, CPU masks, and timestamps depend on the workload and
system configuration::

    tlb_workload-ri-290 [000] ...5. 748.436198: riscv_tlb_flush_request: start=0xfffffffffff000 size=0x1000 stride=0x1000 asid=0x158 has_mm=1 target_mask_weight=1 target_cpus=00000000,00000001 scope=single
    tlb_workload-ri-290 [000] ...1. 748.580051: riscv_tlb_flush_request: start=0x7fff891e2000 size=0x20000 stride=0x1000 asid=0x158 has_mm=1 target_mask_weight=2 target_cpus=00000000,00000003 scope=range
    tlb_scope_all-r-309 [000] ...1. 986.214468: riscv_tlb_flush_request: start=0 size=0xffffffffffffffff stride=0x1000 asid=0xffffffffffffffff has_mm=0 target_mask_weight=3 target_cpus=0-2 scope=all

The first request covers one 4 KiB stride. The second covers a 128 KiB
range and records two target CPUs (mask ``0x3``). The last is an
mm-independent full-range request; its target mask includes CPUs 0-2.
The different CPU-mask representations reflect tracing output options.

Userspace tools
---------------

The event may also be recorded with the external ``trace-cmd`` tool::

    # trace-cmd record -e riscv_tlb:riscv_tlb_flush_request ./workload
    # trace-cmd report

It is also accessible to perf and other tools supporting kernel trace
events, subject to access permissions. For general tracefs usage and
event filtering, see ``Documentation/trace/events.rst``.

Limitations
===========

This event describes a Linux TLB invalidation request, not hardware TLB
state, the execution path within firmware, or completion of remote
invalidation operations.

The recorded CPU mask and its weight agree, but copying a concurrently
changing mask does not provide an atomic snapshot of all CPU or
address-space state.

Since the event can contain kernel virtual addresses, access to its
trace data must be appropriately restricted. Perf access permissions
also apply to counting-only use of this event.
