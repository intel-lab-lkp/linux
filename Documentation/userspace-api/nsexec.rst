.. SPDX-License-Identifier: GPL-2.0

===========
nsexec uAPI
===========

Overview
========

.. kernel-doc:: kernel/nsexec.c
   :doc: Overview

Lifecycle
=========

.. kernel-doc:: include/linux/nsexec.h
   :identifiers: nsexec_state

Flags
=====

.. kernel-doc:: include/uapi/linux/nsexec.h
   :identifiers: nsexec_flags

Ioctls
======

.. kernel-doc:: include/uapi/linux/nsexec.h
   :doc: NSEXEC_GET_NSFD

.. kernel-doc:: include/uapi/linux/nsexec.h
   :doc: NSEXEC_SHARE_NSFD

System calls
============

.. kernel-doc:: kernel/nsexec.c
   :identifiers: sys_nsexec_open

Process creation
================

.. kernel-doc:: kernel/nsexec.c
   :doc: CLONE_INTO_NSEXEC

Process waiting
===============

.. kernel-doc:: kernel/nsexec.c
   :doc: P_NSEXEC

Signal delivery
===============

.. kernel-doc:: kernel/nsexec.c
   :doc: pidfd_send_signal

Filesystem configuration
========================

.. kernel-doc:: fs/fsopen.c
   :doc: FSCONFIG_SET_NSEXEC

Mount tree installation
=======================

.. kernel-doc:: fs/namespace.c
   :doc: MOVE_MOUNT_T_MNTNS

User namespace ID mapping
=========================

.. kernel-doc:: include/uapi/linux/nsfs.h
   :identifiers: userns_idmap_extent userns_flags userns_idmap

.. kernel-doc:: kernel/user_namespace.c
   :identifiers: sys_userns_set_idmap
