.. SPDX-License-Identifier: GPL-2.0

IOMMU I/O page fault response latency
=====================================

The event uses the existing IOMMU I/O page fault handling and event tracing
configuration; no additional configuration option is needed. For example,
``CONFIG_ARM_SMMU_V3_SVA`` selects the I/O page fault handling infrastructure
for ARM SMMUv3.

The ``iommu:iopf_latency`` event measures software response latency from
entry to ``iommu_report_device_fault()`` until the IOMMU driver's
``page_response()`` callback returns. Asynchronous group responses,
synchronous error responses, and pending groups completed with
``IOMMU_PAGE_RESP_INVALID`` by ``iopf_queue_remove_device()`` are covered.
It includes software queueing
and fault handling, but excludes time in hardware queues before reporting.
The meaning of callback completion depends on the driver; for ARM SMMUv3
it is after RESUME command submission returns, not after transaction
recovery. No additional command synchronization is issued.

For grouped requests, one sample measures the interval from reporting the
last fault in the group to responding to that group. Earlier partial
requests do not each receive a separate latency event when assembled into
a group. The address and PASID fields identify the last fault. A
synchronous error response instead identifies the fault being rejected.
For ARM SMMUv3 EVTQ stall faults, each reported event is marked as the last
fault of its group.

For example, with tracefs mounted at ``/sys/kernel/tracing``::

    echo 1 > /sys/kernel/tracing/events/iommu/iopf_latency/enable
    cat /sys/kernel/tracing/trace_pipe
    echo 0 > /sys/kernel/tracing/events/iommu/iopf_latency/enable

Each response records the device name, PASID and its validity, group ID
(stall tag on ARM SMMUv3), fault address, response code, and ``duration_ns``
in nanoseconds.
Response codes are
``IOMMU_PAGE_RESP_SUCCESS`` (0), ``IOMMU_PAGE_RESP_INVALID`` (1), and
``IOMMU_PAGE_RESP_FAILURE`` (2). The event does not report whether command
submission succeeded.

Timestamps are taken only while the tracepoint has an enabled consumer.
A response without a sampled start time produces no latency event. A
sampled request may span disabling and re-enabling the event, in which case
the full interval is reported if the tracepoint is enabled at response
time. Enable transitions are best effort with respect to concurrent faults.
Trace filters and ring buffer overruns can discard records as usual.

``tracing_on=0`` stops trace buffer recording but does not necessarily
disable the tracepoint. Other consumers, including perf and BPF, can also
keep it enabled. Events that never reach the response callback have no
completed interval to report.
