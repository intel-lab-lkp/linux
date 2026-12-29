.. SPDX-License-Identifier: GPL-2.0

====================================
Full Mode Labeled NFS on the client
====================================

In Full Mode Labeled NFS (RFC 7204) the NFS server enforces mandatory
access control (MAC) on each request with its own LSM policy, applied
to the LSM subject label of the client process the request is made for.
The client tells the server that label with an RPCSEC_GSSv3 (RFC 7861)
label assertion. See nfsd-labeled-nfs.rst for the server side.


Mount option
============

``gss3label=none|user|host``
	With ``user`` or ``host``, every request asserts the label of the
	process it is made for. With ``user`` the label is asserted with
	the user's own Kerberos context; with ``host`` the client host's
	machine credential vouches for it (multi-principal
	authentication), which servers that only believe labels from
	trusted hosts require. ``user`` needs ``sec=krb5i`` or
	``sec=krb5p``, and ``host`` needs ``sec=krb5p``. The default is
	``none``: no label is asserted. The option cannot be changed by a
	remount. Mounts of one export with different ``gss3label``
	options do not share a superblock, and so no caches.

For example::

	mount -t nfs -o vers=4.2,sec=krb5p,gss3label=host server:/export /mnt

The option needs an rpc.gssd that sets up RPCSEC_GSS version 3 contexts
when the kernel asks for them (``rpcsec_gss_version=3`` in the upcall),
built with a libtirpc that has ``rpc_gss_seccreate_version()``. With an
older rpc.gssd every labelled request fails with ``EACCES``.

If the server does not accept a label, the requests made for that
process fail with ``EACCES``: a refused label is never replaced by no
label, since the server would then judge the request as another
subject. If the server refuses the label of the process doing the
mount, the mount fails with "access denied by server".


Which label is asserted
=======================

The label belongs to the credential a request is made with, which is
not always the task that sends it:

- Requests a process makes directly (lookups, OPEN, GETATTR, ACCESS,
  SETATTR, ...) carry that process's label.

- Writeback and other requests made for an open file carry the label of
  the process that opened the file, at the time it opened it.

- Requests made while mounting carry the label of the process that
  calls mount(2), normally ``mount.nfs``.

- Requests made with the client's machine credential carry no label:
  setting up the client ID and session, lease renewal, and, when the
  server grants ``SP4_MACH_CRED`` state protection, the cleanup
  operations CLOSE, OPEN_DOWNGRADE, LOCKU, DELEGRETURN, TEST_STATEID and
  FREE_STATEID, with any GETATTR in the same compound. The server treats
  these as unlabelled requests (its ``default_label``, if it has one).
  Opens and locks reclaimed after a server reboot carry the label of the
  process that opened the file.

- NFSv3 mounts and locks (the MOUNT and NLM protocols) are separate
  services, whose requests carry no label.

Open files, NFSv4 state owners and the access cache are kept per label
as well as per user on such mounts, so two processes of one user with
different labels do not share them.


Labels must exist in the server's policy
========================================

A label is sent as the client's context string (label format specifier
0) and the server interprets it with its own policy. The client's
policy plays no part in what the label means on the server. RFC 7204
assumes the client and the server share one MAC policy; nothing in the
protocol checks that they do.

A label the server's policy does not define is refused
------------------------------------------------------

For SELinux, the whole context must be valid in the server's policy:
the type must exist, the role must be allowed the type, the user the
role, and the MLS/MCS range must be valid. If it is not, the server
answers RPCSEC_GSS_LABEL_PROBLEM and that process gets ``EACCES`` for
every request on the mount. This happens whether the server is
enforcing or permissive, since it cannot act as a subject it cannot
represent.

Different policies define different types. Debian's reference policy,
for instance, runs mount(8) started from an unconfined shell as
``unconfined_mount_t``, which Fedora's policy does not have. A Debian
client mounting from such a shell is refused by a Fedora server
however the server trusts the client, while the same client's
``unconfined_t`` and ``httpd_t`` processes, whose types both policies
define, work.

What the process sees
---------------------

- Every operation fails with ``EACCES`` (``Permission denied``),
  including path lookups and ``stat()`` of files whose attributes the
  client has cached: walking the path needs an ACCESS decision for the
  process's own label, which the server never gives.

- The client logs (rate limited)::

	RPC: RPCSEC_GSSv3 label <label> for uid <uid> not asserted: -13

  and the ``sunrpc:rpc__gss3_refused`` tracepoint reports
  ``auth_stat=LABEL_PROBLEM``.

