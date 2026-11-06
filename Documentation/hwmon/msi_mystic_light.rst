.. SPDX-License-Identifier: GPL-2.0-or-later

Kernel driver msi_mystic_light
==============================

Supported devices:

* MSI Mystic Light USB controller (USB ID 0db0:0076), found on MSI
  800-series motherboards

  Voltage sensors are supported on:

  - MSI MAG B850M MORTAR WIFI (MS-7E61)

Author: Tomasz Bojanowski <tomasz@bojanowski.me>

Description
-----------

On MSI 800-series motherboards the RGB LED headers ("Mystic Light") are
driven by a microcontroller attached over USB. The controller also measures
a few voltage rails that are not monitored by the Super I/O chip (see
nct6683). This driver reports these voltages.

Which rails are present, and where they are found in the sensor report,
depends on the motherboard. The board is identified by the MSI board code
at the start of the USB serial number (for example ``7E61``). On boards
without a known layout the driver binds to the device, but does not
register a hwmon device.

The driver only reads HID feature report 0xf0. It never writes to the
controller. The hidraw interface remains available, so user space tools
that control the LEDs keep working.

Usage Notes
-----------

The sensor values are cached for one second. A rail that reads 0 is
reported as unavailable (-ENODATA).

Sysfs entries
-------------

=============== =========================================================
in[0-2]_input   Voltage in millivolts
in[0-2]_label   Rail name
=============== =========================================================

MSI MAG B850M MORTAR WIFI (MS-7E61)
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

======= ========= ==========================
Channel Label     Typical value
======= ========= ==========================
in0     CPU 1P8   1.79 V
in1     CHIP Core 1.04 V
in2     VDD MISC  1.10 V
======= ========= ==========================
