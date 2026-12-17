.. SPDX-License-Identifier: GPL-2.0-only

=====================
PSP Security Protocol
=====================

Protocol
========

PSP Security Protocol (PSP) was defined at Google and published in:

https://raw.githubusercontent.com/google/psp/main/doc/PSP_Arch_Spec.pdf

This section briefly covers protocol aspects crucial for understanding
the kernel API. Refer to the protocol specification for further details.

Note that the kernel implementation and documentation uses the term
"device key" in place of "master key", it is both less confusing
to an average developer and is less likely to run afoul any naming
guidelines.

Derived Rx keys
---------------

PSP borrows some terms and mechanisms from IPsec. PSP was designed
with HW offloads in mind. The key feature of PSP is that Rx keys for every
connection do not have to be stored by the receiver but can be derived
from device key and information present in packet headers.
This makes it possible to implement receivers which require a constant
amount of memory regardless of the number of connections (``O(1)`` scaling).

Tx keys have to be stored like with any other protocol, but Tx is much
less latency sensitive than Rx, and delays in fetching keys from slow
memory is less likely to cause packet drops. Preferably, the Tx keys
should be provided with the packet (e.g. as part of the descriptors).

Key rotation
------------

The device key known only to the receiver is fundamental to the design.
Per specification this state cannot be directly accessible (it must be
impossible to read it out of the hardware of the receiver NIC).
Moreover, it has to be "rotated" periodically (usually daily). Rotation
means that new device key gets generated (by a random number generator
of the device), and used for all new connections. To avoid disrupting
old connections the old device key remains in the NIC. A phase bit
carried in the packet headers indicates which generation of device key
the packet has been encrypted with.

User facing API
===============

PSP is designed primarily for hardware offloads. There is currently
no software fallback for systems which do not have PSP capable NICs.
There is also no standard (or otherwise defined) way of establishing
a PSP-secured connection or exchanging the symmetric keys.

The expectation is that higher layer protocols will take care of
protocol and key negotiation. For example one may use TLS key exchange,
announce the PSP capability, and switch to PSP if both endpoints
are PSP-capable.

All configuration of PSP is performed via the PSP netlink family.

Device discovery
----------------

The PSP netlink family defines operations to retrieve information
about the PSP devices available on the system, configure them and
access PSP related statistics.

PSP Associations
----------------

PSP encryption and decryption happen in the context of an association.
An association holds the PSP device, PSP version, and either Rx state
for decrypting and authenticating packets (the SPI and Rx key), a Tx key
for encrypting packets, or both.

Associations are used in two ways. First, a TCP socket can be bound to
an association, and all packets flowing over that socket inherit its
association. Second, socket-less Tx associations, together with Rx SPIs
allocated without a socket, are used for PSP tunnel mode, with tc and a
PSP tunnel device (see `Tunnel mode`_). This allows PSP for forwarded
traffic, e.g. of VMs. The kernel keeps no state for socket-less Rx.

An association is of one type or the other; that is, sockets may not
use socket-less associations, and tc actions do not address associations
which are attached to a socket. Device statistics count both.

Securing a socket connection
~~~~~~~~~~~~~~~~~~~~~~~~~~~~

PSP encryption can be enabled for TCP sockets. Other kinds of sockets
are not supported. For a TCP socket, Rx and Tx keys are allocated
separately. First the ``rx-assoc`` Netlink command needs to be issued,
specifying a target TCP socket. Kernel will allocate a new PSP Rx key
from the NIC, create an association with it, and bind it to the given
socket. At this stage socket will accept both PSP-secured and plain text
TCP packets.

The Tx key is installed into the socket's association with the
``tx-assoc`` Netlink command. Once it is installed, all data read from
the socket will be PSP-secured. In other words act of installing Tx keys
has a secondary effect on the Rx direction.

