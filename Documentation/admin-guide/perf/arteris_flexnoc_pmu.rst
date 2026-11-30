.. SPDX-License-Identifier: GPL-2.0

=================================================
Arteris FlexNoC packet probe (perf) driver
=================================================

An Arteris FlexNoC interconnect consists of network interface units (NIUs),
switches, and optional observation hardware that monitors interconnect traffic.
A *packet probe* observes one or more probe points in the NoC datapath and,
when built with statistics collection, provides up to 32 statistics counters.
Each counter can be programmed at runtime to count a selected event: probe clock
cycles; idle, transfer, busy, or wait cycles on a probe port; packets or
payload bytes crossing a probe port; cycles above a QoS pressure threshold; or
an external event signal. Counters run freely while enabled and can be read
at any time. Two adjacent counters (even base, odd carry) can be chained to
form a counter of twice the width.

A SoC typically contains multiple FlexNoC instances. For each instance, the
driver scans the unit register range, identifies packet probes that have
statistics counters, and registers one ``perf`` PMU per probe. Events are
system-wide (uncore); per-task counting and sampling are not supported.

Discovery
---------

Hardware unit registers in a FlexNoC instance are laid out contiguously in
blocks of 128 to 1024 bytes within a single ``reg`` range. Every unit begins
with two identification registers: ``CoreId`` (unit type in bits ``7:0``) and
``RevisionId`` (FlexNoC release in bits ``31:8``). The driver scans the
``reg`` range in 128-byte steps and reads these registers. A block is
treated as a unit if its unit type is valid and its FlexNoC release matches
the first unit discovered in that NoC instance.

Packet probes (unit type 6) are then probed for statistics counters by
writing to counter control registers up to the next discovered unit or the
maximum unit size (1024 bytes). Probes without statistics counters do not get a
PMU. Other unit types are not registered as PMUs; in particular, a transaction
profiler (unit type 10) has no counters of its own and instead feeds
histogram bins as external event signals into a packet probe's counters once
configured separately.

Use ``dyndbg`` (``dev_dbg``) to inspect discovered units and probes::

  echo 'module arteris_flexnoc_pmu +p' > /sys/kernel/debug/dynamic_debug/control

Counter width and saturation
----------------------------

Counter width (8 to 32 bits) is a synthesis-time parameter that cannot be read
back from hardware. Set ``arteris,counter-bits`` in the Device Tree node if
the width differs from the default of 32 bits.

Counters have no overflow interrupt and do not wrap around; once a counter
reaches its maximum value (all ones, ``-1``), it saturates and stops
incrementing.

PMU naming and sysfs attributes
--------------------------------

Each registered PMU is named ``<prefix>_<n>``, where ``<n>`` is a 0-based
index of counter-capable probes within that FlexNoC instance (in ascending
address order), and ``<prefix>`` comes from the node's ``label`` property or
falls back to ``flexnoc_<address>``. Because PMU names share a single
namespace, each FlexNoC instance must use a distinct prefix (for example,
``flexnoc_ccti`` or ``flexnoc_interleaver`` on EyeQ6H, or ``flexnoc_ddr0``,
``flexnoc_west``, or ``flexnoc_east`` on EyeQ7H).

The ``perf`` tool strips a trailing ``_<n>`` suffix when matching PMU names on
the command line, so ``flexnoc_ddr0`` targets all probes on ``ddr0``, and
shell/perf wildcards such as ``flexnoc_ddr*`` can match multiple instances.

Each PMU exposes the following attributes under
``/sys/bus/event_source/devices/<pmu>/``::

  unit_offset   # byte offset of the probe unit within the NoC reg range
  identifier    # FlexNoC release and user ID ("arteris-flexnoc-<fid>-<uid>")
  num_counters  # number of statistics counters available on this probe
  counter_bits  # width in bits of each individual counter
  port_mask     # maximum valid port selector value for unchained/port events
  num_filters   # number of packet filters detected (0 to 4)
  cpumask       # single CPU designated to handle events for this PMU

Events
------

Events are configured via ``perf_event_attr.config``:

=========  ===========  ====================================================
Field      Bits         Meaning
=========  ===========  ====================================================
``event``  ``0-8``      Counter event source (see below)
``port``   ``16-23``    Probe port number (for port-scoped events)
``chain``  ``24``       Pair two counters for ``2 * counter_bits`` width
=========  ===========  ====================================================

Port numbering is defined by the NoC's FlexArtist topology; ``port_mask``
gives the highest selectable port value. Built-in symbolic events:

==========  ========  ======  ===============================================
Event       Value     Port    Counts
==========  ========  ======  ===============================================
``cycle``   ``0x01``  no      Probe clock cycles
``idle``    ``0x02``  yes     Cycles with no packet data on the port
``xfer``    ``0x03``  yes     Cycles with packet data transferred
``busy``    ``0x04``  yes     Cycles with data ready but receiver not ready
``wait``    ``0x05``  yes     Cycles a packet transfer is stalled/suspended
``pkt``     ``0x06``  yes     Packets transferred
``byte``    ``0x08``  yes     Payload bytes transferred (requires ``chain=1``)
``press0``  ``0x09``  yes     Cycles with QoS pressure level > 0
``press1``  ``0x0a``  yes     Cycles with QoS pressure level > 1
``press2``  ``0x0b``  yes     Cycles with QoS pressure level > 2
==========  ========  ======  ===============================================

