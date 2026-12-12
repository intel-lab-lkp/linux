.. SPDX-License-Identifier: GPL-2.0-only

=========================
 amdxdna Tracepoints
=========================

The amdxdna driver exports tracepoints via the common ftrace
infrastructure. They are the driver's instrumentation for the NPU
command path: hardware-context (hwctx) job lifecycle and firmware
mailbox traffic. The events appear under
``/sys/kernel/tracing/events/amdxdna/`` and can be consumed with the
standard ftrace tooling (tracing_on, perf, trace-cmd).

Three families of events exist:

- ``amdxdna_debug_point`` - a generic string-valued marker
  (name, number, message).
- ``xdna_job`` - a structured per-job event carrying the DRM
  scheduler fence identity of the job.
- ``mbox_irq_handle``, ``mbox_rx_worker``, ``mbox_set_head``,
  ``mbox_set_tail`` - firmware mailbox activity.

Hardware context naming
=======================

The driver names each hardware context ``hwctx.<pid>.<fw_ctx_id>``,
where ``<pid>`` is the client process's PID and ``<fw_ctx_id>`` is
the firmware-assigned context id
(``amdxdna_ctx.c``, hwctx->name allocation). Job events therefore
carry process attribution in the event name itself, which allows
per-process analysis when several clients share the NPU.

Job lifecycle
=============

A single job passes through the following phases, emitted in order:

- ``job received`` - ioctl entry (``amdxdna_debug_point``;
  ``amdxdna_ctx.c``). The event *name* is the submitting task's
  ``comm``.
- ``job pushed`` - sequence number assigned, job submitted to the
  DRM scheduler (``amdxdna_debug_point``; ``amdxdna_ctx.c``).
- ``sent to device`` - scheduler run callback, command submitted to
  firmware (``xdna_job``; ``aie2_ctx.c``).
- ``job run`` - start of the driver's ``run_job`` callback
  (``xdna_job``; ``aie2_ctx.c``).
- ``signaling fence`` - job completion, immediately before the
  scheduler finished fence is signaled (``xdna_job``; ``aie2_ctx.c``).
- ``job returned to user`` - ioctl completion path
  (``amdxdna_debug_point``; ``amdxdna_ctx.c``).
- ``job release`` - job object release (``amdxdna_debug_point``;
  ``amdxdna_ctx.c``).
- ``job free`` - final free of the job (``xdna_job``; ``aie2_ctx.c``).

In ``xdna_job`` events, ``op`` is the driver command opcode for the
job (``job->drv_cmd->opcode``, or ``DEFAULT_IO`` when the job carries
no command; ``aie2_ctx.c``); specific values are
driver-private and not documented here.

Job pairing contract
====================

``xdna_job`` events carry ``fence=(context:%llu, seqno:%llu)``. This
pair is the identity of the job and is the intended key for
reconstructing a job's lifecycle from a trace.

The pair comes from the DRM GPU scheduler. When the scheduler entity
for a hardware context is initialized, it allocates a globally unique
pair of fence contexts via ``dma_fence_context_alloc(2)``
(``drivers/gpu/drm/scheduler/sched_entity.c``); the allocator
advances a global atomic counter, so contexts are never reused and
the ``scheduled`` fence of a job always carries the even context
while the ``finished`` fence carries the odd one. When a job is
armed, one sequence number is assigned per entity
(``drivers/gpu/drm/scheduler/sched_fence.c``) and written to both
fences; the ``scheduled`` fence uses the entity's even context and
the ``finished`` fence - the one amdxdna traces - uses the odd
context with the same seqno.

Consequently:

- ``(fence_context, fence_seqno)`` uniquely identifies a job for the
  lifetime of its scheduler entity; contexts are globally unique and
  never reused, subject to the seqno caveat below.
- Grouping ``xdna_job`` events on the pair and ordering by timestamp
  reconstructs the device-side lifecycle (``sent to device`` through
  ``job free``). The ``amdxdna_debug_point`` phases carry no fence
  identity; they are joined to the job via the hardware-context
  name and job sequence number. The ``signaling fence`` event marks
  completion: it is emitted immediately before the scheduler's
  finished fence is signaled, and its trace timestamp is the job's
  completion time.
- The seqno is a 32-bit counter scoped to one scheduler entity.
  With roughly two billion jobs on a single entity, seqno reuse
  becomes a practical concern; the fence context disambiguates.
  This is theoretical - it requires an extraordinary job volume on
  one hardware context.

Mailbox tracepoints
===================

Firmware commands travel a mailbox channel managed by the driver:

- ``mbox_irq_handle`` - mailbox IRQ received.
- ``mbox_rx_worker`` - receive worker processing messages.
- ``mbox_set_head`` / ``mbox_set_tail`` - ring-buffer head/tail
  updates on a channel.

The ``mbox_set_head``/``mbox_set_tail`` events carry the channel
name/id, message id, and firmware opcode. These events are useful
for correlating command submission with firmware activity, e.g.
when a job stays in the ``sent to device`` phase unusually long.

Example
=======

The following is a synthetic, abbreviated example - a job of a
client with PID 1234 (first hwctx of that client); the
``job returned to user`` and ``job release`` debug_point events are
omitted::

        amdxdna_debug_point:    lemond:6 job received
        amdxdna_debug_point:    hwctx.1234.0:42 job pushed
        xdna_job: fence=(context:101, seqno:1), hwctx.1234.0 seq#:42 sent to device, op=0
        xdna_job: fence=(context:101, seqno:1), hwctx.1234.0 seq#:42 job run, op=0
        xdna_job: fence=(context:101, seqno:1), hwctx.1234.0 seq#:42 signaling fence, op=0
        xdna_job: fence=(context:101, seqno:1), hwctx.1234.0 seq#:42 job free, op=0

Note the ``job received`` marker is attributed to the submitting
task's ``comm`` (here ``lemond``), while all later events carry the
hardware-context name. The traced context is the finished fence's
(odd); the corresponding scheduled fence of the same job lives on
even context 100 and is not traced.
