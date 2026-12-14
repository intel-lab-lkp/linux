.. SPDX-License-Identifier: GPL-2.0

Kernel driver rp1-adc
=====================

Supported chips:

  * Raspberry Pi RP1 (on the Raspberry Pi 5)

    Prefix: 'rp1_adc'

    Datasheet: https://datasheets.raspberrypi.com/rp1/rp1-peripherals.pdf

Authors:

  - Phil Elwell <phil@raspberrypi.com>
  - Stanimir Varbanov <svarbanov@suse.de>
  - Cheng-Yang Chou <cheng-yang.chou@linux.dev>

Description
-----------

The RP1 I/O controller contains a successive-approximation ADC with 12-bit
resolution (ENOB 9.5 bits) at 500 kSPS. It has four external inputs and an
internal temperature sensor. Each reading starts a single conversion, scaled
by the voltage of the vref supply.

Sysfs entries
-------------

======================= ======================================================
in[0-3]_input		Voltage of ADC input ain0 to ain3 in millivolts
in[0-3]_label		"ain0" to "ain3"
temp1_input		RP1 die temperature in millidegrees Celsius
temp1_label		"RP1 die temp"
======================= ======================================================
