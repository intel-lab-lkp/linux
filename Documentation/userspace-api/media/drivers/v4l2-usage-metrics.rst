.. SPDX-License-Identifier: GPL-2.0

.. _v4l2-usage-metrics:

==========================
V4L2 client usage metrics
==========================

V4L2 drivers can optionally expose per-file-descriptor usage metrics via
``/proc/<pid>/fdinfo/<fd>``. This is analogous to the DRM fdinfo mechanism
documented in Documentation/gpu/drm-usage-stats.rst, but uses the ``v4l2-``
key prefix for V4L2 devices.

The interface is generic to V4L2: any driver type (stateless or stateful
codecs, capture devices, ISPs, converters, ...) may implement it and provide
the metrics relevant to its hardware. This document defines a common set of
mandatory keys that identify the driver and the kind of device, plus per
driver-type sections describing additional keys.

The initial set of type-specific keys documented here targets stateless
(request API based) codec devices, both decoders and encoders. With
stateless codecs, the kernel driver explicitly submits each frame to the
hardware and receives a completion interrupt, providing a clean per-job
boundary that can be attributed to the submitting file descriptor. Other
device types (stateful codecs, capture devices, ISPs, ...) can be added
later with their own set of type-specific keys.

Implementation
==============

The V4L2 core provides the plumbing and always reports the mandatory keys.
Drivers call ``v4l2_fh_metrics_init()`` when opening a file handle to set
their ``v4l2-driver-type`` and enable per-core usage counters, and may
implement the ``show_fdinfo`` callback in ``struct v4l2_file_operations`` to
report additional keys. The core wires it into the kernel
``struct file_operations`` so that ``/proc/<pid>/fdinfo/<fd>`` output
includes the driver-provided keys.

File format specification
=========================

- File shall contain one key value pair per one line of text.
- Each key pair shall be formatted as ``<key>:\t<value>\n``.
- All standardised keys shall be prefixed with ``v4l2-``.
- Driver-specific keys shall be prefixed with ``driver_name-``.

Values use the following types:

- ``<uint>``: unsigned decimal integer of up to 64 bits, without sign.
- ``<valstr>``: string extending to the end of the line. It may contain
  spaces, but no tab or newline characters.

When a unit follows a value (``ns`` or ``Hz``), it is separated from the
value by a single space.

Mandatory keys
==============

The following keys are exposed for every V4L2 device file descriptor,
regardless of the device type. They are always provided by the V4L2 core.

- v4l2-driver: <valstr>

  String shall contain the name of the V4L2 driver.

- v4l2-driver-type: <valstr>

  String shall identify the type of V4L2 device exposed through this file
  descriptor. This key tells userspace which additional type-specific keys
  to expect. Standard values currently defined are ``stateless-decoder``
  and ``stateless-encoder``. Additional values will be defined as this
  interface is extended to other driver types. Drivers that do not report
  their device type use ``unknown``, and no type-specific keys are expected.

- v4l2-client-id: <uint>

  Unique value identifying the open file description this file descriptor
  refers to. Conceptually the value maps 1:1 to the in-kernel
  ``struct v4l2_fh`` instance. File descriptors sharing the same open file
  description (for example after ``dup()``, ``fork()`` or passing it over a
  UNIX socket with ``SCM_RIGHTS``) report the same value, while independent
  ``open()`` calls report different values.

  The value is globally unique across all V4L2 devices and is never reused.

  Userspace must use this key to avoid double accounting usage metrics: all
  file descriptors reporting the same ``v4l2-client-id`` refer to the same
  client, and their metrics must only be counted once.

Stateless codec keys
====================

The keys described in this section apply to file descriptors whose
``v4l2-driver-type`` is ``stateless-decoder`` or ``stateless-encoder``.

A stateless codec may be composed of one or more independent hardware
cores. Per-core metrics are reported using keys suffixed with a
``<core_id>`` identifier, so a single file descriptor can report metrics
for multiple cores.

``<core_id>`` must be a non-negative decimal integer (e.g. ``0``, ``1``,
``2``, ...). Strings or other non-numeric identifiers are not allowed, so
that userspace can reliably parse and enumerate cores.

Utilization keys
----------------

