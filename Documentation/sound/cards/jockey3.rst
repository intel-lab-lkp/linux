.. SPDX-License-Identifier: GPL-2.0

=========================================
Reloop Jockey 3 DJ Controller Driver
=========================================

The ``snd-reloop-jockey3`` driver supports the Reloop Jockey 3 family of USB DJ
controllers. These devices do not implement USB Audio Class; they use a
proprietary protocol from Ploytec GmbH, which this driver implements from
reverse engineering.

Supported devices
=================

=================================  ===========  =========
Device                             VID:PID      Status
=================================  ===========  =========
Reloop Jockey 3 Remix              200c:1037    Tested
Reloop Jockey 3 Master Edition     200c:1019    Tested
=================================  ===========  =========

The Master Edition is confirmed to be protocol-compatible. The driver author
does not own one, but user feedback on the Master Edition has been received
confirming the device is fully functional with this driver.

Audio
=====

The device provides 4 playback and 6 capture channels, all S24_3LE, at 44.1,
48, 88.2 or 96 kHz. The sample rate is a device-wide property: if one stream is
already running, a second stream opening is constrained to the rate in use.

Channel layout
--------------

Playback:

=======  ==========================
Channel  Signal
=======  ==========================
1-2      Master Out L/R
3-4      Headphone (cue) L/R
=======  ==========================

Capture:

=======  ==========================
Channel  Signal
=======  ==========================
1-2      Input 1 L/R
3-4      Input 2 L/R
5-6      Microphone
=======  ==========================

The line inputs are only routed to the ADC when the input selector on the unit
is in the ``SW`` (software) position.

The microphone is **mono**. Its balanced input stage feeds the same analog
signal to both converters, so channels 5 and 6 carry identical content -- though
not bit-identical, since each has its own ADC and picks up independent
converter noise. Applications may treat the pair as a stereo stream with mono
content, or simply use one of the two channels.

The channel map advertised to userspace marks only the playback Master pair as
``FL``/``FR``, so that audio servers can identify the primary output. The
remaining pairs are reported as ``UNKNOWN``: they are discrete inputs and
outputs rather than a speaker arrangement, and giving them surround positions
would invite applications to route, for example, the headphone cue output to
rear speakers.

Microphone level
----------------

The microphone level appears to be quieter than when using the vendor
software. The ADC is a PCM1803A with fixed gain, and the only gain control in
the signal path is analog, so any additional gain must be applied digitally
somewhere in the vendor stack; whether that happens in the driver or in the
application has not been established. This driver applies no digital gain of
its own, so apply it in userspace if required.

MIDI
====

The control surface is exposed as a standard ALSA rawmidi device, with input
and output ports.

MIDI output is multiplexed into the audio playback stream: every outgoing
packet reserves one byte for MIDI. As a result the playback URBs run
continuously whether or not any PCM stream is open, and MIDI output throughput
is bounded by the packet rate. The driver rate-limits MIDI output to roughly
2500 bytes/sec, as the device otherwise overruns its internal buffers,
truncates messages, and/or the control surface becomes unresponsive.

The device does not accept MIDI Running Status, so the driver expands the
outgoing stream to give every message an explicit status byte.

Sample rate
===========

Changing the sample rate requires stopping the URBs, reprogramming the device
over the control endpoint, and restarting them. The device has one rate for
both directions: while one direction has a rate set, the other can only be
opened at that rate.

Stall detection
===============

The URBs run for as long as the device is bound, not only while a PCM stream
is open, because MIDI output is carried in every playback packet. There is
therefore no state in which a direction legitimately completes no URBs.

Every other error path in the driver hangs off a URB completion, so a device
that simply stops completing them would go unnoticed. A playback stream in
that state does not even report an underrun, since the hardware pointer stops
advancing. During testing and validation such stalls have been observed,
rarely: the control transfers reported success, but an endpoint delivered no
data.

