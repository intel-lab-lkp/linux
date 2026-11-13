.. SPDX-License-Identifier: GPL-2.0-only

SB1 performance counters
========================

The SB1 CPU PMU on SB1250-family systems is supported by
``CONFIG_PERF_EVENTS`` and ``CONFIG_HW_PERF_EVENTS``.  The same implementation
supports SB1A CPUs and the BCM1480 interrupt controller.  Runtime validation
has been performed on a BCM1250 B2 Sentosa; SB1A/BCM1480 coverage is currently
limited to compile checks.

The implementation uses four CPU-local CP0 counters with 40 count bits
and overflow indication in bit 40, as described in the SB1 User's Manual,
September 2000, sections 11.2 and 11.3.  Freeze-on-overflow is disabled.
The CPU performance interrupt uses IP7, independently of the SiByte timer.
Counter initialization and interrupt masking follow CPU hotplug state.
IP7 is unmasked only while events are scheduled.  The otherwise unused CP0
Count/Compare timer also asserts IP7; its pending condition is cleared before
unmasking and when handling the shared interrupt.

When updating an existing build, rebuild the MIPS CPU interrupt-controller
object as well.  Adding the SiByte-specific ``irq.h`` changes the header
search result, which existing object dependencies may not detect.  A clean
build avoids retaining the old CPU interrupt base.

Events
------

The full historical OProfile SB1 event catalog is exposed under
``/sys/bus/event_source/devices/cpu/events/``.  Names are lowercase versions
of OProfile names, including its historical ``branch_misspredicts`` spelling.
The duplicate names for event IDs 0x0c and 0x15 have hexadecimal suffixes:
``dcache_read_miss_0c`` and ``read_rq_sent_to_abus_15``.  The two historical
names for 0x16 are both retained; these aliases do not resolve the catalog's
ambiguous descriptions.

Generic perf events are mapped as follows:

=================== ===== =============================================
Perf name           Event Meaning
=================== ===== =============================================
cycles              0x10  Elapsed cycles
instructions        0x00  Instructions surviving stage 7
branches            0x2c  Branch instructions surviving stage 4
branch-misses       0x2f  Branch mispredicts
=================== ===== =============================================

The instruction and branch events retain their pipeline-stage semantics;
they are not precise sampling events.  Generic cache events remain unmapped
because the historical descriptions are insufficient to establish a faithful
mapping.  All cache-related legacy events remain available by name and raw ID.

Raw event IDs 0x00 through 0x2f, except 0x0e, are accepted.  Counter 0 only
supports cycles; counters 1 through 3 support all catalog events.

Counter selection and mode filtering
------------------------------------

The ``counter`` format field selects a physical counter: 0 means automatic,
and values 1 through 4 select physical counters 0 through 3.  A non-cycle
event requesting physical counter 0 is rejected.  Automatic events may move
to another eligible counter when a fixed-counter event is added, preserving
their accumulated counts and sample periods.

Perf's ``:u`` and ``:k`` modifiers control user and kernel counting.
``exclude_exl=1`` additionally suppresses counting while Status.EXL is set;
``exclude_kernel_mode=1`` suppresses ordinary kernel mode while preserving
EXL counting.  These fields only remove modes permitted by perf's existing
exclusions, so they cannot enable kernel counting for a user-only event.
Together they provide OProfile's independent kernel/user/EXL controls.

For example, ``cpu/cycles,exclude_kernel_mode=1/:k`` counts only EXL,
whereas ``cpu/cycles,exclude_exl=1/:k`` counts kernel execution outside EXL.
A zero setting retains the default.  Unknown configuration bits, nonzero
config1/config2 and precise-IP requests are rejected.

Examples::

    perf stat -a -C 0 -e cycles -- sleep 5
    perf stat -a -C 1 -e cpu/event=0x10/ -- sleep 5
    perf stat -e instructions,branches,branch-misses -- ./workload
    perf stat -e cpu/issue_l0/ -- ./workload
    perf stat -e cpu/cycles,counter=4,exclude_exl=1/ -- ./workload
    perf record -a -e cycles -c 10000000 -g -- sleep 10