There is an intermediate period after ``tx-assoc`` successfully
returns and before the TCP socket encounters it's first PSP
authenticated packet, where the TCP stack will allow certain nondata
packets, i.e. ACKs, FINs, and RSTs, to enter TCP receive processing
even if not PSP authenticated. During the ``tx-assoc`` call, the TCP
socket's ``rcv_nxt`` field is recorded. At this point, ACKs and RSTs
will be accepted with any sequence number, while FINs will only be
accepted at the latched value of ``rcv_nxt``. Once the TCP stack
encounters the first TCP packet containing PSP authenticated data, the
other end of the connection must have executed the ``tx-assoc``
command, so any TCP packet, including those without data, will be
dropped before receive processing if it is not successfully
authenticated. This is summarized in the table below. The
aforementioned state of rejecting all non-PSP packets is labeled "PSP
Full".

+----------------+------------+------------+-------------+-------------+
| Event          | Normal TCP | Rx PSP     | Tx PSP      | PSP Full    |
+================+============+============+=============+=============+
| Rx plain       | accept     | accept     | drop        | drop        |
| (data)         |            |            |             |             |
+----------------+------------+------------+-------------+-------------+
| Rx plain       | accept     | accept     | accept      | drop        |
| (ACK|FIN|RST)  |            |            |             |             |
+----------------+------------+------------+-------------+-------------+
| Rx PSP (good)  | drop       | accept     | accept      | accept      |
+----------------+------------+------------+-------------+-------------+
| Rx PSP (bad    | drop       | drop       | drop        | drop        |
| crypt, !=SPI)  |            |            |             |             |
+----------------+------------+------------+-------------+-------------+
| Tx             | plain text | plain text | encrypted   | encrypted   |
|                |            |            | (excl. rtx) | (excl. rtx) |
+----------------+------------+------------+-------------+-------------+

To ensure that any data read from the socket after the ``tx-assoc``
call returns success has been authenticated, the kernel will scan the
receive and ofo queues of the socket at ``tx-assoc`` time. If any
enqueued packet was received in clear text, the Tx association will
fail, and the application should retry installing the Tx key after
draining the socket (this should not be necessary if both endpoints
are well behaved).

Because TCP sequence numbers are not integrity protected prior to
upgrading to PSP, it is possible that a MITM could offset sequence
numbers in a way that deletes a prefix of the PSP protected part of
the TCP stream. If userspace cares to mitigate this type of attack, a
special "start of PSP" message should be exchanged after ``tx-assoc``.

Upgrade to PSP must be done on established TCP connections.
``rx-assoc`` and ``tx-assoc`` will return ``-ENOTCONN`` if
``sk_state`` is not ``TCP_ESTABLISHED``.

The PSP assoc state of a socket is not reset when the connection is
torn down. ``connect()`` on a socket that has PSP assoc state will
return ``-EINVAL``.

Rekeying
~~~~~~~~

A connection which has completed the exchange described above and is
in the "PSP Full" state can be rekeyed in place without being torn
down. The Tx and Rx directions are rekeyed separately using the same
netlink calls as in connection setup.

``rx-assoc`` allocates a new Rx key and SPI, which should be passed
to the peer exactly as during the initial exchange. The SPI which was
in use before the rekey remains acceptable on the socket until the
next Rx rekey, or until the device key it was derived from has been
rotated out, so packets the peer sent before it learned the new SPI
are still received.

``tx-assoc`` installs a new Tx key, which takes effect immediately.

A rekey is rejected with ``-EINVAL`` if it would change the PSP device
or the PSP version of the association. It is rejected with ``-EBUSY``
if the socket has not completed its initial exchange in both
directions.

Socket-less associations
~~~~~~~~~~~~~~~~~~~~~~~~

Socket-less PSP is managed with these netlink commands:

- ``rx-spi-alloc`` allocates an Rx SPI and key, like ``rx-assoc`` but
  without a socket, and creates no association. It also returns
  ``key-rotations``, the number of key rotations of the PSP device so
  far. The key should be passed to the peer out of band, and installed
  with ``assoc-add``.
