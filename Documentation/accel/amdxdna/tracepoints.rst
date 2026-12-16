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
  scheduler's ``finished``-fence identity of the job.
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

The phases are emitted in the following order under normal
operation. Note three non-obvious details:

- ``job run`` is emitted at the entry of the scheduler run
  callback, before the command is submitted to firmware.
- The phases run in different execution contexts: the submit-side
  phases (``job received``, ``job pushed``, ``job run``, ``sent to
  device``) on the submitting task and the scheduler worker, and
  the completion phases (``signaling fence``, ``job free``, ``job
  release``) in the mailbox receive and scheduler free-job
  workqueues. Events from
  different CPUs are not globally ordered against each other; a
  fast completion can trace ``signaling fence`` before ``sent to
  device`` of the same job.
- Early error returns at the top of the run callback emit ``job
  run`` without ``sent to device``; a failed submission emits
  ``sent to device`` but never ``signaling fence``.

The phases themselves:

- ``job received`` - ioctl entry (``amdxdna_debug_point``;
  ``amdxdna_ctx.c``). The event *name* is the submitting task's
  ``comm`` and the number is the ioctl request type
  (``args->type``; e.g. 0 for AMDXDNA_CMD_SUBMIT_EXEC_BUF).
- ``job pushed`` - emitted after the job has been handed to the DRM
  scheduler, at the end of the submit ioctl
  (``amdxdna_debug_point``; ``amdxdna_ctx.c``). Because the
  scheduler worker can start the job before the submit ioctl
  returns, ``job run`` may be traced before ``job pushed``.
- ``job run`` - entry of the driver's ``run_job`` callback
  (``xdna_job``; ``aie2_ctx.c``).
- ``sent to device`` - at the end of the run callback, after the
  submission attempt (``xdna_job``; ``aie2_ctx.c``). The event is
  emitted even when the submission failed; only the two early
  error returns at the top of the callback (no mailbox channel,
  dead ``mm``) skip it.
- ``signaling fence`` - job completion, immediately before the
  driver's hardware fence is signaled (``xdna_job``;
  ``aie2_ctx.c``). Note the distinction: the fence that gets
  signaled here is the driver's own ``job->fence``; the fence
  identity carried by ``xdna_job`` events is the DRM scheduler's
  ``finished`` fence (see "Job pairing contract" below). The
  scheduler signals its ``finished`` fence separately via its own
  completion path.
- ``job free`` - start of the scheduler ``free_job`` callback
  (``xdna_job``; ``aie2_ctx.c``).
- ``job release`` - final release of the job object, when its last
  reference drops (``amdxdna_debug_point``; ``amdxdna_ctx.c``).

One phase does not occur on AIE2 hardware and is listed for
completeness:

- ``job returned to user`` - emitted only in the wait-command ioctl
  path, and only when ``ops->cmd_wait`` is implemented
  (``amdxdna_ctx.c``). ``aie2_ops`` implements ``cmd_submit`` but
  leaves ``cmd_wait`` unset, so ``job returned to user`` events do
  not occur on AIE2 devices. On AIE4 VF devices (``aie4_vf_ops``, which
  implements ``cmd_wait`` without ``cmd_submit``), both ``job
  received`` (traced at submit-ioctl entry, before the command
  type check) and ``job returned to user`` fire, but no ``xdna_job``
  events do; submission fails with ``-EOPNOTSUPP``.

In ``xdna_job`` events, ``op`` is ``DEFAULT_IO`` for normal
userspace execbuf jobs (their ``drv_cmd`` is NULL); it carries a
driver command opcode only for driver-internal commands such as
debug-BO sync. ``job free`` always records ``DEFAULT_IO`` because
the command object may already have been freed at that point
(``aie2_ctx.c``). Specific opcode values are driver-private and
not documented here.

Job pairing contract
====================

``xdna_job`` events carry ``fence=(context:%llu, seqno:%llu)``. This
pair is the identity of the job and is the intended key for
reconstructing a job's lifecycle from a trace. The traced fence is
the DRM scheduler's ``finished`` fence for the job
(``s_fence->finished``; ``include/trace/events/amdxdna.h``). The
driver's hardware fence (``job->fence``) is signaled underneath it
by ``aie2_sched_notify`` and is not traced.

For reference, the DRM GPU scheduler allocates a context pair per
entity via ``dma_fence_context_alloc(2)`` and guarantees only that
``finished.context == scheduled.context + 1``
(``drivers/gpu/drm/scheduler/sched_fence.c``). No even/odd parity
is guaranteed by the allocator, and other kernel callers allocate
single contexts from the same global counter, so tools must not
classify events by context parity.

