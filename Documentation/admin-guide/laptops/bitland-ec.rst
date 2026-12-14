.. SPDX-License-Identifier: GPL-2.0

Bitland embedded controller on the Lenovo ThinkBook 16p Gen 2
=============================================================

The Lenovo ThinkBook 16p Gen 2 (AMD, "ThinkBook 16p G2 ACH") uses an
embedded controller running Bitland firmware. Its fan and charge control
state lives outside the ACPI EC address space, so neither ACPI nor the
``ideapad-laptop`` driver exposes it. The ``bitland-ec`` driver reaches it
through two vendor EC commands that read and write the controller's RAM.

Module loading
--------------

The driver loads automatically through a DMI table. It only binds to BIOS
version GXCN50WW (EC firmware release 1.50), the final BIOS release for
this machine, whose EC firmware was analysed. The EC firmware ships inside
the BIOS update and other BIOS versions were not analysed. At load the
driver also checks, read-only, that the EC answers and reports plausible
fan state, and refuses to bind otherwise.

Fans
----

The driver creates an auxiliary device for the two fans. The
``bitland-ec-hwmon`` driver binds to it and registers a hwmon device named
``bitland_ec`` that reports fan speed and duty and switches each fan
between the EC fan curve and full speed; see
Documentation/hwmon/bitland-ec-hwmon.rst.

Battery charge limit
--------------------

The driver adds the standard ``charge_control_start_threshold`` and
``charge_control_end_threshold`` attributes to the ACPI battery. The EC
stops charging at the end threshold and resumes below the start
threshold. Both attributes accept 0-100 and round into what the EC
supports: the end threshold to 50-100, the start threshold to 40 up to
end - 5. Writing only the end threshold keeps the current start threshold
when that leaves a 5 point gap, otherwise it sets start to end - 5. When
raising both, write the end threshold first.

Writing 100 to the end threshold removes the limit. Without an active
limit the attributes read 0 and 100, and writing only the start threshold
changes nothing.

A limit set here takes precedence over the conservation mode exposed by
``ideapad-laptop`` (the ``Long_Life`` charge type, a fixed 60/55 limit):
while it is set, conservation mode neither overrides nor clears it. After
removing the limit, conservation mode applies again if it is enabled, and
the attributes then show its 60/55 limit.

The limit stays in the EC when the driver is unloaded. The EC may lose it
when it loses power completely, so userspace should set it at every boot.
