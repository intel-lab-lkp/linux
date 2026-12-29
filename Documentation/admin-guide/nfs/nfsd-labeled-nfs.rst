.. SPDX-License-Identifier: GPL-2.0

====================================
Full Mode Labeled NFS on the server
====================================

With Labeled NFS in "Limited Server" mode (RFC 7204), the NFS server
stores and returns file labels (the NFSv4.2 ``sec_label`` attribute,
enabled with the ``security_label`` export option), but only the
client enforces mandatory access control (MAC). In "Full Mode" the
server enforces it too: it learns the LSM subject label of the client
process each request is made for, and performs the request as that
subject, so its own LSM policy decides what the process may do.

The client conveys the subject with an RPCSEC_GSSv3 (RFC 7861) label
assertion: it asks the server to create a child of its RPCSEC_GSS
context, bound to the label, and makes the process's requests with the
child. RPCSEC_GSSv3 needs Kerberos (``sec=krb5i`` or ``sec=krb5p``).

The Linux NFS client asserts labels with the ``gss3label`` mount
option (see nfs-labeled-nfs.rst, which also covers what happens when
the client's and the server's policies differ). libnfs supports it too.


Which labels to believe
=======================

A label is only worth believing from a client host trusted to enforce
it: a user must not be the one to say which subject the user is. With
RPCSEC_GSSv3 multi-principal authentication the client host makes the
request on its own context, authenticated with its host key, and
proves the user's part with the user's context. The child then acts as
the user, with the label the host asserted. Multi-principal
authentication needs ``sec=krb5p``.

The ``auth_rpcgss`` module decides which labels to believe:

``gss3_label_policy``
	0 refuses every label assertion; this is the default. 2 believes
	a label only with multi-principal authentication from a host
	listed in ``gss3_trusted_hosts``. 1 believes a label asserted by
	anyone; any user who can get a Kerberos ticket can then claim any
	label, so it is only for testing. It needs
	``CONFIG_SUNRPC_GSS3_LABEL_TESTING``, can only be set when the
	module loads, and logs a warning when it is.

``gss3_trusted_hosts``
	The host principals trusted to assert labels, separated by spaces
	or ``;``. Each entry is ``principal[=label]``, both glob(7)
	patterns: ``principal`` is matched against the host's Kerberos
	principal (``name@REALM``) and ``label`` against the label it
	asserts. Without ``=label`` the host may assert any label.

	The principal is matched as the server's GSS daemon reports it.
	gss-proxy, which current distributions use, reports
	``name@REALM``. The legacy ``rpc.svcgssd`` reports a host-based
	principal such as ``nfs/web1.example.com@EXAMPLE.COM`` as
	``nfs@web1.example.com``, without the realm, so that a host of
	that name in any realm the server trusts would match, and a
	principal with no instance, such as the Active Directory machine
	account ``WEB1$@EXAMPLE.COM``, not at all; trusting hosts needs
	gss-proxy.

For example, to let the web servers ``WEB1`` and ``WEB2`` assert only
``httpd_t``::

	options auth_rpcgss gss3_label_policy=2 gss3_trusted_hosts=WEB?$@EXAMPLE.COM=*:*:httpd_t:*

A label is turned into an LSM subject with the LSM's own context
syntax; only label format specifier 0, which carries the context
string unchanged, is supported.

Setting the parameters
----------------------

Set the parameters when the module loads, in a file in
``/etc/modprobe.d/``::

	options auth_rpcgss gss3_label_policy=2 gss3_trusted_hosts=WEB?$@EXAMPLE.COM=*:*:httpd_t:*;DB1$@EXAMPLE.COM

Separate the entries with ``;`` there, or put the whole value in double
quotes if it has spaces; ``$`` is not special. ``modprobe -c | grep
auth_rpcgss`` shows how the options were read. If ``auth_rpcgss`` is
loaded from an initramfs, rebuild the initramfs after changing them.

An invalid value at load time, such as a policy that does not exist,
policy 1 without ``CONFIG_SUNRPC_GSS3_LABEL_TESTING``, or a list that
is too long, makes ``auth_rpcgss`` fail to load. nfsd depends on it and
does not start either, and no Kerberos NFS works on the host until the
options are fixed. The kernel log says which parameter was refused.

While the module is loaded, root can change both parameters in
``/sys/module/auth_rpcgss/parameters/`` (quote the value in the shell,
since principals contain ``$``)::

	echo 'WEB?$@EXAMPLE.COM=*:*:httpd_t:*;DB1$@EXAMPLE.COM' > /sys/module/auth_rpcgss/parameters/gss3_trusted_hosts

