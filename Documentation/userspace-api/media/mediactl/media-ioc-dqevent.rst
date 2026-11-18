.. SPDX-License-Identifier: GFDL-1.1-no-invariants-or-later
.. c:namespace:: MC

.. _media_ioc_dqevent:

***********************
ioctl MEDIA_IOC_DQEVENT
***********************

Name
====

MEDIA_IOC_DQEVENT - Dequeue a Media controller event


Synopsis
========

.. c:function:: int ioctl( int fd, MEDIA_IOC_DQEVENT, struct media_event *argp )
    :name: MEDIA_IOC_DQEVENT


Arguments
=========

``fd``
    File descriptor returned by :ref:`open() <media-func-open>`.

``argp``
    Pointer to struct :c:type:`media_event`.


Description
===========

The MEDIA_IOC_DQEVENT IOCTL may be used to dequeue Media controller events from
the file handle. The :ref:`MEDIA_IOC_SUBSCRIBE_EVENT` IOCTL can be used to
subscribe the events.

.. tabularcolumns:: |p{4.6cm}|p{4.4cm}|p{8.7cm}|

.. c:type:: media_event

.. flat-table:: struct media_event
    :header-rows:  0
    :stub-columns: 0
    :widths:       1 1 2 2

    * - __u32
      - ``type``
      -
      - Type of the event, see :ref:`media-event-type`.
    * - union
      - ``u``
      -
      -
    * -
      - struct :c:type:`media_event_entity_reg`
      -	``entity_reg``
      - Event data for event ``MEDIA_EVENT_ENTITY_REGISTRATION``.
    * -
      - __u8
      - ``data``\ [64]
      - Event data. Defined by the event type. The union should be used to
	define easily accessible type for events.
    * - __u32
      - ``reserved``\ [8]
      -
      - Reserved for future extensions. Drivers and applications must set
	the array to zero.
    * - __u32
      - ``pending``
      -
      - The number of pending events excluding this one.
    * - __u32
      - ``sequence``
      -
      - Event sequence number. The sequence number is incremented for
	every subscribed event that takes place. If sequence numbers are
	not contiguous it means that events have been lost.
    * - __u64
      - ``timestamp``
      -
      -	Event timestamp. The timestamp has been taken from the
	``CLOCK_MONOTONIC`` clock.
    * - __u32
      - ``id``
      -
      - The ID associated with the event source. If the event does not
	have an associated ID (this depends on the event type), then this
	is 0.

.. tabularcolumns:: |p{6.6cm}|p{2.2cm}|p{8.7cm}|

.. cssclass:: longtable

.. _media-event-type:

.. flat-table:: Media Event Types
    :header-rows:  0
    :stub-columns: 0
    :widths:       3 1 4

    * - ``MEDIA_EVENT_ALL``
      - 0
      - All events. MEDIA_EVENT_ALL is valid only for
	MEDIA_IOC_UNSUBSCRIBE_EVENT for unsubscribing all events at once.
    * - ``MEDIA_EVENT_ENTITY_REGISTRATION``
      - 1
      - Triggered when a media entity is registered to a Media controller
        device. The pending field designates the number of entities that are
	known to be still missing. This number may be less than the total
	number of all missing entities. However if this number is zero, then
	all entities have been registered to the media device.
    * - ``MEDIA_EVENT_ENTITY_STATUS_CHANGE``
      - 2
      - Triggered when a media entity connection status changes. The entity
        id is in ``entity_id`` and the status is encoded in ``status``.
        See :ref:`MEDIA_IOC_G_ENTITY_STATUS` for details about entity status.

Return Value
============

On success 0 is returned, on error -1 and the ``errno`` variable is set
appropriately. The generic error codes are described at the
:ref:`Generic Error Codes <gen-errors>` chapter.

ENOENT
    The event queue is empty and the file descriptor is in non-blocking
    mode.
