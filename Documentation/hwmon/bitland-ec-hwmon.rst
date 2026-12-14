.. SPDX-License-Identifier: GPL-2.0

Kernel driver bitland-ec-hwmon
==============================

Supported systems:

  * Lenovo ThinkBook 16p Gen 2 (AMD, "ThinkBook 16p G2 ACH") with BIOS
    GXCN50WW (EC firmware release 1.50)

Author: Luis Felipe Domínguez Vega <ldominguezvega@gmail.com>

Description
-----------

This driver reports the two fans of the Bitland embedded controller found
on the Lenovo ThinkBook 16p Gen 2, and can switch each fan between the EC
fan curve and full speed. It binds to the auxiliary device created by the
``bitland-ec`` platform driver, which only creates it on the BIOS and EC
firmware release listed above; see
Documentation/admin-guide/laptops/bitland-ec.rst.

The fan state lives in EC RAM outside the ACPI EC address space and is read
and written through vendor EC commands. The EC firmware has no thermal
fallback once a manual duty override is set, so the driver only offers full
speed or the EC curve, never a lower manual duty.

Sysfs entries
-------------

The hwmon device is named ``bitland_ec``.

======================= ==== ================================================
fan[1-2]_input          RO   Fan speed in RPM. The EC firmware clamps the
                             reading at 4000 RPM, so any higher speed reads
                             as 4000.
pwm[1-2]                RO   Current PWM duty, 0-255.
pwm[1-2]_enable         RW   ``2``: the EC fan curve drives the fan
                             (default). ``0``: full speed. No other value is
                             accepted.
======================= ==== ================================================

After switching back to ``2`` the EC lowers the duty one step at a time,
which takes about 40 seconds. Suspend, shutdown and unloading the driver
return both fans to the EC curve; set ``0`` again after resume if needed.