Event sources ``0x20`` to ``0x11f`` count clock cycles while external event
signal ``event - 0x20`` (such as a transaction profiler bin) is asserted;
their meaning is specific to the NoC design. Filter-hit and byte-enable
sources (``0x0c`` to ``0x0f``, ``0x11``, ``0x13``, and ``0x14``) are not
supported directly.

Packet filters
--------------

When a probe includes packet filters (``num_filters`` > 0), the driver uses
filter 0 together with the filter lookup table (LUT) programmed to pass hits
from filter 0. Two additional events are exposed on filter-capable probes:
``filt_pkt`` (``0x07``, matching packets) and ``filt_byte`` (``0x12`` with
``chain=1``, payload bytes of matching packets). Any filter criterion left
unset is wildcarded so all packets match that criterion.

==============  ==================  =========================================
Field           Bits                Matches packets
==============  ==================  =========================================
``port``        ``config:16-23``    Observed at this trace port selector
``rd``          ``config:40``       Read transactions
``wr``          ``config:41``       Write transactions
``lock``        ``config:42``       Exclusive accesses and locked sequences
``urg``         ``config:43``       Urgency packets
``req``         ``config:44``       Request packets
``rsp``         ``config:45``       Response packets
``len_en``      ``config:52``       Length at most ``2^len`` bytes (when set)
``len``         ``config:48-51``    Power-of-two length exponent for ``len_en``
``addr_en``     ``config:62``       Within address window (when set)
``addr``        ``config1:0-63``    Base address of the window (target space)
``window``      ``config:56-61``    Window size as ``log2(bytes)``
``route_id``    ``config2:0-31``    Route ID value for masked comparison
``route_mask``  ``config2:32-63``   Bitmask applied to route ID comparison
==============  ==================  =========================================

Setting multiple opcode flags (``rd``, ``wr``, ``lock``, ``urg``) or status
flags (``req``, ``rsp``) matches any of the selected flags (logical OR).
Address windows are aligned down to ``2^window`` bytes. Route IDs, masks,
and address windows are determined by the NoC's FlexArtist configuration;
values exceeding hardware capabilities or out-of-range window/address
parameters are rejected with ``-EINVAL``.

Filter 0 and the trace port selector are shared across all events on a probe.
Concurrent filtered events (including within a group) must specify the same
filter configuration; an event requesting a different filter is deferred until
active conflicting events finish and ``perf`` rotates them in. Because filter
registers must only be modified while the probe is inactive, programming a
new filter when other events are already running briefly pauses the probe,
during which running counters may miss traffic.

Examples
--------

Count packets and payload bytes on port 1 of ``flexnoc_ddr0_0`` for 5
seconds::

  perf stat -a -e flexnoc_ddr0_0/pkt,port=1/ \
               -e flexnoc_ddr0_0/byte,port=1/ -- sleep 5

Measure cycle breakdown on port 0::

  perf stat -a -e flexnoc_ddr0_0/cycle/,flexnoc_ddr0_0/busy,port=0/,flexnoc_ddr0_0/idle,port=0/ \
            -- sleep 5

Sample packet counts across all probes matching ``flexnoc_ddr*``::

  perf stat -a -e 'flexnoc_ddr*/pkt,port=0/' -- sleep 5

Count filtered write packets and bytes up to 64 bytes (``2^6``) on trace
port 1::

  perf stat -a -e flexnoc_ddr0_0/filt_pkt,port=1,wr=1,len_en=1,len=6/ \
            -e flexnoc_ddr0_0/filt_byte,port=1,wr=1,len_en=1,len=6/ -- sleep 5

Each unchained event consumes 1 counter and each chained event consumes 2
counters. Event groups that require more counters than ``num_counters`` or
mix incompatible filters are rejected.

Hardware behavior and caveats
-----------------------------

The driver enables ``MainCtl.StatEn`` and ``CfgCtl.GlobalEn`` while events
are active and leaves counters running between reads. To reach
``CfgCtl.Active``, the driver configures counter sources first, sets
``StatEn`` (which clears all counters on the probe), sets ``GlobalEn``, and
waits for ``Active``. When the last event is removed, it clears ``GlobalEn``
first and then ``StatEn``. Individual events are started and stopped via their
counter's source register (``FLEXNOC_SRC_OFF`` freezes the counter while
preserving its count). Because individual counters cannot be cleared
independently, the driver snapshots the current counter value on start.

The driver programs filter 0 and ``FilterLUT`` (passing filter 0 hits) and
leaves other filters, trace units, and alarm logic untouched. Do not run
concurrent firmware or external tools that modify statistics counters or
periodic statistics dumps on the same probe, as counter state and values will
be corrupted.