Consequently:

- ``(fence_context, fence_seqno)`` identifies a job among the jobs
  of its hardware context. Contexts are globally unique and never
  reused, but they do not disambiguate seqno reuse: all jobs of one
  entity share the entity's context, so a wrapped seqno collides
  with an old job of the same context (the scheduler's own live-
  fence comparison uses the signed half of the seqno space, which
  is a different mechanism from what a passive tracer sees).
- The seqno is an unsigned 32-bit counter scoped to one scheduler
  entity; exact reuse requires 2^32 jobs on a single hardware
  context. This is theoretical - it requires an extraordinary job
  volume on one context.
- Distinguish the two sequence numbers in ``xdna_job`` lines:
  ``seq#`` is the job's sequence (``job->seq``), ``seqno`` is the
  finished-fence seqno of the same job. They advance together
  under the hardware context's I/O lock with an offset of one
  (``fence_seqno == job->seq + 1``); joining ``job pushed`` or
  ``job release`` numbers against ``seqno`` silently mis-joins
  each job to its predecessor's events.
- Grouping ``xdna_job`` events on the pair and ordering by
  timestamp reconstructs the device-side lifecycle (``job run``
  through ``job free``). The ``amdxdna_debug_point`` phases carry
  no fence identity; their keys are:

  - ``job received``: name = submitting task's ``comm``, number =
    ioctl request type. Not joinable to a job by itself.
  - ``job pushed``: name = hwctx name, number = job sequence
    (``job->seq``, printed as ``seq#`` in ``xdna_job`` lines).
    Joinable.
  - ``job release``: name = hwctx name, number = job sequence.
    Joinable.
  - ``job returned to user``: name = the *waiting* task's ``comm``
    (the caller of the wait-command ioctl, not necessarily the
    submitter), number = the 64-bit command index passed by
    userspace, which is not a fence seqno. The event is emitted
    after ``cmd_wait`` returns, whether or not the wait succeeded
    (it is skipped only when the hardware-context handle is
    invalid).

  The ``signaling fence`` event marks completion; its trace
  timestamp is the job's completion time.

Mailbox tracepoints
===================

Firmware commands travel a mailbox channel managed by the driver:

- ``mbox_irq_handle`` - mailbox IRQ received.
- ``mbox_rx_worker`` - receive worker processing messages.
- ``mbox_set_head`` / ``mbox_set_tail`` - ring-buffer head/tail
  updates on a channel.

The mailbox events all carry the constant mailbox name
``xdna_mailbox``. ``mbox_set_head``/``mbox_set_tail`` render as
``xdna_mailbox.<irq> id 0x... opcode 0x...`` where ``<irq>`` is
the MSI-X IRQ number of the channel passed as an 8-bit field, so
IRQ numbers >= 256 wrap modulo 256 in these two events (the IRQ
number itself is not truncated in ``mbox_irq_handle`` and
``mbox_rx_worker``, which carry it as a full integer). These
events are useful for correlating command submission with firmware
activity, e.g. when a job stays unusually long between ``job run``
and ``signaling fence``.

Example
=======

The following is a synthetic, abbreviated example - a job of a
client with PID 1234 (one of that client's hardware contexts),
request type 0
(AMDXDNA_CMD_SUBMIT_EXEC_BUF). ``job returned to user`` never
occurs on AIE2 hardware and is omitted::

        amdxdna_debug_point:    lemond:0 job received
        amdxdna_debug_point:    hwctx.1234.0:42 job pushed
        xdna_job: fence=(context:101, seqno:43), hwctx.1234.0 seq#:42 job run, op=0
        xdna_job: fence=(context:101, seqno:43), hwctx.1234.0 seq#:42 sent to device, op=0
        xdna_job: fence=(context:101, seqno:43), hwctx.1234.0 seq#:42 signaling fence, op=0
        xdna_job: fence=(context:101, seqno:43), hwctx.1234.0 seq#:42 job free, op=0
        amdxdna_debug_point:    hwctx.1234.0:42 job release

Note the ``job received`` marker is attributed to the submitting
task's ``comm`` (here ``lemond``) and carries the ioctl request
type, while all later events carry the hardware-context name. The
traced context is the scheduler's ``finished`` fence context for
the job; the driver's hardware fence and the scheduler's
``scheduled`` fence are not traced.
