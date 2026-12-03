.. SPDX-License-Identifier: GPL-2.0

============
Device trust
============

Device trust controls how the kernel uses a device. It does not verify
the device's identity or firmware.

Each device has a requested policy and an active trust level. The bus,
boot options and userspace set the policy. When a driver binds, driver
core turns the policy into a level, and bus, DMA and driver code act on
that level.

Policies and levels
===================

The ``trust_policy`` sysfs attribute holds the requested policy:

- ``bus``: the bus chooses the level.
- ``blocked``: no driver may bind.
- ``adversarial``: treat the device as potentially malicious.
- ``unrestricted``: use the device normally.

The bus may set the initial policy; otherwise it is ``bus``. Boot
options can replace it; see `Boot options`_.

The read-only ``trust`` attribute shows the active level:

- ``blocked`` (``DEVICE_TRUST_BLOCKED``): no driver is set up or bound.
- ``adversarial`` (``DEVICE_TRUST_ADVERSARIAL``): the device may be
  malicious. This is only a label; protection comes from bus, DMA and
  driver code that checks it.
- ``unrestricted`` (``DEVICE_TRUST_UNRESTRICTED``): the device has the
  normal privileges that the bus and DMA policy allow.

On a bus without a ``trust_resolve`` callback, ``bus`` and
``unrestricted`` give ``unrestricted``, and ``adversarial`` gives
``adversarial``.

Boot options
============

Built-in drivers can bind before userspace starts, so boot options set
the initial policy. ``<policy>`` is one of the four policy names.

``device_trust``
  Enable device trust with ``blocked`` as the default.

``device_trust.default=<policy>``
  Set the policy of all devices. ``bus`` keeps the bus policy; other
  values replace it, including topology and removability defaults.

``device_trust=<bus>:<device>=<policy>[,...]``
  Set the policy of single devices, named as in
  ``/sys/bus/<bus>/devices/<device>``. The first colon ends the bus name;
  later colons belong to the device name.

``device_trust.driver=<bus>:<driver>=<policy>[,...]``
  Set the policy of devices that a driver binds, named as in
  ``/sys/bus/<bus>/drivers/<driver>``. Module names and aliases do not
  match. Quote the option if a driver name contains spaces.

Any ``device_trust`` option, even an unknown one or one without a value,
makes ``blocked`` the default. ``device_trust.default=`` replaces that
default wherever it appears; the last valid value wins.

Names must match exactly, without wildcards. They cannot contain commas,
equals signs, double quotes or control characters, and device names
cannot contain whitespace. In a list, the last entry for a name wins. If
an option is repeated, the last valid list replaces the earlier ones. A
malformed list is ignored entirely, with a warning. Boot rules also apply
to devices found after boot, and driver rules to modules.

A device entry takes precedence over driver rules, the global default
and bus policy, wherever it appears. A device entry of ``bus`` lets
the bus choose the level even when the global default is ``blocked``.

Boot options do not prove a device's identity.

Driver rules
------------

A driver rule applies at the first bind attempt by a matching driver,
before the level is chosen. It replaces bus and global policy, including
a global ``blocked``. It does not apply if the device has a device entry,
has been authorized or committed, or has had a successful policy write.
With ``device_trust.default=unrestricted``, writing the current value
does not count as such a write. A rule applies only once per device,
even if binding fails.

Several drivers can match one device. Once a driver rule has set the
policy, a later driver whose rule names a different policy is rejected,
even if both policies give the same level. If the device was committed
without a driver rule, a later driver's rule may name another policy but
must give the committed level. A driver never binds against its own
rule. Drivers without a rule use the device's current policy.

After a ``blocked`` driver rule applies, the device waits for
authorization, even if other drivers try to bind. Userspace can
authorize it unless ``device_trust.default=unrestricted`` is set.

Changing the policy
===================

Without device trust boot options, the kernel works as before: bus
defaults and bus authorization interfaces are unchanged, and
``trust_policy`` accepts only its current value. Any device trust boot
option enables policy changes; ``device_trust.default=bus`` does so
without changing bus defaults.

``device_trust.default=unrestricted`` is the exception. It fixes the
policy of every device, including devices with boot exceptions. Writing
a different value returns ``-EBUSY``, and writing the current value
changes nothing. Boot rules still apply.

When policy changes are enabled, a device is in one of these states:

- Selectable: any policy can be written. Writing ``blocked`` makes the
  device wait.
- Waiting: the policy is ``blocked``. Only ``adversarial`` or
  ``unrestricted`` can be written, which authorizes the device. Writing
  ``bus`` does not unblock it.
- Authorized: the policy cannot change.
- Committed: before driver setup, the kernel fixed the policy and the
  level. Neither can change.

A device starts as waiting if its initial policy is ``blocked``, and as
selectable otherwise. A different policy cannot be written while a
driver is bound. Rejected writes return ``-EBUSY``.

A device keeps its state for the lifetime of the device object,
including across the switch from initrd to the root filesystem.
Unbinding and rebinding do not reset it. A removed device that is found
again is a new object and starts from bus and boot policy.

