.. SPDX-License-Identifier: GFDL-1.1-no-invariants-or-later
.. c:namespace:: MC

.. _media_ioc_g_entity_status:

*********************************
ioctl MEDIA_IOC_G_ENTITY_STATUS
*********************************

Name
====

MEDIA_IOC_G_ENTITY_STATUS - Get the connection status of an entity

Synopsis
========

.. c:macro:: MEDIA_IOC_G_ENTITY_STATUS

``int ioctl(int fd, MEDIA_IOC_G_ENTITY_STATUS, struct media_entity_status *argp)``

Arguments
=========

``fd``
    File descriptor returned by :c:func:`open()`.

``argp``
    Pointer to struct :c:type:`media_entity_status`.

Description
===========

To query the connection status of a given entity, applications set the
``id`` field of a struct :c:type:`media_entity_status` and call the ioctl.
The driver fills the rest of the structure or returns an
EINVAL error code when the ``id`` is invalid.

If the entity does not implement detection, the driver sets
the ``status`` field to ``MEDIA_ENT_STATUS_CONNECTED``.

If the entity supports detection, the driver reads the hardware state at call time
and sets the ``status`` field accordingly.

.. c:type:: media_entity_status

.. tabularcolumns:: |p{1.5cm}|p{3.0cm}|p{12.0cm}|

.. flat-table:: struct media_entity_status
    :header-rows:  0
    :stub-columns: 0
    :widths: 1 2 8

    *  -  __u32
       -  ``id``
       -  Entity ID, set by the application.

    *  -  __u32
       -  ``status``
       -  Entity connection status, see :ref:`media-entity-status`.

    *  -  __u32
       -  ``reserved``\ [6]
       -  Reserved for future extensions. Drivers and applications must set
          the array to zero.

.. tabularcolumns:: |p{5.5cm}|p{1.0cm}|p{10.0cm}|

.. _media-entity-status:

.. flat-table:: Entity Status
    :header-rows:  0
    :stub-columns: 0
    :widths: 3 1 4

    *  -  ``MEDIA_ENT_STATUS_CONNECTED``
       -  0
       -  The entity hardware is connected and reachable.

    *  -  ``MEDIA_ENT_STATUS_DISCONNECTED``
       -  1
       -  The entity hardware is not connected or not reachable.

Return Value
============

On success 0 is returned, on error -1 and the ``errno`` variable is set
appropriately. The generic error codes are described at the
:ref:`Generic Error Codes <gen-errors>` chapter.

EINVAL
    The ``id`` references a non-existing entity.
