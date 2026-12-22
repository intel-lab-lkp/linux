.. SPDX-License-Identifier: GPL-2.0

=============
PCS Subsystem
=============

The PCS (Physical Coding Sublayer) subsystem handles the registration and lookup
of PCS devices. These devices contain the upper sublayers of the Ethernet
physical layer, generally handling framing, scrambling, and encoding tasks. PCS
devices may also include PMA (Physical Medium Attachment) components. PCS
devices transfer data between the Link-layer MAC device, and the rest of the
physical layer, typically via a serdes. The output of the serdes may be
connected more-or-less directly to the medium when using fiber-optic or
backplane connections (1000BASE-SX, 1000BASE-KX, etc). It may also communicate
with a separate PHY (such as over SGMII) which handles the connection to the
medium (such as 1000BASE-T).

Remark on usage of .mac_select_pcs and fw_node PCS
--------------------------------------------------

There are generally two ways to look up a PCS device.

1. MAC OP struct .mac_select_pcs (considered deprecated)
2. Internal PCS handling with ``num_possible_pcs`` and ``fill_available_pcs``

Implementation 1 leaves the entire handling of the PCS to the MAC
driver with the selection of the PCS driven by .mac_select_pcs.
Custom implementations are required if the PCS is external to the MAC
and needs to be handled by a separate driver.

Implementation 2 makes the phylink core code to select the PCS
provided by ``num_possible_pcs`` and ``fill_available_pcs`` either
via internal MAC handling or firmware node (fwnode)

Implementation 1 is considered deprecated and it's suggested to
switch to implementation 2 and where possible switch to firmware
node design.

.. _pcs_fwnode:

Looking up PCS Devices (fwnode implementation)
-----------------------------------------------

The lookup of a PCS device follows the common producer/consumer implementation
used by similar subsystems with a ``#pcs-cells`` on the producer and a
``pcs-handle`` property on the consumer::

    pcs: pcs {
        // ...
        #pcs-cells = <0>;
    };

    ethernet-controller {
        // ...
        pcs-handle = <&pcs>;
    };

On :c:func:`phylink_create`, phylink will use the ``num_possible_pcs``
value and ``fill_available_pcs`` helper function in
:c:struct:`phylink_config` to compose the list of available PCS that can be
used for the phylink instance.

Phylink will then internally handle the selection of the correct PCS for
the requested interface mode based on the interface modes configured in
``pcs_interfaces`` in :c:struct:`phylink_config` struct and
``supported_interfaces`` in :c:struct:`phylink_pcs` struct.

A PCS is considered eligible when the requested interface mode is present
in both ``pcs_interfaces`` in :c:struct:`phylink_config` struct and
``supported_interfaces`` in :c:struct:`phylink_pcs` struct.

In :c:struct:`phylink_config`, ``supported_interfaces`` lists the interface
modes supported by the MAC, and ``pcs_interfaces`` identifies the modes that
require a dedicated PCS.

For the special implementation where the PCS is internal or part of the MAC
and a dedicated driver is not needed, it's possible to leave the implementation
of the PCS to the MAC driver and just implement the ``num_possible_pcs``
value and ``fill_available_pcs`` helper  function in
:c:struct:`phylink_config` referencing the local :c:struct:`phylink_pcs`
struct allocated from the MAC driver.

.. _pcs_consumer:

Using PCS Devices
-----------------

To use a PCS, either implement the ``mac_select_pcs`` callback of
:c:struct:`phylink_mac_ops` or configure phylink's PCS selection through
:c:struct:`phylink_config`. For phylink's PCS selection, set a positive
``num_possible_pcs``, a ``fill_available_pcs`` callback and a non-empty
``pcs_interfaces`` bitmap together. If the port can operate without a dedicated
PCS and none is described, leave all three fields empty and list only the
interface modes that can operate without a dedicated PCS in
``supported_interfaces``.

The fwnode implementation exposes simple helpers to parse the PCS from
the fwnode :c:func:`fwnode_phylink_pcs_count` and
:c:func:`fwnode_phylink_pcs_parse`. The :c:func:`fwnode_phylink_pcs_count` helper
takes the fwnode where the ``pcs-handle`` should be parsed and return the
number of PCS entries described in the fwnode.
The :c:func:`fwnode_phylink_pcs_parse` helper takes three arguments,
the fwnode where the ``pcs-handle`` should be parsed, an allocated array
of :c:struct:`phylink_pcs` pointer where to put the parsed PCS from the fwnode
and the maximum number of PCS to parse.
The parser fills the array with the available PCS and returns the number of
entries stored. It skips individual references for which :c:func:`fwnode_pcs_get`
returns ``-ENODEV``. If the fwnode lacks a ``pcs-handle`` property, the parser
itself returns ``-ENODEV``.

A phylink instance may use multiple PCS devices. The maximum number is reported
through ``num_possible_pcs``.

It's mandatory to specify for what interface a PCS is needed. This can be done
by filling the ``pcs_interfaces`` in :c:struct:`phylink_config` struct.
If the requested interface mode is not present in this bitmask, phylink does
not search for a PCS for  that specific mode. (example MAC doesn't need a PCS
for SGMII but require one for USXGMII)