Policy writes cannot revoke authorization or move a running device
between ``adversarial`` and ``unrestricted``. Stopping a device needs a
separate procedure that stops its driver, tears down DMA and contains the
device on its bus.

Driver binding
==============

A driver cannot bind a ``blocked`` device. A manual bind returns
``-EPERM`` before any driver or DMA setup, and automatic matching moves
on to the next driver. The device keeps waiting for authorization.

The active level stays the same from DMA setup, through probe, operation
and removal, until ``bus_type::dma_cleanup`` finishes. Then it returns to
``blocked``.

Initrd attestation
==================

An initrd can check devices before their drivers use them:

1. Boot with ``device_trust.default=blocked`` to hold all devices, or
   with ``device_trust.default=bus`` and ``blocked`` device entries
   to hold some. Add exceptions for the devices and suppliers needed to
   reach the initrd, attest devices and contain DMA meanwhile. Held
   devices stay blocked even if their bus would choose another level, and
   built-in drivers cannot bind them.

2. In the initrd, control probing and attest the device through a
   transport that works without its driver. Keep it ``blocked`` during
   verification and preparation, and leave it blocked if verification
   fails or is not possible. Attest again if a reset or preparation step
   invalidates the evidence. Removing or replacing the device invalidates
   the result; a reused bus address does not prove identity.

3. Write ``adversarial`` or ``unrestricted`` to ``trust_policy``. This
   fixes the policy and allows binding. Queued or concurrent probes may
   start at once, so the evidence must still be valid at this point.

4. Bind the driver through ``drivers_probe`` or another attach path. The
   kernel commits the level before setup, and retries keep the same
   policy and level. Retry on ``-EAGAIN``. A scan may skip rejected
   drivers without returning an error, and a successful
   ``drivers_probe`` write does not wait for a probe that is already
   running.

The ``driver`` link appears before probe completes, so it does not show
that binding succeeded. Watch for the ``bind`` uevent of the current
device object, starting before step 3, or use a synchronous per-driver
bind.

A driver whose probe callback exists only during init cannot retry a
binding held by ``blocked``. Its devices need a boot exception, or the
driver needs a probe callback that stays available. Boot exceptions with
``adversarial`` or ``unrestricted`` let devices operate without fresh
attestation. The kernel provides neither an attestation transport nor a
verifier.

DMA
===

``blocked`` stops driver binding, not DMA that the hardware starts on its
own. The bus and IOMMU must contain such DMA while the device waits.

``adversarial`` does not require an IOMMU and does not isolate DMA by
itself. Without an IOMMU group, or with IOMMU support compiled out,
binding uses the platform's normal DMA setup. Drivers that manage DMA
themselves must provide their own containment. Drivers that do not use
DMA need no domain.

The first target is confidential computing guests without an IOMMU. On
systems with an IOMMU, policy changes after discovery do not yet update
domain selection or ATS; that is follow-up work. If setup fails after
commitment, the device keeps the committed level and cannot fall back to
``unrestricted``.

PCI
===

PCI starts a device as ``adversarial`` if the platform reports it as
removable through an external-facing port, or if it sits below a bridge
whose policy is ``adversarial``. IOMMU domain selection, ATS and ACS
Translation Blocking follow the policy at discovery; DMA bouncing follows
the active level. Without device trust boot options this cannot change,
so PCI devices keep the restrictions they had before.

A global value other than ``bus``, or a device entry, replaces this
classification at discovery. A global ``blocked`` or ``adversarial``
therefore restricts every PCI device, and authorization does not revisit
these discovery-time choices. PCI has no ``trust_resolve`` callback, so
a device entry of ``bus`` gives ``unrestricted``. A device inherits
``adversarial`` from its bridge only while the bridge's policy is
``adversarial``. A driver rule applies when the driver binds and changes
only DMA bouncing.

Bus and driver interfaces
=========================

A bus can implement the ``trust_resolve`` callback of struct bus_type to
choose the level from the device, the candidate driver and the policy.
For ``bus`` it may use topology or firmware data; any other policy
must give the level of the same name, or the callback fails. The
callback must not enable the device or grant DMA access; setup callbacks
do that after it, before probe.

Global and device boot rules apply when the device is added. A bus that
needs the policy earlier calls device_trust_init(). Bus code that
operates a device before device_add() admits it with
device_trust_prepare() and ends the active level with
device_trust_clear(). Buses with their own authorization interfaces can
check device_trust_enabled() and request policies with
device_trust_set_policy().

Drivers may cache the active level while bound, but must not change the
policy. Check device_is_adversarial() on paths that bypass the DMA API;
general DMA containment belongs in bus and IOMMU code. A committed level
does not allow using the device while it is unbound.

Trust does not describe transport protection, encryption, verified
identity, memory privacy or DMA addressability. Keep those properties
separate from the policy and level.

device_driver_attach_unrestricted() keeps devices out of device trust
authorization and **must not be used in new code**; use
device_driver_attach() instead.

.. kernel-doc:: include/linux/device/trust.h

.. kernel-doc:: drivers/base/trust.c
   :export:
