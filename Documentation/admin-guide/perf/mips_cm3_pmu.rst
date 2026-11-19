.. SPDX-License-Identifier: GPL-2.0

=================================================================
MIPS Coherence Manager 3 (CM3) Performance Monitoring Unit (PMU)
=================================================================

The Coherence Manager 3 (CM3) of the MIPS I6500 multiprocessing system is
the point where the requests of all cores, I/O coherence units (IOCU) and
the hardware prefetcher are serialized before reaching the shared L2 cache
and the memory interface. The CM3 implements a small set of performance
counters which observe this traffic:

- two programmable 32-bit event counters, and
- one 32-bit cycle counter clocked at the CM3 clock.

The counters live in the global debug block of the CM Global Configuration
Registers (``GCR_DB_PC_*``), are shared by all CPUs of the cluster, and count
regardless of which CPU, privilege level or task generated the traffic. They
are exposed by the ``mips_cm3_pmu`` driver (``CONFIG_MIPS_CM3_PMU``, built-in
or as the ``mips_cm3_pmu`` module) as uncore PMUs.

Clusters
========

A multi-cluster system has one CM3, and so one set of counters, per
cluster. The number of clusters is read from ``GCR_CONFIG`` and the driver
registers one PMU per cluster, named after the cluster number::

  /sys/bus/event_source/devices/mips_cm3_pmu_0/
  /sys/bus/event_source/devices/mips_cm3_pmu_1/

A single-cluster system only has ``mips_cm3_pmu_0``. Each PMU counts the
traffic of its own cluster: a request from a core in cluster 1 to the memory
interface of cluster 1 is seen by ``mips_cm3_pmu_1`` only.

A cluster does not need CPUs for its CM to be busy: its L2 cache and memory
interface may serve I/O devices behind its IOCUs while its cores are absent,
offline or powered down. The counters of any cluster are therefore reached
through the GCR redirect block from whichever CPU runs the PMU, which can be
in any cluster. What is needed is that the CM of the counted cluster is
powered: the driver checks the CM power sequencer state in the Cluster Power
Controller (``CPC_STAT_CONF`` of the CM "core") when an event is opened and
fails with ``-ENODEV`` if the cluster is powered down. The PMU of the
cluster the CPUs run in is always usable.

A cluster that Linux booted powers down with the last of its cores, as the
kernel leaves ``CPC_PWRUP_CTL.CM_PWRUP`` clear once the cluster is up. When
the last online CPU of such a cluster is taken down, its PMU is paused: the
counts of its events are harvested, the events keep their state but stop
counting, and opening new events on the PMU fails with ``-ENODEV``. The PMU
resumes, its running events counting again from where they stood, when a
CPU of the cluster comes back online. A cluster whose CM is kept powered
(``CM_PWRUP`` set) is not paused and keeps counting without CPUs.

Because the counters are shared, events are system wide only. Sampling
(``perf record``), attaching to a task, and the ``exclude_*`` attributes are
not supported; ``perf stat -a`` is the intended interface. The ``cpumask``
attribute names the single CPU on which the counters are programmed and
read; it migrates to another online CPU when that one goes offline::

  $ cat /sys/bus/event_source/devices/mips_cm3_pmu_1/cpumask
  0

Counter overflow
================

The CM3 raises its ``so_cm_perf_cnt_int`` output when a counter reaches
0xFFFFFFFF. Whether that output reaches an interrupt controller input is a
decision of the SoC integrator. If the ``coherency-manager`` device tree node
carries an ``interrupts`` property, the driver uses it to extend the counters
to 64 bits. Otherwise the driver polls the counters every 250 ms, which is
well below the time the fastest event needs to wrap a 32-bit counter. Either
way, the values reported by perf are 64-bit.

The interrupt can only serve the cluster the CPUs live in, and only when
they all live in that one cluster. Every cluster's CM drives its own
interrupt output into its own GIC, and a GIC shared interrupt is routed to
the cluster of its affinity CPU, so a single ``interrupts`` entry cannot
serve several clusters at once. The PMUs of all other clusters, and all PMUs
when CPUs are spread over several clusters, are polled.