Starting with a zero-initialized configuration, the following example adds
USXGMII only when :c:func:`fwnode_phylink_pcs_count` finds a PCS reference.
The count is zero when ``pcs-handle`` is absent or ``CONFIG_FWNODE_PCS`` is
disabled. A reference still counts when its provider has yet to probe::

   static int mac_fill_available_pcs(struct phylink_config *config,
                                     struct phylink_pcs **available_pcs,
                                     unsigned int num_possible_pcs)
   {
        struct device *dev = config->dev;

        return fwnode_phylink_pcs_parse(dev_fwnode(dev), available_pcs,
                                        num_possible_pcs);
   }

   static int mac_setup_phylink(struct net_device *netdev)
   {
      struct phylink_config *config;
      int num_possible_pcs;

      // ...

      config->dev = &netdev->dev;

      // ...

      __set_bit(PHY_INTERFACE_MODE_INTERNAL, config->supported_interfaces);
      __set_bit(PHY_INTERFACE_MODE_SGMII, config->supported_interfaces);
      __set_bit(PHY_INTERFACE_MODE_1000BASEX, config->supported_interfaces);

      num_possible_pcs = fwnode_phylink_pcs_count(dev_fwnode(netdev->dev.parent));
      if (num_possible_pcs) {
          config->num_possible_pcs = num_possible_pcs;
          config->fill_available_pcs = mac_fill_available_pcs;
          __set_bit(PHY_INTERFACE_MODE_USXGMII, config->supported_interfaces);
          __set_bit(PHY_INTERFACE_MODE_USXGMII, config->pcs_interfaces);
      }

      phylink = phylink_create(config, //...

Phylink allocates a temporary array of ``num_possible_pcs`` pointers to
:c:struct:`phylink_pcs` and passes it to ``fill_available_pcs``. The
callback fills the array with pointers to existing PCS instances. It must
stay within the capacity passed as the third argument and use the array
only for the duration of the call. Phylink frees the array after processing
the entries.

Phylink calls ``fill_available_pcs`` during :c:func:`phylink_create` and can
call it again to refresh the list on provider notifications.

Phylink manages PCS attachment, selection and detachment. Each PCS can
attach to only one phylink instance at a time. The MAC driver or PCS
provider owns the PCS and must keep it and the resources used by its
callbacks valid until teardown completes. For a PCS supplied directly by
the MAC driver, this means keeping it valid until :c:func:`phylink_destroy`
returns. For a provider's PCS, keep it valid until
:c:func:`fwnode_pcs_del_provider` returns or managed provider removal
completes.

.. _pcs_producer:

Writing PCS Drivers
-------------------

To write a PCS driver, first implement :c:struct:`phylink_pcs_ops`. Then,
register your PCS in your probe function using :c:func:`fwnode_pcs_add_provider`.
The :c:func:`fwnode_pcs_add_provider` takes three arguments, the fwnode where
the PCS provider should be registered to, a xlate function to return the requested
PCS based on ``#pcs-cells`` and a pointer to reference private data for the xlate
function.

The PCS will then be registered to a global list of PCS provider that the
PCS fwnode implementation will use to parse it.

For the simple case where the PCS driver expose a single PCS,
:c:func:`fwnode_pcs_simple_xlate` can be used as the xlate function.

You must call :c:func:`fwnode_pcs_del_provider` from your remove function
on driver detach.

A devm variant, :c:func:`devm_fwnode_pcs_add_provider`, is available to
automatically release the PCS provider on driver detach.
Arrange for devres to unregister the provider before releasing the PCS and
the resources used by its callbacks.

It's worth to mention that xlate function MUST reference already allocated
:c:struct:`phylink_pcs` pointer and MUST NOT dynamically allocate new PCS.
The returned pointer is used to identify the PCS across provider lookup and
removal notifications.

Late PCS registration handling
------------------------------

It's possible that a PCS becomes available after the MAC finishes probing.
If the provider has yet to register, :c:func:`fwnode_pcs_get` returns
``-ENODEV`` for the reference. :c:func:`fwnode_phylink_pcs_parse` skips that
reference, so MAC probing can continue.

This is to prevent race condition with particular devices that register
MAC and PCS with USB or PCIe and require the MAC to be registered before
the PCS.

The phylink logic correctly handle this special case and keep the phylink
instance in a fail condition.

Each phylink instance with a non-empty ``pcs_interfaces`` bitmap registers
for PCS provider notifications. When processing a provider addition or
removal, the ``pcs_provider_notify()`` callback reparses the available PCS
through ``fill_available_pcs`` and refreshes the instance's PCS list.

Removing the active PCS forces a major reconfiguration if the link is
enabled. If a previous major configuration failed, a change to the PCS list
forces a retry while phylink is running.

In an SFP scenario, with no currently usable interface, phylink defers module
insertion with ``-EAGAIN`` if the module supports an interface listed in
``pcs_interfaces`` and the SFP socket waits with its transmitter disabled.
After phylink adds a PCS to its list and refreshes its interface mask, it
calls ``sfp_upstream_retry_module()`` and if there is usable interface,
the SFP the module insertion is retried.

Advertisement handling
----------------------

For links without a PHY, phylink preserves user advertisement restrictions
when it rebuilds capabilities after a PCS provider change. This includes link
modes restricted through ``ethtool -s`` and pause modes restricted through
``ethtool -A``. Removing an SFP module clears the restrictions for that
module.

With an attached PHY, phylib owns the active advertisement. Phylink limits
the initial PHY advertisement to the validated link modes. A PCS provider
refresh subsequently revalidates phylib's current advertisement for
phylink's own state. The ethtool settings path filters the request against
the currently supported modes before passing it to phylib. Modes filtered
out of a request while the PCS is unavailable must be requested again once
those modes are available.

API Reference
-------------

.. kernel-doc:: include/linux/pcs/pcs.h
   :internal:

.. kernel-doc:: include/linux/pcs/pcs-provider.h
   :internal:
