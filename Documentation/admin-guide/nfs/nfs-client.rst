==========
NFS Client
==========

The NFS client
==============

The NFS version 2 protocol was first documented in RFC1094 (March 1989).
Since then two more major releases of NFS have been published, with NFSv3
being documented in RFC1813 (June 1995), and NFSv4 in RFC3530 (April
2003).

The Linux NFS client currently supports all the above published versions,
and work is in progress on adding support for minor version 1 of the NFSv4
protocol.

The purpose of this document is to provide information on some of the
special features of the NFS client that can be configured by system
administrators.


The nfs4_unique_id parameter
============================

NFSv4 requires clients to identify themselves to servers with a unique
string.  File open and lock state shared between one client and one server
is associated with this identity.  To support robust NFSv4 state recovery
and transparent state migration, this identity string must not change
across client reboots.

Without any other intervention, the Linux client uses a string that contains
the local system's node name.  System administrators, however, often do not
take care to ensure that node names are fully qualified and do not change
over the lifetime of a client system.  Node names can have other
administrative requirements that require particular behavior that does not
work well as part of an nfs_client_id4 string.

The nfs.nfs4_unique_id boot parameter specifies a unique string that can be
used together with  a system's node name when an NFS client identifies itself to
a server.  Thus, if the system's node name is not unique, its
nfs.nfs4_unique_id can help prevent collisions with other clients.

The nfs.nfs4_unique_id string is typically a UUID, though it can contain
anything that is believed to be unique across all NFS clients.  An
nfs4_unique_id string should be chosen when a client system is installed,
just as a system's root file system gets a fresh UUID in its label at
install time.

The string should remain fixed for the lifetime of the client.  It can be
changed safely if care is taken that the client shuts down cleanly and all
outstanding NFSv4 state has expired, to prevent loss of NFSv4 state.

This string can be stored in an NFS client's grub.conf, or it can be provided
via a net boot facility such as PXE.  It may also be specified as an nfs.ko
module parameter.

This uniquifier string will be the same for all NFS clients running in
containers unless it is overridden by a value written to
/sys/fs/nfs/net/nfs_client/identifier which will be local to the network
namespace of the process which writes.


Write congestion control
========================

The NFS client limits how much buffered write data it has in flight to a
server. The limit is set in /proc/sys/fs/nfs/nfs_congestion_kb. By
default it scales with the square root of system memory, capped at
256 MB.

The limit applies to each NFS client instance separately, and counts the
bytes in WRITE requests that have been submitted to the server and not
yet completed, including WRITEs still waiting for a transport slot and
WRITEs handled locally by LOCALIO. Once that count exceeds the limit,
the client instance is marked congested, and a process writing back
dirty data to it waits after its next WRITE until the count falls to
three quarters of the limit. This applies to writeback by the flusher
threads as well as to fsync(), close() and sync(). The exception is
close() of a file under an NFSv4 write delegation that is not being
returned, which never waits: it starts writeback, and once the server is
congested it hands the remaining dirty data to a background work item,
which is throttled as usual. When the delegation is returned, the data
written before the last such close() is written back and committed
before the delegation goes, so that other clients opening the file
afterwards see it. If the server recalled the delegation, so that
another client is waiting for it, that writeback is not throttled,
except that a pass already waiting for the congestion to clear when the
recall comes in carries on only once it has. On a mount with nocto, the
delegation is returned without waiting. Data that the client is still
gathering into a WRITE is not counted, and O_DIRECT writes are neither
counted nor throttled. Writeback of a single page that the client starts
itself, for example before it reads the page, writes to it through
another open file, or releases it, is counted but never waits. A value
of 0 makes each writer wait after every WRITE until all WRITEs in flight
to that server have completed. If one folio of the page cache needs
several WRITEs, because it is larger than wsize, the writer waits only
after the last of them. fsync(), close() and sync() don't wait after the
last WRITE they send, since they go on to wait for their own WRITEs
instead, but they can wait just before it, if that WRITE finishes a
folio whose earlier WRITEs found the server congested. On a mount with
write=eager, write() starts writeback of the data it wrote and does not
wait for it, so that writeback waits after its last WRITE as well. On
such a mount, fsync() and close() do too, if they send any WRITEs. Since
integrity writeback sends its last WRITE without waiting, enough fsync()
callers writing small files can keep a server congested, so fsync(),
close() and sync(), and write() on a write=eager mount, wait at most a
second at a time before they send another WRITE.

All mounts of one server that use the same server address, NFS version
and minor version, transport protocol, network namespace and transport
security settings, including any TLS credentials, share a client
instance, and therefore one limit. Mounts that differ in any of these
get separate instances and separate limits, with one exception: with
NFSv4, mounts in one network namespace that use the same minor version
share one client instance whenever the client finds that they lead to
the same server (trunking), even if their server addresses, transport
protocols or transport security settings differ.

Mounts that share a client instance share its congestion state, even if
their other mount options differ. In particular, a "soft" mount can
share a client instance with a "hard" mount of the same server. If the
server stops responding, the hard mount's WRITEs are retried
indefinitely and keep the count above the limit. A writer on the soft
mount therefore waits for congestion to clear only as long as one of its
own requests takes to time out, as set by timeo and retrans, and then
sends its next WRITE, which times out in turn and reports the error. A
soft mount gets its own limit only if it differs from the hard mount in
one of the ways listed above. With NFSv4, a different server address,
transport protocol or transport security setting is not enough, since
trunking joins mounts of the same server however they reach it.

With pNFS, each data server normally has its own client instance and its
own limit, separate from the metadata server's, and a writer waits only
when its own WRITE goes to a congested server. The data in flight to all
servers together can therefore reach the limit times the number of
servers: nfs_congestion_kb bounds the queue to each server, not the
total memory under writeback, which is still bounded by the VM's dirty
limits. An NFSv4.1 data server can share a client instance with a mount
of the same server, including the metadata server itself, when the
address and the other settings above match. The two then share one
limit. Writes through the block and SCSI layouts go directly to block
devices and are not counted.

Background writeback for a mount runs in one flusher thread, and the
files layout stripes the WRITEs for a file across its data servers in
turn. A slow data server can therefore still stall background writeback
for the whole mount. Data servers are isolated from each other only for
independent writers, such as fsync() of separate files.


The DNS resolver
================

NFSv4 allows for one server to refer the NFS client to data that has been
migrated onto another server by means of the special "fs_locations"
attribute. See `RFC3530 Section 6: Filesystem Migration and Replication`_ and
`Implementation Guide for Referrals in NFSv4`_.

.. _RFC3530 Section 6\: Filesystem Migration and Replication: https://tools.ietf.org/html/rfc3530#section-6
.. _Implementation Guide for Referrals in NFSv4: https://tools.ietf.org/html/draft-ietf-nfsv4-referrals-00

The fs_locations information can take the form of either an ip address and
a path, or a DNS hostname and a path. The latter requires the NFS client to
do a DNS lookup in order to mount the new volume, and hence the need for an
upcall to allow userland to provide this service.

Assuming that the user has the 'rpc_pipefs' filesystem mounted in the usual
/var/lib/nfs/rpc_pipefs, the upcall consists of the following steps:

   (1) The process checks the dns_resolve cache to see if it contains a
       valid entry. If so, it returns that entry and exits.

   (2) If no valid entry exists, the helper script '/sbin/nfs_cache_getent'
       (may be changed using the 'nfs.cache_getent' kernel boot parameter)
       is run, with two arguments:
       - the cache name, "dns_resolve"
       - the hostname to resolve

   (3) After looking up the corresponding ip address, the helper script
       writes the result into the rpc_pipefs pseudo-file
       '/var/lib/nfs/rpc_pipefs/cache/dns_resolve/channel'
       in the following (text) format:

		"<ip address> <hostname> <ttl>\n"

       Where <ip address> is in the usual IPv4 (123.456.78.90) or IPv6
       (ffee:ddcc:bbaa:9988:7766:5544:3322:1100, ffee::1100, ...) format.
       <hostname> is identical to the second argument of the helper
       script, and <ttl> is the 'time to live' of this cache entry (in
       units of seconds).

       .. note::
            If <ip address> is invalid, say the string "0", then a negative
            entry is created, which will cause the kernel to treat the hostname
            as having no valid DNS translation.




A basic sample /sbin/nfs_cache_getent
=====================================
.. code-block:: sh

    #!/bin/bash
    #
    ttl=600
    #
    cut=/usr/bin/cut
    getent=/usr/bin/getent
    rpc_pipefs=/var/lib/nfs/rpc_pipefs
    #
    die()
    {
        echo "Usage: $0 cache_name entry_name"
        exit 1
    }

    [ $# -lt 2 ] && die
    cachename="$1"
    cache_path=${rpc_pipefs}/cache/${cachename}/channel

    case "${cachename}" in
        dns_resolve)
            name="$2"
            result="$(${getent} hosts ${name} | ${cut} -f1 -d\ )"
            [ -z "${result}" ] && result="0"
            ;;
        *)
            die
            ;;
    esac
    echo "${result} ${name} ${ttl}" >${cache_path}