The mode chosen is printed at probe time, or the fact that the cluster was
powered down when the driver probed; the counters are then initialized when
the first event is opened::

  mips_cm3_pmu coherency-manager: mips_cm3_pmu_0: 2 counters + cycles, polled
  mips_cm3_pmu coherency-manager: mips_cm3_pmu_1: cluster powered down

Event encoding
==============

An event is described by two fields, documented in the ``format`` directory::

  $ cat /sys/bus/event_source/devices/mips_cm3_pmu_0/format/event
  config:0-8
  $ cat /sys/bus/event_source/devices/mips_cm3_pmu_0/format/qual
  config1:0-63

``event`` selects the event number written to ``GCR_DB_PC_EVENT``. The
value ``0x100`` is a pseudo event selecting the cycle counter.

``qual`` is the 64-bit qualifier written to ``GCR_DB_PC_QUALn``. It refines
the event: the qualifier is split into groups of bits, each group covering
one attribute of a request (originating port, command, cacheability, L2
state, ...). A request is counted when, in **every** group, the bit
matching its attribute is set. Setting several bits of a group ORs the
alternatives; setting all bits of a group makes it a "don't care". A ``qual``
of 0 (or omitting it) selects a per-event default that counts every
occurrence of the event.

Event numbers
-------------

===========  ==========================  ======================================
Event        Name                        Description
===========  ==========================  ======================================
0x01         CM requests                 Requests serialized by the coherence
                                         manager (qualifier: Table 1)
0x02         I/O traffic requests        Requests received by an IOCU
                                         (qualifier: Table 2)
0x03         Memory interface requests   Requests issued on the memory
                                         interface (qualifier: Table 3)
0x07         MEM AXI utilization         Cycles on the memory AXI/ACE bus
                                         (qualifier: Table 4)
0x08 - 0x0f  IOCU0-7 AXI utilization     Cycles on the AXI bus of IOCU
                                         (event - 0x08) (qualifier: Table 4)
0x11         PDTrace dropped messages    Messages dropped by CM PDTrace
                                         (qualifier: Table 5)
0x12         PDTrace overflow cycles     Cycles spent in CM PDTrace overflow
0x100        cycles                      CM3 cycle counter (pseudo event)
===========  ==========================  ======================================

Table 1: Coherence Manager Requests qualifier (event 0x01)
----------------------------------------------------------

======  ===========  ===================================================
Bits    Group        Values (one bit each, LSB first)
======  ===========  ===================================================
9:0     Port         Input port 0..7, prefetcher (8), intervention (9).
                     Ports are numbered cores first, then IOCUs.
13:10   Thread       Thread 0..3
15:14   Target       Memory, register bus (GCR, GIC, CPC, ...)
39:16   Command      Legacy read, legacy write, CohReadOwn,
                     CohReadShare, CohReadDiscard, CohEvict,
                     CohUpgrade, CohUpgradeSC, CohWriteBack,
                     CohWriteInvalidate, CohReadDiscardAllocate,
                     prefetch own, prefetch share, prefetch write
                     invalidate, GetToOwn, Tag_Err, RegRead,
                     RegWrite, Sync, L1I cacheop, L1D cacheop,
                     L2 cacheop, L3 cacheop, other
42:40   CCA          Uncached, uncached accelerated, other
44:43   Size         Less than a line, one line
47:45   L1 state     Invalid, shared, exclusive/modified
51:48   L2 state     Invalid, shared, exclusive, modified
53:52   L2 locked    Not locked, locked
56:54   Eviction     None, L2 and L1 eviction, L2 eviction only
58:57   Bank         L2 bank 0, bank 1
60:59   Scheduler    Scheduler 0, scheduler 1
63:61   Reserved     Must be set
======  ===========  ===================================================

Default: all bits set.

Table 2: I/O Traffic Requests qualifier (event 0x02)
----------------------------------------------------

