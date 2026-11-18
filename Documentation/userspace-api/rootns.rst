.. SPDX-License-Identifier: GPL-2.0

===================
Root namespace uAPI
===================

Overview
========

.. kernel-doc:: kernel/rootns.c
   :doc: Overview

Flags
=====

.. kernel-doc:: include/uapi/linux/rootns.h
   :identifiers: rootns_flags

Ioctls
======

.. kernel-doc:: include/uapi/linux/rootns.h
   :doc: ROOTNS_GET_NSFD

System calls
============

.. kernel-doc:: kernel/rootns.c
   :identifiers: sys_rootns_create sys_rootns_wait sys_rootns_kill

Process creation
================

.. kernel-doc:: kernel/rootns.c
   :doc: CLONE_INTO_ROOTNS

Filesystem configuration
========================

.. kernel-doc:: fs/fsopen.c
   :doc: FSCONFIG_SET_ROOTNS

Mount tree installation
=======================

.. kernel-doc:: fs/namespace.c
   :doc: MOVE_MOUNT_T_MNTNS
