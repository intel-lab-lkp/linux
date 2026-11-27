USB Anchors
~~~~~~~~~~~

What is anchor?
===============

A USB driver needs to support some callbacks requiring
a driver to cease all IO to an interface. To do so, a
driver has to keep track of the URBs it has submitted
to know they've all completed or to call usb_kill_urb
for them. The anchor is a data structure takes care of
keeping track of URBs and provides methods to deal with
multiple URBs.

Allocation and Initialisation
=============================

There's no API to allocate an anchor. It is simply declared
as struct usb_anchor. :c:func:`init_usb_anchor` must be called to
initialise the data structure.

Deallocation
============

Once it has no more URBs associated with it, and one of
usb_wait_anchor_empty_timeout(), usb_kill_anchored_urbs(),
usb_poison_anchored_urbs() or usb_scuttle_anchored_urbs() has returned
successfully, the anchor can be freed with normal memory management
operations.  When a concurrent unanchor raced on one of the anchor's
URBs, the successful return drains any lockless reader that may still
hold the anchor pointer by waiting for an RCU grace period.  This holds
only for the caller's own teardown: the caller must have stopped
anchoring new URBs, and must not free the anchor while another call on
it is still in flight.

Association and disassociation of URBs with anchors
===================================================

An association of URBs to an anchor is made by an explicit
call to :c:func:`usb_anchor_urb`. The association is maintained until
an URB is finished by (successful) completion. Thus disassociation
is automatic. A function is provided to forcibly finish (kill)
all URBs associated with an anchor.
Furthermore, disassociation can be made with :c:func:`usb_unanchor_urb`

Operations on multitudes of URBs
================================

:c:func:`usb_kill_anchored_urbs`
--------------------------------

This function kills all URBs associated with an anchor. The URBs
are called in the reverse temporal order they were submitted.
This way no data can be reordered.

:c:func:`usb_scuttle_anchored_urbs`
-----------------------------------

All URBs of an anchor are unanchored en masse.  This function may
sleep while draining in-flight givebacks or waiting for a contended
unanchor's RCU grace period.

:c:func:`usb_wait_anchor_empty_timeout`
---------------------------------------

This function waits for all URBs associated with an anchor to finish
or a timeout, whichever comes first.  Its return value will tell you
whether the timeout was reached (0 on timeout, remaining jiffies or 1
if the anchor drained).  If a concurrent unanchor raced on the anchor,
a successful wait -- even with a zero timeout -- waits for the
corresponding RCU grace period before returning, so it may overrun the
caller's timeout by up to one grace period; uncontended waits pay no
grace period; this is what makes it safe for the caller to free the
anchor on a non-zero return.

:c:func:`usb_anchor_empty`
--------------------------

Returns true if no URBs are associated with an anchor. Locking
is the caller's responsibility.

:c:func:`usb_get_from_anchor`
-----------------------------

Returns the oldest anchored URB of an anchor. The URB is unanchored
and returned with a reference. As you may mix URBs to several
destinations in one anchor you have no guarantee the chronologically
first submitted URB is returned.