======  ===============  ===============================================
Bits    Group            Values
======  ===============  ===============================================
2:0     IOCU number      Encoded 0..7 (a value, not a mask)
7:3     Direction/CCA    Uncached read, coherent read with allocate,
                         coherent read without allocate, uncached
                         write, coherent write
15:8    Size             1, 2, 4, 8, 16, 32, 64, 128 bytes per beat
24:16   Length           1, 2, 3-4, 5-8, 9-16, 17-32, 33-64, 65-128,
                         129-256 beats
26:25   Alignment        Aligned, misaligned
28:27   Prefetch         Not prefetch, prefetch
29      All device IDs   Set to ignore bits 35:30
35:30   Device ID        Encoded device ID
36      All txn IDs      Set to ignore bits 41:37
41:37   Transaction ID   Encoded transaction ID
======  ===============  ===============================================

Default: IOCU 0, every other group "don't care" (``0x3fffffffff8``).

Table 3: Memory Interface Requests qualifier (event 0x03)
---------------------------------------------------------

======  ===============  ===============================================
Bits    Group            Values
======  ===============  ===============================================
1:0     Direction        Read, write
9:2     Size             1, 2, 4, 8, 16, 32, 64, 128 bytes per beat
17:10   Length           0..7 beats
21:18   Cacheability     Uncached, uncached accelerated, cacheable read
                         discard, cacheable not read discard
29:22   Source           Input port 0..7
35:32   Thread           Thread 0..3
37:36   Code/data        Data, code
39:38   Prefetch         Not prefetch, prefetch
40      All guest IDs    Set to ignore bits 45:41
45:41   Guest ID         Encoded guest ID
======  ===============  ===============================================

Default: all groups "don't care" (``0x3fffffffffff``).

Table 4: AXI Bus Utilization qualifier (events 0x07 - 0x0f)
-----------------------------------------------------------

These events count cycles, qualified by the state of the handshake signals
of one AXI channel.

======  ===============  ===============================================
Bits    Group            Values
======  ===============  ===============================================
0       Not valid        Count cycles where xVALID is deasserted
1       Valid            Count cycles where xVALID is asserted
2       Not ready        Count cycles where xREADY is deasserted
3       Ready            Count cycles where xREADY is asserted
6:4     Channel          Encoded: 0 AR, 1 AW, 2 W, 3 R, 4 B
======  ===============  ===============================================

Setting both ``valid`` and ``ready`` counts completed transfers. Default:
transfers on the AR channel (``0xa``).

Table 5: CM PDTrace Dropped Messages qualifier (event 0x11)
-----------------------------------------------------------

======  ===============  ===============================================
Bits    Group            Values
======  ===============  ===============================================
5:0     Trace port       ubrh, prsh, tmh0, tmh0_mulp, tmh1, tmh1_mulp
7:6     Trace type       Request, response
======  ===============  ===============================================

Default: all bits set.

Named events
============

The ``events`` directory provides ready-made event/qualifier pairs for the
most useful combinations::

  $ perf list mips_cm3_pmu_0

  mips_cm3_pmu_0/cm_requests/                          [Kernel PMU event]
  mips_cm3_pmu_0/cm_requests_coh_writeback/            [Kernel PMU event]
  mips_cm3_pmu_0/cm_requests_l2_hit/                   [Kernel PMU event]
  mips_cm3_pmu_0/cm_requests_l2_miss/                  [Kernel PMU event]
  mips_cm3_pmu_0/cm_requests_legacy_read/              [Kernel PMU event]
  mips_cm3_pmu_0/cm_requests_legacy_write/             [Kernel PMU event]
  mips_cm3_pmu_0/cm_requests_mem/                      [Kernel PMU event]
  mips_cm3_pmu_0/cm_requests_regbus/                   [Kernel PMU event]
  mips_cm3_pmu_0/cycles/                               [Kernel PMU event]
  mips_cm3_pmu_0/iocu0_requests/                       [Kernel PMU event]
  mips_cm3_pmu_0/mem_axi_ar/                           [Kernel PMU event]
  mips_cm3_pmu_0/mem_axi_aw/                           [Kernel PMU event]
  mips_cm3_pmu_0/mem_axi_b/                            [Kernel PMU event]
  mips_cm3_pmu_0/mem_axi_r/                            [Kernel PMU event]
  mips_cm3_pmu_0/mem_axi_w/                            [Kernel PMU event]
  mips_cm3_pmu_0/mem_reads/                            [Kernel PMU event]
  mips_cm3_pmu_0/mem_requests/                         [Kernel PMU event]
  mips_cm3_pmu_0/mem_writes/                           [Kernel PMU event]
  mips_cm3_pmu_0/pdtrace_dropped/                      [Kernel PMU event]
  mips_cm3_pmu_0/pdtrace_overflow_cycles/              [Kernel PMU event]

