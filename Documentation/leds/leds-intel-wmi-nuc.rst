.. SPDX-License-Identifier: GPL-2.0-only

====================================
Kernel driver for Intel NUC Kit LEDs
====================================

The intel-wmi-nuc-led driver controls the power button LED and the ring LED
of the Intel NUC Kit NUC6CAY. See
Documentation/wmi/devices/intel-wmi-nuc-led.rst for the firmware interface.

Each LED is registered only if it is set to "SW control" in the BIOS setup
(Advanced > Power > Secondary Power Settings). In the other modes the
firmware drives the LED itself and rejects commands from the OS.

Both LEDs are multicolor LEDs with a brightness from 0 to 100. Each channel
is either on or off (``max_intensity`` is 1):

- ``multi:power``, the power button LED, has blue and amber channels. It
  can't show both at once; if both channels are on, it shows amber.
- ``rgb:indicator``, the ring LED, has red, green and blue channels. Every
  combination is a color the firmware can show: for example red and blue
  together show pink.

The firmware keeps an LED's setting through reboots and while the system is
off, so the driver reads the current setting at probe and doesn't turn the
LEDs off when it is removed. As for any LED, removing the driver while a
trigger is set turns that LED off.

Blinking
--------

The firmware can blink an LED at 1, 0.5 or 0.25 Hz, on for half of each
period. The LED core uses these for a ``delay_on`` and ``delay_off`` of 500,
1000 or 2000 ms, both the same; for any other timing it blinks the LED in
software.

/sys/class/leds/<led>/hw_pattern
--------------------------------

The only supported pattern is a fade up to brightness B and back down::

    "0 2000 B 2000"

	^
	|
      B-|     ---
	|    /   \
	|   /     \
	|  /       \     /
	| /         \   /
    Min-|-           ---
	|
	0------2------4--> time (sec)

B is 1 to 100, and the rise and fall times must be the same: 500, 1000 or
2000 ms, for fade frequencies of 1, 1/2 and 1/4 Hz. As with blinking, the
brightness can be changed by writing the brightness attribute while the LED
fades.

The firmware's fade is not exact: at the bottom the LED is dim rather than
off, and on a NUC6CAY the fade periods measured 6% to 18% longer than
nominal.

According to Intel, BIOS versions before AY0038 have only 1 Hz and 1/4 Hz
blinking and a single fade, with no stated frequency. The driver hasn't been
tested with those versions.