- v4l2-core-usage-time-<core_id>: <uint> ns

  Optional.

  Time in nanoseconds that the hardware core identified by ``<core_id>``
  spent busy processing work belonging to this file descriptor, cumulative
  since the file descriptor was created and monotonically increasing.

  Time is measured by the driver, typically from just before the hardware
  is started to just after the completion interrupt is handled, so it is
  slightly less precise than a hardware cycle counter but does not require
  any hardware support.

- v4l2-core-usage-cycles-<core_id>: <uint>

  Optional.

  Number of hardware clock cycles that the core identified by ``<core_id>``
  spent busy processing work belonging to this file descriptor, cumulative
  since the file descriptor was created and monotonically increasing.

  This is more precise than ``v4l2-core-usage-time-<core_id>`` but requires
  the hardware to expose a cycle counter. Cycles must be counted on the main
  clock of the core, as reported by ``v4l2-maxfreq-<core_id>``.

  Together with ``v4l2-maxfreq-<core_id>``, this lets userspace compute the
  capacity utilization of the core, see `Computing utilization`_. Drivers
  reporting this key must also report ``v4l2-maxfreq-<core_id>``.

  This key is only reported once the counter is non-zero, so it is absent
  until the core has completed work for this file descriptor, even on
  hardware that supports cycle counting. When the key is absent from a
  sample but present in a later one, userspace must consider its value to
  be 0 in the earlier sample. When the key is absent from the latest
  sample, userspace should fall back to ``v4l2-core-usage-time-<core_id>``.

Frequency keys
--------------

- v4l2-maxfreq-<core_id>: <uint> Hz

  Optional, but mandatory when ``v4l2-core-usage-cycles-<core_id>`` is
  reported.

  Maximum operating frequency of the main clock of the core identified by
  ``<core_id>``. This is the reference capacity of the core when computing
  utilization from ``v4l2-core-usage-cycles-<core_id>``.

- v4l2-curfreq-<core_id>: <uint> Hz

  Optional.

  Current operating frequency of the main clock of the core identified by
  ``<core_id>``.

  This is an instantaneous value, sampled when the fdinfo file is read.
  With dynamic frequency scaling, it may differ from the frequency the core
  was running at while processing jobs, so it must not be combined with
  ``v4l2-core-usage-cycles-<core_id>`` or ``v4l2-core-usage-time-<core_id>``
  deltas to compute utilization. It is provided for informational purposes
  only.

A core may have several clocks associated with it, but only the one that
actually clocks the hardware processing engine of the core (its "main
clock") should be reported through these keys.

Computing utilization
---------------------

As counters are cumulative, userspace samples them twice and uses the
difference between both samples. In the formulas below, ``delta_t`` is the
wall-clock time elapsed between the two samples, ``delta_time`` and
``delta_cycles`` are the differences of ``v4l2-core-usage-time-<core_id>``
and ``v4l2-core-usage-cycles-<core_id>``, and ``maxfreq`` is the value of
``v4l2-maxfreq-<core_id>``. Times are expressed in seconds.

- Busy ratio: ``delta_time / delta_t``

  Fraction of the interval during which the core was processing work for
  this file descriptor, regardless of the frequency it was running at.

- Capacity utilization: ``delta_cycles / (delta_t * maxfreq)``

  Fraction of the maximum processing capacity of the core used by this file
  descriptor. As cycles measure the amount of work done, this stays correct
  when the core frequency changes during the interval: a core busy for the
  whole interval at half of its maximum frequency reports a busy ratio of
  100% but a capacity utilization of 50%.

- Average frequency while busy: ``delta_cycles / delta_time``

  Mean frequency of the main clock while the core was processing work for
  this file descriptor. As ``v4l2-core-usage-time-<core_id>`` includes some
  driver overhead, this slightly underestimates the actual frequency.

Example output
==============

::

  v4l2-driver:	hantro-vpu
  v4l2-client-id:	42
  v4l2-driver-type:	stateless-decoder
  v4l2-core-usage-time-0:	123456789 ns
  v4l2-core-usage-cycles-0:	74000000
  v4l2-maxfreq-0:		600000000 Hz
  v4l2-curfreq-0:		600000000 Hz