==============================  =============================================
Name                            Counts
==============================  =============================================
cycles                          CM3 clock cycles
cm_requests                     Every request serialized by the CM
cm_requests_mem                 Requests targeting memory
cm_requests_regbus              Requests targeting the register bus
cm_requests_legacy_read         Non-coherent reads, including code fetches
cm_requests_legacy_write        Non-coherent writes
cm_requests_coh_writeback       Coherent write backs
cm_requests_l2_hit              Memory requests whose line is present in L2
cm_requests_l2_miss             Memory requests whose line is not in L2
iocu0_requests                  Requests received by IOCU 0
mem_requests                    Requests issued on the memory interface
mem_reads                       Memory interface reads
mem_writes                      Memory interface writes
mem_axi_ar/aw/w/r/b             Completed transfers on the given channel
                                of the memory AXI bus
pdtrace_dropped                 Messages dropped by CM PDTrace
pdtrace_overflow_cycles         Cycles spent in CM PDTrace overflow
==============================  =============================================

The named events are plain ``event=...,qual=...`` strings, so they serve as
templates: read one from sysfs and clear the bits of the group you want to
narrow down.

Examples
========

Count all CM requests and the share coming from port 1 (core 1), together
with cycles, for one second::

  $ perf stat -a -e mips_cm3_pmu_0/cycles/ \
                 -e mips_cm3_pmu_0/cm_requests/ \
                 -e mips_cm3_pmu_0/event=0x1,qual=0xfffffffffffffc02/ \
                 sleep 1

The second qualifier is the ``cm_requests`` default with the Port group
(bits 9:0) reduced to bit 1.

L2 hit rate of memory requests::

  $ perf stat -a -e mips_cm3_pmu_0/cm_requests_l2_hit/ \
                 -e mips_cm3_pmu_0/cm_requests_l2_miss/ sleep 1

Utilization of the memory read data channel: cycles with a transfer versus
cycles where the CM waits for data (valid deasserted)::

  $ perf stat -a -e mips_cm3_pmu_0/cycles/ \
                 -e mips_cm3_pmu_0/mem_axi_r/ \
                 -e mips_cm3_pmu_0/event=0x7,qual=0x3d/ sleep 1

Requests received by IOCU 1 (IOCU number is an encoded value in bits 2:0)::

  $ perf stat -a -e mips_cm3_pmu_0/event=0x2,qual=0x3fffffffff9/ sleep 1

Memory interface traffic of every cluster of a two-cluster system::

  $ perf stat -a -e mips_cm3_pmu_0/mem_requests/ \
                 -e mips_cm3_pmu_1/mem_requests/ sleep 1

Only two programmable counters exist; a group requesting more than two
non-cycle events, or more than one ``cycles`` event, is rejected with
``-EINVAL``.

Device tree
===========

The driver binds to the ``coherency-manager`` node (``mti,mips-cm`` or
``mobileye,eyeq6-cm``) and uses the GCR base address already discovered by
the kernel from the ``CMGCRBase`` register. An ``interrupts`` property on
that node, when the SoC routes ``so_cm_perf_cnt_int`` to an interrupt
controller, enables interrupt-driven overflow handling::

  coherency-manager {
      compatible = "mobileye,eyeq6-cm";
      interrupt-parent = <&gic>;
      interrupts = <GIC_SHARED 42 IRQ_TYPE_LEVEL_HIGH>;
  };