- ``assoc-add`` adds a Tx association with the peer's SPI and key, and
  returns its ID.
- ``assoc-del`` deletes a Tx association. tc actions and packets which
  still reference it keep it alive.
- ``assoc-get`` reports Tx associations, never their keys.

Tx associations are removed when their PSP device is unregistered.

Tunnel mode
~~~~~~~~~~~

Tunnel mode encrypts a whole IP packet, IPv4 or IPv6, and adds an outer
IP header, UDP to port 1000 and the PSP header. It takes a PSP tunnel
device, which works like a vxlan or geneve device in external
(collect_md) mode: each packet carries its own tunnel parameters. There is
at most one per network namespace::

  ip link add psp0 type psp

The ``psp`` tc action gives packets their tunnel parameters, and removes
the PSP Rx state of decrypted packets:

- ``psp encap assoc ID dst_ip ADDR [src_ip ADDR] [tos TOS] [ttl TTL]`` gives
  the packet a Tx association and the outer addresses, followed by a redirect
  to the PSP tunnel device (``mirred egress redirect``). A driver offloads the
  two as one encapsulation, with the route and neighbour of the outer
  destination, which must lead to the association's PSP device, and the device
  adds the outer headers and encrypts the packet. encap is offload only: it
  requires ``skip_sw``, and the PSP tunnel device drops the packets it is
  given to transmit. The action looks up the association when the rule is
  added, and holds it.

- ``psp decap`` removes the PSP Rx state (the ``SKB_EXT_PSP`` extension and
  ``skb->decrypted``) of a decrypted packet, so that the rule can redirect it,
  e.g. to a VF's representor. decap is offload only too: in software, it drops
  the packet. Note that it can't require ``skip_sw`` though, for legacy
  reasons. Check ``in_hw`` to see that a rule is offloaded, and add it with
  ``verbose`` to see why a driver didn't offload it. It takes no association.
  Its filter should match ``psp_spi``, ``psp_ver`` and ``psp_dev``.

On Rx, the PSP device decrypts the packet and removes its UDP and PSP
headers. The PSP tunnel device then takes the packets which a PSP device
decrypted, removes their outer IP header, and receives the inner packets,
with the outer addresses as tunnel metadata (flower ``enc_src_ip``,
``enc_dst_ip``) and their PSP Rx state. The decap rules go on its
ingress. For example, for the traffic of a VF, with its representor
``eth1``::

  tc filter add dev eth1 ingress protocol ipv6 flower skip_sw \
      action psp encap assoc 7 src_ip 2001:db8::1 dst_ip 2001:db8::2 \
      action mirred egress redirect dev psp0
  tc filter add dev psp0 ingress protocol ipv6 pref 10 flower \
      psp_spi 0x80000001 psp_ver 0 psp_dev 1 \
      action psp decap \
      action vlan push_eth dst_mac 02:00:00:00:00:01 src_mac 02:00:00:00:00:fe \
      action mirred egress redirect dev eth1

The PSP tunnel device has no L2 header: a rule which redirects its
packets to an Ethernet device writes one (``vlan push_eth``).

The flower classifier matches what a packet was decrypted with:
``psp_spi SPI[/MASK]``, ``psp_ver VERSION`` and ``psp_dev DEV_ID``, the
ID of the PSP device which decrypted it. These never match a clear text
packet, so ``psp_spi 0/0`` matches any packet decrypted with PSP.
Together they tie a decap rule to one Rx SPI. Drivers can offload them.

A decrypted packet which no offloaded rule takes is received by the PSP
tunnel device in software, with its PSP Rx state, where packet capture
and its tc rules see it, and dropped: by its tc rules (``psp decap``
drops in software), or else by the PSP tunnel device, which counts it in
``rx_dropped``. The PSP tunnel device passes nothing to the stack.

To drop these packets in the device instead, without receiving them on
the CPU, a tunnel mode PSP deployment should install a catch-all ingress
rule behind the decap rules. ``psp_spi 0/0`` matches the packets of
every PSP device, including those registered later::

  tc filter add dev psp0 ingress protocol all pref 100 \
      flower psp_spi 0/0 action drop

