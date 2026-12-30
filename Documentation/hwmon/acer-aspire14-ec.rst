.. SPDX-License-Identifier: GPL-2.0-or-later

Kernel driver acer-aspire14-ec
==============================

Supported chips:

  * Acer Aspire 14 AI 52MT/52M embedded controller

    Prefix: 'aspire14_ec'

    Addresses scanned: none

    Datasheet: unavailable

Author: Ethan Jimmy <duhxu0@gmail.com>

Description
-----------

This driver monitors the fan on the Acer Aspire 14 AI (Aspire A14-52M
and A14-52MT). The embedded controller is an I2C HID device (vendor
0x1025, product 0x174b) that also provides the keyboard.

The device is autodetected on those models. The same product id is used
by other Acer keyboards; those machines stay with hid-generic. On the
Aspire A14-52M and A14-52MT this driver provides the keyboard and the
fan sensor, and exposes the performance profile described below.

Fan speed is reported in RPM through the standard hwmon attribute
``fan1_input``. The driver does not set fan speed directly.

When ACPI platform profile support is enabled (``CONFIG_ACPI_PLATFORM_PROFILE``,
selected automatically when ACPI is enabled), the driver also exposes
the performance profile of the embedded controller as a platform
profile handler. The available profiles are ``quiet``, ``balanced`` and
``performance``, mapped to the EC's ``silent``, ``normal`` and
``performance`` modes. The mode selects the firmware fan curves used
by the EC. The fan sensor works without ACPI platform profile support.

Platform profile
----------------

The handler is registered as a ``platform-profile`` class device whose
``name`` attribute is ``acer-aspire14-ec``. The ``choices`` attribute
lists the supported profiles and the ``profile`` attribute reads or
changes the active one::

  /sys/class/platform-profile/platform-profile-X/choices
  /sys/class/platform-profile/platform-profile-X/profile

The platform profile core also exposes the registered handlers
through the ACPI interface::

  /sys/firmware/acpi/platform_profile_choices
  /sys/firmware/acpi/platform_profile

When more than one handler is registered, the ACPI interface only
lists the profiles common to all of them, and shows ``custom`` while
they are set to different profiles. See
Documentation/userspace-api/sysfs-platform_profile.rst for details.

Sysfs entries
-------------

======================= ======================================================
fan1_input		Fan speed in RPM
======================= ======================================================
