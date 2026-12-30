.. SPDX-License-Identifier: GPL-2.0-only

Kernel driver hasivo-mcu-hwmon
==============================

Supported chips:

  * Management MCU on Hasivo Ethernet switches

    Prefix: 'hasivo_mcu'

    Datasheet: not available

Author:
  Carlo Szelinsky <github@szelinsky.de>

Description
-----------

Many Hasivo switches have an STCmicro STC8 microcontroller on the I2C
bus, which runs Hasivo firmware. Among other things, it reads two board
temperatures and drives the fan by itself. This driver handles that
part of the MCU. The simple MFD I2C driver creates it.

The MCU reports which temperature sensors the board has, and whether it
has a fan. Only those attributes are shown.

The fan has no tachometer, and the MCU can only turn it on or off. So
pwm1 is either 0 or 255. In automatic mode, pwm1 shows whether the MCU
drives the fan right now. It does not show whether the fan really turns.

The fan mode stays in effect even across a reboot. So the driver puts
the fan into automatic mode when it loads, when it is unbound and when
the system shuts down.

Sysfs entries
-------------

======================= ===================================================
temp1_input		CPU temperature, in millidegrees Celsius (1 degree
			steps)
temp1_label		"CPU"
temp2_input		System temperature, in millidegrees Celsius (1
			degree steps)
temp2_label		"System"
pwm1_enable		Fan mode, read/write:

			- 1: manual, pwm1 sets the fan
			- 2: automatic, the MCU sets the fan

			Switching to manual keeps the fan as it is.
pwm1			Fan state, read/write: 0 = off, 255 = on. Values
			below 128 turn the fan off, other values turn it
			on. Writing fails with -EBUSY in automatic mode.
======================= ===================================================