To inspect such packets, add the catch-all with ``skip_hw`` instead, or remove
it. These packets then reach the PSP tunnel device in software, where packet
capture (e.g. ``tcpdump -i psp0``) sees them before they are dropped, at the
cost of receiving them on the CPU::

  tc filter add dev psp0 ingress protocol all pref 100 \
      flower skip_hw psp_spi 0/0 action drop

Where these packets go, and what counts them:

===================  ===========================  =======  ======================
Catch-all            Packets                      Capture  Counted in
===================  ===========================  =======  ======================
offloaded            dropped in the device        no       its hardware counter
``skip_hw``          dropped by it, in software   yes      its software counter,
                                                           ``rx_packets``
none                 dropped by the PSP tunnel    yes      ``rx_packets``,
                     device, after its tc rules            ``rx_dropped``
===================  ===========================  =======  ======================

``rx_packets`` and ``rx_dropped`` are the PSP tunnel device's. A packet
which its tc rules drop isn't counted in its ``rx_dropped``.

Unlike for sockets, the kernel does not enforce key rotation for
socket-less Rx: a decap rule for an SPI also takes the packets of a later
allocation of the same SPI. Userspace which installs decap rules is
responsible for removing them in time.

An SPI allocated when ``key-rotations`` was N stops decrypting with
rotation N + 2. Comparing it with the ``key-rotations`` of a later
``rx-spi-alloc``, or of ``get-stats``, detects missed notifications.

tc can help with this bookkeeping. A tc action cookie (``cookie``, up to
16 bytes) is opaque to the kernel and dumped with the action, so it can
record the owner of a decap rule, its SPI and its ``key-rotations``.
Filters added with a known priority and handle can be deleted without a
dump. Giving the decap rules of each key phase their own priorities, one
per protocol, lets one command per priority remove them on rotation
(``tc filter del dev psp0 ingress pref N``).

The outer header adds 60 bytes to each packet with an IPv4 outer header,
80 with IPv6: the outer IP header, the UDP and PSP headers, and the ICV.
The senders' MTU, e.g. a VF's, must leave room for it. Path MTU
discovery doesn't work through the tunnel: a device adds the outer header
after the sender's stack, and an ICMP error for the outer packet goes to
its host, not to the sender. Size the senders' MTU for the smallest MTU
on the path between the PSP devices, or have their TCP probe for the
path MTU (``tcp_mtu_probing``, see Documentation/networking/ip-sysctl.rst).

Rotation notifications
----------------------

The rotations of device key happen asynchronously and are usually
performed by management daemons, not under application control.
The PSP netlink family will generate a notification whenever keys
are rotated. Applications are expected to rekey their connections,
as described above, before device keys are rotated again.

Statistics
----------

The ``get-stats`` netlink command reports the PSP device statistics:
kernel statistics (key rotations, stale events), and the device statistics
defined by the PSP specification. The device statistics count what the
device decrypts and encrypts, including tc tunnel mode offload. The PSP
tunnel device counts what it receives, and what it drops in
``tx_dropped`` (all it is given to transmit) and ``rx_dropped``. The tc
action counts the packets it processes (``tc -s``), including hardware
counters for offloaded rules.

The PSP transmit and receive paths drop packets with these reasons (drop
tracing, e.g. the ``skb:kfree_skb`` tracepoint), among others:

- ``SKB_DROP_REASON_PSP_OUTPUT``: the PSP output checks failed, e.g. a
  packet of a PSP socket which the device can't encrypt. In tunnel mode,
  the PSP tunnel device drops what it is given to transmit with it.
- ``SKB_DROP_REASON_PSP_INPUT``: the PSP input checks failed, e.g. a
  packet which doesn't meet its socket's PSP policy. In tunnel mode, the
  PSP tunnel device received a packet which its tc rules didn't drop or
  redirect, or couldn't receive one (e.g. no memory, or an outer CE mark
  on a not-ECT inner packet).

