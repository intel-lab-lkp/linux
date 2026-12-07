.. SPDX-License-Identifier: GPL-2.0

================================================
pghot: Asynchronous Hot Page Promotion Subsystem
================================================

Overview
========
pghot is a sub-system to perform hot page promotions in batched
and asynchronous manner. Sub-systems that do hot page promotion
(currently NUMA Balancing tiering mode) can hand over the eventual
promotion requests to pghot using the pghot_request_promotion() API
provided by pghot.

pghot stores the promotion request in the form of per-PFN migration
record which is 4 bytes long. The migration record currently stores
a 10 bit target NID and a single bit migration-ready bit (MSB).
A pointer in mem_section leads to a per-section hot_map.
Hot maps are allocated for lower tier memory nodes only.

Promotion is performed by per lower-tier node kmigrated threads
which scan these section hot maps for migrate-ready PFNs. The
PFNs are batched by (target nid, memcg) before asynchronous migrations
are done. Two debugfs tunables (kmigrated_sleep_ms, kmigrated_batch_nr)
are provided to tune kmigrated's periodic wakeup time and the
number of PFNs to batch.

Async hot page promotion is enabled automatically when NUMA_BALANCING
is enabled. Only the tiering mode of NUMA Balancing makes use of
async promotions.

Debugfs interface
=================
Path: /sys/kernel/debug/pghot/

1. **kmigrated_sleep_ms**
   - Sleep interval (ms) for kmigrated thread between scans.
   - Default: 100
   - Allowed range: 50 to 1000

2. **kmigrated_batch_nr**
   - Maximum number of folios migrated in one batch.
   - Default: 64
   - Allowed range: 1 to 512