- Refusals are not cached: each new attempt asks rpc.gssd for contexts
  and makes an RPCSEC_GSS_CREATE call again. A process that keeps
  retrying costs a round trip per attempt.

Same name, other meaning
------------------------

A type both policies define is accepted, and the server then applies
its own rules for that type, which may not be the rules the client's
administrator had in mind: ``httpd_t`` in one distribution's policy is
not the same set of permissions as ``httpd_t`` in another's. The
server's rules are what count for every request that reaches it.

Policy changes on either side
-----------------------------

Renaming or removing a type in the server's policy makes every client
process running in that type fail on the mount at once. A policy update
on the client that runs a program in a new domain does the same until
the server's policy defines it.

File labels go the other way
----------------------------

With the ``security_label`` export option, file labels come from the
server's policy and the client interprets them with its own. A type the
client's policy does not define shows as ``unlabeled_t`` on the client,
which the client's policy then enforces for local access, and the
client logs::

	nfs_setsecurity() <label> <len> security_inode_notifysecctx() -22
	SELinux:  Context <label> is not valid (left unmapped).

Trust
-----

A host the server trusts to assert any label can assert any context the
server's policy defines, including unconfined ones. List the labels
each host may assert in the server's ``gss3_trusted_hosts``.

What to do
----------

- Run the same policy on the clients and the server (same distribution
  and policy version), or one written for both.

- Check that a context is valid on the server before relying on it::

	printf %s 'system_u:system_r:httpd_t:s0' > /sys/fs/selinux/context

  fails with ``Invalid argument`` if the server's policy does not
  define it. ``seinfo -t <type>`` lists a type, when setools is
  installed.

- Mount from a domain the server's policy defines. Mounts made by
  systemd from fstab usually run as ``system_u:system_r:mount_t:s0``;
  a mount unit can choose its context with ``SELinuxContext=``
  (systemd.exec(5)), and an interactive mount with ``runcon``::

	runcon system_u:system_r:mount_t:s0 mount -t nfs -o sec=krb5p,gss3label=host server:/export /mnt

- Restrict which labels each client host may assert on the server.


Caching
=======

The server checks each request that reaches it, but the client answers
many accesses from its caches without asking the server:

- File data in the page cache, including mmap()ed pages, is read
  without a READ. Buffered writes go to the page cache and reach the
  server later, as writeback made with the opener's label.

- Attributes and directory entries are served from the attribute and
  lookup caches while they are valid.

- With a delegation the client handles opens itself, without an OPEN.
  With a directory delegation the server tells the client about new
  entries, with their attributes, and the client answers ``stat()``
  from them.

What keeps a process from data cached for another is that it has to
open the file first, and the open asks the server: an OPEN made with
the process's label or, when the client holds a delegation, an ACCESS
check made with its label (the access cache is kept per label), which
checks reading and writing but not SELinux's separate ``open``
permission. Path lookups likewise need an ACCESS decision for the
process's label on each directory. The server's policy therefore
decides who may open a file, and every read and write that reaches the
server is checked again, but the server does not see the reads and
writes the client serves from its caches. In particular:

- A process that receives an open file descriptor, by inheritance or
  over a socket, uses it without the server knowing its label. Requests
  made through it carry the opener's label. The client's own policy
  checks the use of the descriptor (``fd use``) and access to the file
  with the file's label.

- After the server's policy changes or a file is relabelled on the
  server, files already open keep working from the client's caches
  until the data is read from the server again. Relabelling a file
  recalls its delegations, and the Linux server recalls all delegations
  when its policy changes, so that new opens ask it again.

The client host is trusted to enforce its own processes' labels for
what it caches, as it is trusted to label them truthfully in the first
place. To have more accesses reach the server, mount with ``noac`` and
``lookupcache=none``, disable delegations on the server (``sysctl
fs.leases-enable=0``), or use ``O_DIRECT``.


Limitations
===========

- A version 1 and a version 3 downcall for the same user can cross on
  a pipe rpc.gssd shares between them, which costs a retry.

- pNFS and LOCALIO are not used on a mount that asserts labels, since
  I/O that bypasses the NFS server would not carry them.

- If the server asks for a security flavor that cannot assert labels
  (SECINFO), such as ``sec=sys`` on an export below the mount, the
  client does not use that flavor, and access there fails.