Kernel implementation
=====================

Driver notes
------------

Drivers are expected to start with no PSP enabled (``psp-versions-ena``
in ``dev-get`` set to ``0``) whenever possible. The user space should
not depend on this behavior, as future extension may necessitate creation
of devices with PSP already enabled, nonetheless drivers should not enable
PSP by default. Enabling PSP should be the responsibility of the system
component which also takes care of key rotation.

Note that ``psp-versions-ena`` is expected to be used only for enabling
receive processing. The device is not expected to reject transmit requests
after ``psp-versions-ena`` has been disabled. User may also disable
``psp-versions-ena`` while there are active associations, which will
break all PSP Rx processing.

Drivers are expected to ensure that a device key is usable and secure
upon init, without explicit key rotation by the user space. It must be
possible to allocate working keys, and that no duplicate keys must be
generated. If the device allows the host to request the key for an
arbitrary SPI - driver should discard both device keys (rotate the
device key twice), to avoid potentially using a SPI+key which previous
OS instance already had access to.

Drivers must use ``psp_skb_get_assoc_rcu()`` to check if PSP Tx offload
was requested for given skb. On Rx drivers should allocate and populate
the ``SKB_EXT_PSP`` skb extension, and set the skb->decrypted bit to 1.

Drivers which offload tc tunnel mode should count the packets they
encrypt and decrypt for it in the device Tx and Rx statistics. The
statistics must be cumulative: they must not restart when the driver
frees its encryption or decryption state, for example when the last
encap or decap rule is removed.

Deferred Tx key deletion
~~~~~~~~~~~~~~~~~~~~~~~~

Drivers which implement ``tx_key_add`` and ``tx_key_del`` may hold key
references in their Tx rings, so PSP core waits until descriptors
containing these references are completed before removing the key from
the underlying device. PSP core uses accounting based on Byte Queue Limits
(BQL) to wait for a suitable grace period before asking the driver to
remove the key.

Drivers which implement the Tx key callbacks must meet the following
requirements:

* The driver must be "ops locked"
  (see Documentation/networking/netdevices.rst).
* A PSP skb accepted by ``ndo_start_xmit()`` must remain socket-owned until
  every Tx descriptor referencing its PSP key has been completed or otherwise
  made incapable of using the key. The driver must not orphan the skb before
  that point. Otherwise, the socket destructor may free the Tx key while key
  references remain in the Tx ring.
* Every PSP packet accepted by ``ndo_start_xmit()`` must be included in BQL
  queued bytecount before the function returns.
* Completion bytecounts must exactly match enqueue bytecounts and preserve
  queue order. A later packet must not be reported as completed while an earlier
  packet can still reference its key.
* Before calling ``dql_reset()`` on a queue, the driver must ensure that all
  outstanding descriptors containing key references have been completed or
  discarded. If called under the netdev instance lock, then descriptors can
  remain outstanding after the reset as long as they are completed or
  discarded before the instance lock is released.
* When decreasing ``real_num_tx_queues``, the driver must ensure that every
  outstanding descriptor on the queues at or above the new Tx queue count
  has been completed or otherwise made incapable of using its PSP key
  before the netdev instance lock is released.
* The BQL state of a queue below ``real_num_tx_queues`` must reflect all
  bytes completed or be reset after the queue has been quiesced. Failure to
  do so will stall the grace period algorithm.
* Before calling ``psp_dev_unregister()``, the driver must ensure that all
  outstanding Tx descriptors containing key references have been completed
  or discarded. PSP core deletes all remaining Tx keys during
  unregistration without waiting for a grace period.

Kernel implementation notes
---------------------------

PSP implementation follows the TLS offload more closely than the IPsec
offload, with per-socket state, and the use of skb->decrypted to prevent
clear text leaks.

PSP device is separate from netdev, to make it possible to "delegate"
PSP offload capabilities to software devices (e.g. ``veth``).
