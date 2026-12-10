.. SPDX-License-Identifier: GPL-2.0

Tracing monitors
================

- Name: tracing
- Type: container for multiple monitors
- Author: Vincent Donnefort <vdonnefort@google.com>

Description
-----------

The tracing monitor is a set of specifications to verify internal invariants
of the tracing subsystem.

Specifications
--------------

Monitor rb_head
~~~~~~~~~~~~~~~

The ``rb_head`` per-CPU hybrid automaton verifies ring-buffer head page flag
transitions in ``rb_handle_head_page()``.

When a writer moves the head page in overwrite mode, it transitions the head
link from ``RB_PAGE_HEAD`` to ``RB_PAGE_UPDATE``, marks the new head link with
``RB_PAGE_HEAD_UPDATE`` (keeping concurrent readers spinning), clears the old
``RB_PAGE_UPDATE`` link to ``RB_PAGE_NORMAL``, and finally converts the
remaining ``RB_PAGE_HEAD_UPDATE`` link back to ``RB_PAGE_HEAD`` once the outer
writer exits ``rb_handle_head_page()``.

Each state transition corresponds to a single link modification in
``rb_head_page_set()``. The ``update_head_update`` state represents the
intermediate phase where the ring buffer contains at least one
``RB_PAGE_UPDATE`` link and at least one ``RB_PAGE_HEAD_UPDATE`` link. Only
the outer writer can transition the monitor back to the stable ``head``
state::

                                              |
                                              v
                                   #======================#
   +------------------------------>H         head         H
   |                               #======================#
   |                                          | set_update
   |                                          | (base=c; u=1, h=0)
   |                                          v
   |                               +----------------------+
   |            +----------------->|        update        |
   |            |                  +----------------------+
   |            ^                             | set_head_update
   |            | set_update_nested           | (c >= base; h++)
   |            | (c > base && h >= 1;        v
   |            |  u++, h--)       +----------------------+
   |            +------------------|  update_head_update  |---+
   |            |                  +----------------------+   |
   |            |                             |     ^         | *
   |            |                             |     +---------+
   | set_head   |                             |
   | (c == base,|                             | clear_last_update
   |  u == 0,   |                             | (c >= base, u == 1,
   |  h == 1;   ^                             |  h == 1; u--)
   |  h--)      |                             v
   |            |                  +----------------------+
   |            +------------------|     head_update      |
   |                               +----------------------+
   |                                          |
   +------------------------------------------+

  * update_head_update self-loop (all require c >= base):
    - set_head_update   (h++)
    - clear_head_update (h > 1; h--)
    - clear_update      (u > 0; u--)

Environment variables tracked per CPU:

- ``committing`` (``c``): current ``cpu_buffer->committing`` nesting depth.
- ``base_committing`` (``base``): outer writer's ``committing`` depth, latched
  on ``head`` -> ``update``.
- ``nr_update`` (``u``): number of live ``RB_PAGE_UPDATE`` links.
- ``nr_head_update`` (``h``): number of live ``RB_PAGE_HEAD_UPDATE`` links.

Events and corresponding flag transitions:

- ``set_update``: ``RB_PAGE_HEAD`` -> ``RB_PAGE_UPDATE`` (outer writer starts
  moving the head).
- ``set_update_nested``: ``RB_PAGE_HEAD_UPDATE`` -> ``RB_PAGE_UPDATE`` (nested
  writer interrupts an in-progress update and moves the head further).
- ``set_head_update``: ``RB_PAGE_NORMAL`` -> ``RB_PAGE_HEAD_UPDATE`` (install
  a new head link while keeping readers spinning).
- ``clear_head_update``: ``RB_PAGE_HEAD_UPDATE`` -> ``RB_PAGE_NORMAL`` (revert
  a stale ``RB_PAGE_HEAD_UPDATE`` link after interrupts moved ``tail_page``
  past ``next_page``).
- ``clear_update``: ``RB_PAGE_UPDATE`` -> ``RB_PAGE_NORMAL`` (clear an
  ``RB_PAGE_UPDATE`` link while other ``RB_PAGE_UPDATE`` or extra
  ``RB_PAGE_HEAD_UPDATE`` links remain).
- ``clear_last_update``: ``RB_PAGE_UPDATE`` -> ``RB_PAGE_NORMAL`` when
  ``nr_update == 1`` and ``nr_head_update == 1`` (all ``RB_PAGE_UPDATE`` links
  are now cleared, leaving a single ``RB_PAGE_HEAD_UPDATE`` link).
- ``set_head``: ``RB_PAGE_HEAD_UPDATE`` -> ``RB_PAGE_HEAD`` (outer writer
  releases readers and returns the monitor to ``head``).

Because the monitor state is per-CPU, switching between different ring-buffer
instances on the same CPU resets the monitor to re-sync at the next
``RB_PAGE_HEAD``. Likewise, if a transition cannot be paired with the
tracepoint (due to an NMI, recursive tracing, or an RCU extended quiescent
state), the reset is deferred to the next observed update.

Graphviz Dot file in ``tools/verification/models/tracing/rb_head.dot``.