A value that is refused leaves the old one in place. Changes made this
way are lost when the module is reloaded or the host reboots. They
apply to RPCSEC_GSS_CREATE calls made afterwards: a child handle already
created keeps its label until its client destroys it or its context
expires. To drop the existing contexts at once, flush the context
cache; clients then set up new contexts, and new children are checked
against the new settings::

	echo $(date +%s) > /proc/net/rpc/auth.rpcsec.context/flush

``gss3_label_policy`` takes a single value. ``gss3_trusted_hosts`` holds
at most 1023 characters; a longer value is refused with ``ENOSPC`` and
the log message ``gss3_trusted_hosts: string doesn't fit in 1023
chars.`` Within that, there is no limit on the number of entries.
Each entry has one principal pattern and at most one label pattern: to
let a host assert several labels, list it once per label, or use one
pattern that matches them all. A label is believed if any entry matches
both the host and the label. glob(7) patterns let one entry cover many
hosts, such as ``WEB?$@EXAMPLE.COM`` or ``*$@EXAMPLE.COM``.


Requests without a label
========================

A request whose client asserts no label, such as one with ``sec=sys``
or from a client without RPCSEC_GSSv3, is performed as nfsd's own
subject. For SELinux that is ``kernel_t``, which is unconfined, so MAC
then only applies to clients that choose it. The ``nfsd`` module
parameter ``default_label`` enforces labels on all exports: such
requests act as the subject it names instead::

	options nfsd default_label=system_u:system_r:nfsd_unlabeled_t:s0

It applies to every export, every security flavor and every NFS
version, and to local clients using LOCALIO, where the local process's
own subject also needs the LSM's permission to act as it; without it,
the client's I/O goes to nfsd over the network protocol instead. If the
LSM does not recognize the subject, or it is nfsd's own, nfsd does not
load. SELinux recognizes no label until its policy is loaded, so nfsd
has to be a module that loads after that, not built into the kernel.
When it loads, it logs::

	nfsd: labels enforced on all exports: requests without an RPCSEC_GSSv3 label assertion act as system_u:system_r:nfsd_unlabeled_t:s0


LSM policy
==========

nfsd must be allowed to act as each subject. For SELinux, nfsd runs as
``kernel_t`` and needs the ``kernel_service use_as_override``
permission on each domain clients may assert, and on the
``default_label`` domain::

	allow kernel_t httpd_t:kernel_service use_as_override;

The policy for the asserted domains then governs what their requests
may do: opening, reading and writing files, creating files and the
labels they get, relabelling with ``sec_label``, and taking byte-range
locks (the ``file lock`` permission).

Denials are logged as usual, with ``comm="nfsd"`` and the asserted
domain as the source context.

The LSM has to check what nfsd, a kernel thread, does as another
subject. Of the LSMs in the kernel only SELinux does: Smack does not
restrict kernel threads, and AppArmor cannot make them act as another
subject. Without SELinux, nfsd does not load with a ``default_label``,
and it refuses every request that asserts a label, rather than perform
it with nothing enforced, and logs once::

	nfsd: labels are only enforced with SELinux: refusing requests that assert one

A client asserting nfsd's own subject is refused too, and that is logged
once as well.


Limitations
===========

- A client holding a delegation opens the file for its processes
  without an OPEN. The server only answers the ACCESS calls the client
  makes with each process's label, which check reading, writing and
  executing, but not SELinux's separate ``open`` permission. With a
  directory delegation the server sends the client the names,
  filehandles and attributes of entries added to the directory without
  checking ``getattr`` as any subject, and the client answers ``stat()``
  from them. Data the client caches is not checked by the server at
  all. The client host is trusted to enforce its processes' labels for
  what it caches. ``sysctl fs.leases-enable=0`` stops nfsd granting
  delegations.

- The client caches the server's ACCESS answers for as long as it holds
  a delegation. So that a change of policy reaches new opens, nfsd
  recalls every delegation when the LSM reports a policy change, once a
  request has acted as an asserted subject or as ``default_label``'s.
  SELinux reports one when policy is loaded, a boolean changes or
  enforcing mode is switched.

- With a pNFS layout, clients read and write the storage or the data
  servers directly, and this server's LSM sees none of it. A change of
  policy does not recall layouts. Do not export with the ``pnfs`` option
  where labels must be enforced.

- While processes with different labels have the same file open over
  NFSv4, the server opens and closes the file for each read or write of
  all but the first of them.

- ``gss3_trusted_hosts`` is a single module parameter of at most 1023
  characters (see "Setting the parameters" above). Glob patterns keep
  the list short; a site whose trusted hosts and labels do not fit in
  it cannot list them all.
