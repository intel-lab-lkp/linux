.. SPDX-License-Identifier: GPL-2.0-or-later

Kernel driver tuxedo_nbxx_acpi_tuxi
===================================

Supported laptops:
 * TUXEDO Sirius Gen1
 * TUXEDO Sirius Gen2

Authors:
    - Werner Sembach <wse@tuxedocomputers.com>
    - Aaron Erhardt <aer@tuxedocomputers.com>

Description:
------------
Some TUXEDO laptops have a TUXI ACPI interface for reading temperatures and fan
speed and changing fan speeds of CPUs, GPUs and other generic devices.

The driver is aware of and reads the following sensors:
 * Temperature
 * Fan speed

Deviations from standard interfaces:
 * Only pwm1_enable is writable while all other pwmN_enable are read-only.
   Writing to pwm1_enable sets the mode globally because the TUXI interface
   does not support setting modes individually.
 * Written fan duty cycles might be overridden by a background worker that
   makes sure that userspace cannot damage hardware by writing low pwm duty
   cycles at high temperatures. This periodic safeguard makes sure that a
   minimal pwm duty cycle is applied for high temperatures.
