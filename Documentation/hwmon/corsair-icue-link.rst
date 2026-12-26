.. SPDX-License-Identifier: GPL-2.0-or-later

Kernel driver corsair-icue-link
===============================

Supported devices:

* Corsair iCUE LINK System Hub (USB 1b1c:0c3f)

Author: Sofia Schneider <sofia@schn.dev>

Description
-----------

This driver implements hardware monitoring and fan/pump speed control for the
Corsair iCUE LINK System Hub, a USB HID controller that manages daisy-chained
iCUE LINK cooling and lighting subdevices over Corsair's single-cable LINK bus.

The hub supports up to 14 connected subdevices on older firmware, and up to 24
subdevices on firmware v2.5 and later (using continuation packets). Connected
subdevices can include fans (QX, LX, RX series), AIO liquid coolers (H100i,
H115i, H150i, H170i, TITAN series), pumps/reservoirs (XD5, XD6), water blocks
(XC7, XG3), VRM cooler modules, Commander Duo channels, and HXi SHIFT PSUs.

Subdevice sensor capabilities (temperature, RPM, and PWM control) are detected
dynamically at probe time, so unlisted or future iCUE LINK subdevices still
expose their sensors using a generic label. RGB lighting and LCD control are
left to userspace tools via ``hidraw``.

Usage Notes
-----------

The hub is auto-detected over USB HID and supports multiple hubs simultaneously.

Connected LINK subdevices and their sensor capabilities are enumerated once
during driver probe. Corsair does not support hot-plugging subdevices on the
LINK bus, so if subdevices are added or removed while the hub is powered on,
reload the module (or reconnect the hub) to re-enumerate them.

The driver exposes ``hidraw`` so userspace tools can still communicate with the
hub (e.g. for RGB or LCD control). Responses are filtered by command echo byte
to ignore unrelated replies, though concurrent ``hidraw`` access using the same
endpoint commands can still conflict with this driver.

By default, all PWM channels start in hardware curve mode (``pwm*_enable = 2``).
Because the hub silently reverts from software mode back to hardware mode after
roughly 40 seconds of USB inactivity, the driver runs a periodic keepalive
worker whenever at least one channel is in full-speed (``0``) or manual (``1``)
mode. When all channels are in automatic mode, the worker is stopped. On driver
removal, the hub is returned to hardware mode.

Sysfs entries
-------------

======================= ========================================================
temp[1-24]_input        Temperature of the subdevice on this channel (in
                        millidegrees Celsius). Only visible if the subdevice
                        reports temperature.
temp[1-24]_label        Model name of the subdevice on this channel.
fan[1-24]_input         Fan or pump speed (in RPM). Only visible if the
                        subdevice reports speed.
fan[1-24]_label         Model name of the subdevice on this channel.
pwm[1-24]               Fan or pump speed duty cycle (0-255, scaled to 0-100%).
                        Writable only when ``pwm[1-24]_enable`` is set to 1.
                        Reading reports the last value set by the driver
                        (0 until written).
pwm[1-24]_enable        PWM control mode:

                        * 0: full speed (100% duty cycle)
                        * 1: manual PWM control via ``pwm[1-24]``
                        * 2: automatic / hardware curve mode (default)
======================= ========================================================
