.. SPDX-License-Identifier: GPL-2.0-or-later

Kernel driver it5570_ami_ec
===========================

Supported systems:

  * Boards using the ITE IT5570 Embedded Controller with a compatible AMI BIOS
    implementation

    Prefix: 'it5570_ami_ec'

The driver binds only to the DMI-matched boards listed below. Fan curve control
is available only on the systems marked with curve support.

  ============================  ============================  ===========================  =========
  Board                         DMI product                   BIOS version                 Fan curve
  ============================  ============================  ===========================  =========
  NucBox EVO-T1                 NucBox_EVO-T1                 2.04                         yes
  NucBox EVO-X2                 NucBox_EVO-X2                 EVO-X2 1.04 / 1.05           no
  NucBox EVO-X2                 NucBox_EVO-X2                 EVO-X2 1.09                  no
  NucBox EVO-X2                 NucBox_EVO-X2                 EVO-X2 1.12 / 1.13           yes
  EVO-X2S                       EVO-X2                        EVO-X2S 1.13                 yes
  NucBox K4                     NucBox K4                     110                          no
  NucBox K5                     NucBox K5                     103                          no
  NucBox K6                     NucBox K6                     103                          no
  NucBox K8                     NucBox K8                     NucBox K8 1.07               no
  NucBox K9                     NucBox K9                     1.22                         no
  NucBox K12                    K12                           K12 2.07                     yes
  NucBox K15                    NucBox_K15                    1.04                         yes
  NucBox M6                     NucBox M6                     103                          no
  M6 Ultra                      M6 Ultra                      M6 Ultra 1.06                yes
  Bosgame BeyondMax Series      BeyondMax Series              1.07                         no
  Bosgame BeyondMax Series      BeyondMax Series              1.09 / 1.10 / 3.12           yes
  FEVM FAEX9                    FAEX9                         3.03                         no
  Six United AXB35-02           AXB35-02                      1.06 / 3.04                  no
  CORSAIR AI WORKSTATION 300    CORSAIR AI WORKSTATION 300    AXB35-02 3.06                no
  ============================  ============================  ===========================  =========

Author: Stefan Kerkmann <s.kerkmann@pengutronix.de>

Description
-----------

This driver implements support for the fan and temperature sensors of the
ITE IT5570 embedded controller as used with a compatible AMI BIOS
implementation. The EC registers are accessed through the kernel's ACPI
embedded controller interface.

Support is not vendor-specific: the boards listed above are the currently
verified set, and any board using the IT5570 with a compatible AMI BIOS and
the same register layout can be added.

All currently supported boards share the same sensor register layout: two PWM
channels, two tachometers and four temperature inputs.

The manual fan curve registers which are present on some board implementations
are not described in the ACPI tables. Their offsets were determined by
inspecting the EC memory and are only available on boards where they have been
verified.

Sysfs attributes
----------------

======================= ===============================================
``temp[1-4]_input``     Temperatures in millidegrees Celsius
``temp[1-4]_label``     "CPU", "GPU", "CPAD", "GPAD"
``fan[1-2]_input``      Fan speeds in RPM
``fan[1-2]_label``      "CPU", "SYS"
``pwm[1-2]``            Fan duty cycle, 0..255 (read/write)
``pwm[1-2]_enable``     Fan control mode (see below)
======================= ===============================================

Fan speed control
-----------------

The EC internally uses a 0..100 duty range. The driver converts to and
from the standard 0..255 PWM range, so readings and writes are rounded to
the EC's 1% duty resolution.

``pwmN_enable`` accepts the following values:

=== =====================================================================
0   Full speed: sets the manual duty to the maximum
1   Manual: the fan runs at the duty held in the duty register
2   Automatic: the EC firmware controls the fan
3   Board fan curve (only on systems with curve support, see below)
=== =====================================================================

Writing ``pwmN`` selects manual duty control and disables the fan curve.

Because the EC has no separate full-speed state, enabling manual mode at maximum
duty (``pwmN`` = 255) will be reported as ``pwmN_enable`` = 0.

Fan curve
---------

On systems with curve support the EC provides three temperature trip
points per fan, mapped to the standard ``pwmN_auto_pointN_temp``/``_pwm``
ABI:

=============================== =========================================
``pwmN_auto_point1_temp``       Fan-off threshold, 0..60000 millidegrees
``pwmN_auto_point1_pwm``        Read-only, always 0
``pwmN_auto_point2_temp``       Fan-start threshold, 0..65000 millidegrees
``pwmN_auto_point2_pwm``        Fan-start duty, 0..255
``pwmN_auto_point3_temp``       Full-speed threshold, 0..110000 millidegrees
``pwmN_auto_point3_pwm``        Read-only, always 255
``pwmN_auto_slope``             Raw EC slope register, 0..5
=============================== =========================================

Below the fan-off threshold the fan stops, at the fan-start threshold it spins
up to the start duty, and at the full-speed threshold it runs at full speed. The
slope register shapes the ramp between the trip points, its exact semantics are
not documented.

The curve is enabled by writing 3 to ``pwmN_enable``. Writing ``pwmN`` or
selecting any other ``pwmN_enable`` mode disables it. Configure the trip
points before enabling the curve.