The last example uses a fixed sample period.  Begin with a large period to
avoid excessive interrupt load.  These interrupts are maskable, so sampling
cannot reliably attribute time spent with local interrupts disabled.
Use ``perf --no-pager report --stdio`` when collecting reports through a
serial shell.  On n32 userspace with 32-bit ``time_t``, a system date beyond
2038 can make file metadata operations fail and cause ``perf report`` to
exit without a useful diagnostic.  Correct the system date before recording.

Callchains
----------

Kernel callchains use the existing MIPS unwinder.  SB1 userspace callchains
use bounded, fault-tolerant scanning for standard MIPS function prologues,
as in the former OProfile implementation.  This supports o32, n32 and n64
stack slots and permits one leaf frame to use the sampled RA register.
The scanner checks at most 128 preceding instructions per frame and stops
on inaccessible memory or invalid frame data.  Nonstandard prologues,
dynamic stack adjustments and signal trampolines can truncate the chain.
No MIPS16 or microMIPS decoder is needed for SB1.

Validation
----------

The public core manual predates production silicon and leaves event IDs
unassigned.  OProfile supplies historical encodings and implementation
precedent, but runtime tests are needed to establish behavior on each CPU
revision.  In particular, verify the documented counter width and overflow
boundary rather than assuming a successful boot establishes correctness.

1. Boot with a serial console available.  Check for the SB1 PMU registration
   message, ``/sys/bus/event_source/devices/cpu/``, and kernel warnings.
   Record CPU and SoC revisions, kernel configuration and compiler version.
2. Run cycles counting separately on both CPUs.  Compare counts with elapsed
   time and a known clock frequency using a busy loop, then check user-only
   and kernel-only counting with suitable workloads.  Idle counts depend on
   the processor's wait behavior and are not a clock calibration reference.
3. Check overflow delivery on each CPU using a large fixed sampling period.
   Both CPU columns of the ``sb1-pmu`` line in ``/proc/interrupts`` should
   advance in the corresponding tests.  Inspect ``perf report`` for plausible
   kernel symbols and confirm that stopping perf stops PMU interrupts.
   Verify user callchains against known nested functions in all supported
   ABIs, including a task with an inaccessible saved-RA slot.
4. Exercise all counters with four cycles events in a group.  Exercise the
   restricted allocation with ``{cycles,r00,r08,r09}``.  Repeat with the
   cycle event last.  Three non-cycle events fit simultaneously; four must
   not be accepted as a simultaneously scheduled group.  Ungrouped events
   exceeding the available counters should multiplex.  Mix automatic and
   explicit counter requests in both orders, including a software group
   leader, and compare duplicate events after reassignment.
5. Repeat task-scoped counting and sampling with migration allowed and with
   CPU affinity fixed.  Compare totals with repeated controlled workloads.
   Check event deletion, rapid start/stop, overflow throttling, frequency-mode
   sampling, invalid attribute combinations, and concurrent perf sessions
   for warnings or interrupts left enabled.
6. Where CPU hotplug is supported, offline and online the secondary CPU with
   CPU-scoped and migrating task events.  Verify events are stopped before
   counters are reset and work again after the CPU returns.
7. Vary sampling periods and workload duration to exercise reloads and count
   continuity.  Use a sufficiently long busy run to cross the documented
   40-bit boundary for counting-only events.  Do not infer overflow correctness
   solely from short counts or successful sample collection.
8. Profile the iperf same-CPU and separate-CPU cases only after the basic
   counter and interrupt checks pass.  Compare throughput with profiling
   disabled to quantify measurement overhead.

References
----------

* SB1 core manual:
  https://ftpmirror.your.org/pub/misc/bitsavers/components/sibyte/SB-1_User_Manual_200009.pdf
* Historical OProfile event encodings:
  https://android.googlesource.com/platform/external/oprofile/+/b8927e3cf42594785896f4c8afe811f57ccb9fa1/events/mips/sb1/events
* Historical Linux OProfile SB1 CPU recognition:
  https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git/tree/arch/mips/oprofile/op_model_mipsxx.c?h=v4.19

The SoC's memory-mapped system performance counters are separate from the
CPU PMU and are not managed by this driver.