A periodic work item checks once a second that each direction has completed
at least one URB with data. When one has not:

* a single ``dev_err()`` reports the stalled direction;
* a running stream on it gets an xrun;
* preparing a stream on it fails with ``EIO`` for as long as the stall lasts.

The driver reports the stall and does not try to recover from it. Changing the
sample rate, a suspend and resume cycle, or replugging the device restarts the
streams; a device that stays stalled after that needs a power cycle. A
``dev_info()`` line is logged if the direction starts completing URBs again.

Module parameters
=================

The driver takes the standard ALSA ``index``, ``id`` and ``enable`` parameters.

Kconfig
=======

``CONFIG_SND_USB_JOCKEY3``
    Build the driver.

``CONFIG_SND_USB_JOCKEY3_REFERENCE_CODEC``
    Use the portable reference implementation of the sample codec instead of
    the architecture-optimized one. The optimized codec is the default and is
    what should normally be used; the reference implementation is much slower,
    and exists as a readable definition of the wire format and as a fallback.
    This option depends on ``CONFIG_EXPERT``.

``CONFIG_SND_USB_JOCKEY3_CODEC_KUNIT_TEST``
    Build the KUnit tests for the sample codec. Because the codec functions
    are internal to the driver, the tests are linked into the driver module
    rather than built as a separate one. See `Testing`_ below.

Testing
=======

The sample codec has KUnit coverage. It is worth running after any change to
``ploytec_codec.c``, and on any architecture the optimized codec has not been
exercised on before::

    tools/testing/kunit/kunit.py run --kunitconfig=sound/usb/jockey3 \
        --arch=x86_64

Running under UML needs three extra options::

    tools/testing/kunit/kunit.py run --kunitconfig=sound/usb/jockey3 \
        --kconfig_add CONFIG_VIRTIO=y \
        --kconfig_add CONFIG_VIRTIO_UML=y \
        --kconfig_add CONFIG_UML_PCI_OVER_VIRTIO=y

UML disables IOMEM by default, which puts ``CONFIG_USB`` - and with it the
whole of ``sound/usb`` - out of reach. ``UML_PCI_OVER_VIRTIO`` selects
``UML_PCI``, which brings in the IOMEM emulation that makes it selectable
again. These are passed on the command line rather than placed in
``.kunitconfig`` because they only exist under ``arch/um``, and kunit.py
treats a requested option it cannot satisfy as an error - so putting them in
the shared fragment would break configuration on every other architecture.

Other architectures run under QEMU, which is the point of the exercise: the
codec assumes a little-endian sample format and reaches for 32- and 64-bit
words through the unaligned accessors, so word size, alignment strictness and
byte order all matter::

    tools/testing/kunit/kunit.py run --kunitconfig=sound/usb/jockey3 \
        --arch=arm --cross_compile=arm-linux-gnueabihf-

s390 is worth a run as the only readily available big-endian target, and needs
``--kconfig_add CONFIG_PCI=y``: on s390 ``HAS_IOMEM`` is ``def_bool PCI``, so
without it there is no sound subsystem to build against.

The suite has been run on um, i386, arm, arm64, riscv and s390.

Only one of the three codec variants is compiled into any given build, so the
portable reference deserves a run of its own::

    tools/testing/kunit/kunit.py run --kunitconfig=sound/usb/jockey3 \
        --kconfig_add CONFIG_EXPERT=y \
        --kconfig_add CONFIG_SND_USB_JOCKEY3_REFERENCE_CODEC=y

The tests check the compiled-in variant against a declarative description of
the wire format rather than against a second copy of the same loops. They also
exploit the fact that the codec is a bit permutation, and therefore linear over
GF(2): one case enumerates the mapping's action on every input bit, another
establishes linearity, and a linear map is fully determined by its action on
the basis vectors.

Further information
===================

Protocol notes, USB captures and ongoing reverse-engineering work are kept at
https://github.com/fvdpol/alsa-jockey3.
