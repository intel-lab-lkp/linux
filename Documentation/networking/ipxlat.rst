.. SPDX-License-Identifier: GPL-2.0+
.. Copyright (C) 2026- Mandelbit SRL
.. Copyright (C) 2026- Daniel Gröber <dxld@darkboxed.org>
.. Author: Antonio Quartulli <antonio@mandelbit.com>
.. Author: Daniel Gröber <dxld@darkboxed.org>
.. Author: Ralf Lici <ralf@mandelbit.com>

======
IPXLAT
======

ipxlat translates IPv4 packets into IPv6 packets and IPv6 packets into IPv4
packets. It replaces the IP header, maps the source and destination addresses,
updates transport checksums, and translates ICMP messages and quoted packets.
It also handles the fragment and offload details needed to preserve the packet
across the family change. This is a building block for establishing layer 3
connectivity between otherwise uncommunicative IPv6-only and/or IPv4-only
networks.

The translation is stateless: the result is determined by the packet and the
configured address mappings while transport ports are not translated. This
implements the SIIT algorithm from RFC 7915, RFC 6052 address embedding, and
RFC 7757 Explicit Address Mappings (EAMs). Stateful services such as NAT64 or
the CLAT of 464XLAT are built by combining it with conntrack and NAT.

The implementation consists of a translation engine and an nf_tables object
that drives it. ``CONFIG_NFT_IPXLAT`` enables the object and selects the
engine.

The family before translation is referred to below as the original family and
the family after translation as the translated family.

Configuration
=============

An ``ipxlat`` object holds one translation domain::

    table inet xlat {
        ipxlat siit {
            pref64 2001:db8:64::/96
            eam 198.51.100.0/24 : 2001:db8:200::/120
            eam 198.51.100.7/32 : 2001:db8:300::7/128
        }
    }

``pref64`` sets the optional RFC 6052 prefix and each ``eam`` line adds an
Explicit Address Mapping; both are described in the next section. An object
needs a ``pref64``, at least one EAM, or both, and up to 48 EAMs may be
configured, so that the object fits in a single netlink message.

Adding an object that already exists replaces its whole configuration
atomically, while rules keep referencing it; packets being translated finish
with the previous configuration. Its statistics are kept, and statistics given
with the update are ignored.

Address mapping
===============

Each source and destination address is translated independently. An address
matching an EAM in its original family uses the paired prefix of the longest
matching EAM; any other address is translated with ``pref64``. A packet with
an address that matches neither, or that no node may use as a unicast
endpoint, such as a multicast destination or an unspecified source, is not
translated and continues unchanged. Native traffic such as Neighbor Discovery
therefore passes through an object without being affected by it.

The two mechanisms suit different sides of a translator. ``pref64`` maps an
unbounded set of IPv4 addresses, typically the whole IPv4 Internet, without
any per-address configuration, and every address it produces routes to
whoever owns the prefix. EAMs map a bounded set of addresses the operator owns
to arbitrary places in its own address space, such as the hosts behind a CLAT
or the services of an IPv6-only data center.

RFC 6052 prefix
---------------

``pref64`` embeds the 32 bits of an IPv4 address into an IPv6 prefix, the
prefix NAT64 deployments advertise as Pref64. With a /96 prefix the IPv4
address forms the last 32 bits::

    pref64 2001:db8:64::/96
    192.0.2.33 <-> 2001:db8:64::c000:221

The prefix must have length /32, /40, /48, /56, /64 or /96 and no host bits
set. Shorter prefixes place the IPv4 address around bits 64 to 71, the
reserved "u" octet, which a /96 prefix must leave zero.

RFC 6052 restricts the Well-Known Prefix ``64:ff9b::/96`` to global IPv4
addresses. ipxlat drops a packet whose translation would use the Well-Known
Prefix for a non-global IPv4 address, such as a private or a documentation
address, and reports it with an administratively prohibited ICMP error.
Local-use deployments can use ``64:ff9b:1::/48`` or a more-specific prefix as
described by RFC 8215, or a network-specific prefix. The examples below use a
network-specific prefix since their documentation addresses are not global.

Explicit Address Mappings
-------------------------

An ``eam`` pairs an IPv4 prefix with an IPv6 prefix, neither with host bits
set. The host bits of an address are copied right after the prefix of the
other family, and any remaining IPv6 bits are zero::

    eam 198.51.100.0/24 : 2001:db8:200::/120
    198.51.100.2 <-> 2001:db8:200::2

For an IPv4 prefix length ``M`` and an IPv6 prefix length ``N``, the IPv6
prefix must have room for every IPv4 host bit::

    128 - N >= 32 - M

Equality gives both prefixes the same number of host addresses. A shorter
IPv6 prefix is also accepted, but the additional IPv6 host bits have no IPv4
representation and are discarded during 6-to-4 translation. Two EAMs may not
share the same IPv4 prefix or the same IPv6 prefix, but they may nest: the
longest matching prefix wins, as RFC 7757 requires.

ICMP error sources
------------------

ICMP errors are an exception to passing packets with an unmapped address
unchanged. A router can generate an ICMP or ICMPv6 error from an address no
mapping covers. If the error's destination is translatable, the source is
represented by the RFC 7600 dummy IPv4 address ``192.0.0.8``, or its
translation in the IPv6 direction, as described by
``draft-ietf-v6ops-icmpext-xlat-v6only-source``. When such an error is
translated at postrouting, the IPv4 route lookup replaces ``192.0.0.8`` with a
local source address when it can select one. The dummy address is never used
for an ordinary packet or for an untranslatable destination. ipxlat does not
add the Node Identification ICMP extension proposed by that draft.

Rules
=====

Rules apply an object through the generic ``objref`` expression::

    ipxlat name "siit"

An objref map can also select the object per packet, so one table can serve
several translation domains. The same object serves both directions, so an
``inet`` table typically references it from rules of both families.

References are accepted from filter chains of the ``ip``, ``ip6`` and
``inet`` families at the prerouting and postrouting hooks. NAT chains are
refused because they only see the first packet of a connection. The hook
decides how much of the original family runs and how the translated packet
continues:

* At prerouting the packet has not been routed yet. With a later priority than
  ``dstnat``, the original family's conntrack and destination NAT have run.
  The translated packet is received by the translated family at its
  ``PRE_ROUTING`` hook, routed there and forwarded or delivered locally.
* At postrouting the original family has already routed, forwarded and, with
  a later priority than ``srcnat``, NATed the packet. The translated packet
  originates in the translated family with a fresh route lookup and enters its
  ``LOCAL_OUT`` hook. Like a forwarded packet, it is never delivered to the
  translator itself or broadcast: a translated destination with a local,
  loopback or broadcast route is dropped. Traffic for the translator itself
  uses its native addresses or is translated at prerouting.

Translated packets traverse the translated family's hooks like any other
packet, so rules must select only packets meant for translation, usually by
address and, where the topology allows, also by interface with ``iifname`` or
``oifname``. A packet crosses at most two translations, which bounds loops
between rules of both families. Flows offloaded to a flowtable bypass the
hooks and are never translated, so flows needing translation must not be added
to one.

A rule may end with ``drop`` after the object: translated packets never reach
it, so it only drops what was selected but left untranslated. That suits
traffic with no other valid path, such as IPv4 towards an IPv6-only uplink,
but not traffic that may also be native, such as the Neighbor Discovery
addressed to a CLAT's IPv6 address.

Locally originated packets are only seen at postrouting, and only once their
family has a route for them. Forwarded traffic translated at prerouting needs
no such route, but the ICMP errors about it do. The translated family
generates them locally (for example Packet Too Big when a translated packet
does not fit the path MTU or Time Exceeded when its Hop Limit runs out) and
sends them towards translated addresses. A route for those addresses brings
the errors, and any other traffic of the translator itself, to the postrouting
rule, where they are translated back. The route's device does not matter,
since the packet is routed again after translation.

Examples
========

SIIT border router
------------------

This example sets up a stateless translator between the IPv4 network
``198.51.100.0/24`` behind ``lan0`` and an IPv6 network behind ``wan0``. The
IPv4 hosts appear in IPv6 as ``2001:db8:200::/120`` and the IPv6 hosts reach
them through IPv6 addresses embedding an IPv4 address in
``2001:db8:64::/96``::

    sysctl -w net.ipv4.ip_forward=1
    sysctl -w net.ipv6.conf.all.forwarding=1

    # bring the translator's own packets, notably the ICMP errors about
    # forwarded traffic, to the postrouting chain
    ip route add 192.0.2.0/24 dev wan0
    ip -6 route add 2001:db8:200::/120 dev lan0

    nft -f - <<'EOF'
    table inet siit {
        ipxlat siit0 {
            pref64 2001:db8:64::/96
            eam 198.51.100.0/24 : 2001:db8:200::/120
        }

        # after the original family's conntrack and destination NAT
        chain pre {
            type filter hook prerouting priority dstnat + 10; policy accept;
            ip daddr 192.0.2.0/24 ipxlat name "siit0"
            ip6 daddr 2001:db8:200::/120 ipxlat name "siit0"
        }

        # without NAT any priority works, after srcnat keeps NAT rules
        # added later ahead of translation
        chain post {
            type filter hook postrouting priority srcnat + 10; policy accept;
            ip daddr 192.0.2.0/24 ipxlat name "siit0"
            ip6 daddr 2001:db8:200::/120 ipxlat name "siit0"
        }
    }
    EOF

The prerouting chain translates forwarded traffic. The routes and the
postrouting chain translate what the translator generates itself, most
importantly the ICMP errors that Path MTU Discovery and traceroute depend on.
An IPv4 host ``198.51.100.2`` sending to ``192.0.2.33`` appears in IPv6 as::

    2001:db8:200::2 -> 2001:db8:64::c000:221

Conntrack and NAT are not required.

CLAT
----

An RFC 6877 CLAT gives IPv4 clients on ``lan0`` connectivity over the
IPv6-only uplink ``wan0``. The LAN is NATed to the CLAT address ``192.0.0.2``,
which an EAM maps to a dedicated IPv6 address, and every remote IPv4 address
is embedded in the PLAT's prefix ``2001:db8:64::/96``::

    # dedicated, for example one more SLAAC address
    ip -6 addr add 2001:db8:1::c1a7/128 dev wan0 preferred_lft 0
    ip route add default dev wan0
    sysctl -w net.ipv4.ip_forward=1

    nft -f - <<'EOF'
    table inet clat {
        ipxlat clat0 {
            pref64 2001:db8:64::/96
            eam 192.0.0.2/32 : 2001:db8:1::c1a7/128
        }

        chain nat44 {
            type nat hook postrouting priority srcnat; policy accept;
            oifname "wan0" ip saddr 192.168.1.0/24 snat ip to 192.0.0.2
        }

        chain xlat46 {
            type filter hook postrouting priority srcnat + 10; policy accept;
            oifname "wan0" meta nfproto ipv4 ipxlat name "clat0" drop
        }

        chain xlat64 {
            type filter hook prerouting priority dstnat + 10; policy accept;
            ip6 daddr 2001:db8:1::c1a7 ipxlat name "clat0"
        }
    }
    EOF

The IPv4 default route brings the LAN traffic to the postrouting chain, after
NAT44, where it is translated and routed by IPv6. Replies to the dedicated
address are translated at prerouting, before IPv6 would deliver them to the
router itself, and enter IPv4, where conntrack reverses NAT44. The NAT44 rule
uses ``snat`` rather than ``masquerade``, since the IPv6-only uplink has no
IPv4 address for ``masquerade`` to pick. The inbound rule does not match the
input interface, since the router's own errors about translated packets, such
as Packet Too Big, reach the dedicated address over the loopback interface.

The dedicated address is assigned to ``wan0`` so that the router answers
Neighbor Discovery for it. Native IPv6 connections must not use it:
translation selects packets by destination address alone, so the replies to a
native connection towards a Pref64 address, such as one synthesized by DNS64,
would be translated into IPv4 and lost. With ``preferred_lft 0`` the address
is deprecated: it stays valid for receiving, but source address selection
never picks it.

The CLAT's IPv4 address only matters inside the node, where routing and NAT
use it to tell CLAT instances apart. RFC 7335 sets ``192.0.0.0/29`` aside for
this purpose. Give each CLAT instance on a node a distinct address from it;
different nodes may reuse the same one.

PLAT
----

A PLAT is a stateful NAT64 at the provider's edge towards the IPv4 Internet,
and it can be built from NAPT66 and SIIT. Here ``lan0`` faces the provider's
IPv6 network, where subscribers and their CLATs reach the IPv4 Internet behind
``wan0`` through the advertised prefix ``2001:db8:64::/96``. Subscribers are
NATed to the IPv6 address ``2001:db8:ffff::64``, which an EAM maps to the
public pool address ``203.0.113.64``::

    # IPv6 towards the prefix reaches postrouting and is translated there
    ip -6 route add 2001:db8:64::/96 dev wan0
    sysctl -w net.ipv6.conf.all.forwarding=1

    nft -f - <<'EOF'
    table inet plat {
        ipxlat plat0 {
            pref64 2001:db8:64::/96
            eam 203.0.113.64/32 : 2001:db8:ffff::64/128
        }

        chain napt66 {
            type nat hook postrouting priority srcnat; policy accept;
            ip6 daddr 2001:db8:64::/96 snat ip6 to 2001:db8:ffff::64
        }

        chain xlat64 {
            type filter hook postrouting priority srcnat + 10; policy accept;
            meta nfproto ipv6 ip6 daddr 2001:db8:64::/96 \
                ipxlat name "plat0" drop
        }

        chain xlat46 {
            type filter hook prerouting priority dstnat + 10; policy accept;
            ip daddr 203.0.113.64 ipxlat name "plat0"
        }
    }
    EOF

The upstream IPv4 network routes the pool address to the PLAT, whose
prerouting chain translates the replies before IPv4 would route them. A pool
on the link of ``wan0`` is instead assigned to it, so that the PLAT answers
ARP for it. Translated replies enter IPv6, where conntrack reverses the
NAPT66. The stateful properties of this NAT64, such as how mappings are kept
and ports allocated, are those of the NAT configuration in front of the
translator.

Putting a CLAT in front of this PLAT forms a complete 464XLAT path.

Control plane
-------------

ipxlat only performs packet translation. A network manager must discover or
configure Pref64, choose the CLAT addresses, and install and remove the
corresponding addresses, routes and nftables objects. Pref64 is commonly
learned from the PREF64 option in an IPv6 Router Advertisement as specified by
RFC 8781. RFC 7050 DNS discovery is another possible source. It is also up to
userspace to disable or deprioritize a CLAT when native IPv4 connectivity
becomes available.

Conntrack and NAT
=================

Each family keeps its own conntrack entry. When the packet leaves the original
family, its entry is confirmed as it would have been at the end of its hook
path. Replies translated back into the original family therefore find an
established entry, and NAT done before translation is reversed. The translated
packet carries no conntrack entry and is tracked again by the translated
family. Conntrack helpers do not run for translated packets, so they are not
supported on translated flows.

Translation does not touch payload. Protocols carrying addresses in their
payload, such as FTP's ``PORT`` command, need an application layer gateway,
which ipxlat does not provide; their family-agnostic variants, such as FTP's
``EPSV``, work across translation.

Untranslatable packets
======================

A packet that ipxlat cannot translate, for example an IPv4 packet with an
active source route or an IPv6 packet with an active Routing Header, is dropped
with the ICMP or ICMPv6 error RFC 7915 prescribes, sent to the packet's
sender as seen from the device it was received on. When the packet was NATed
before translation, the error is addressed to its sender before NAT and the
quoted packet is restored, so it reaches the real sender. Locally originated
packets get no error; their sender sees the failed send instead.

Only packets whose addresses are mapped are dropped this way. A packet with an
unmapped address continues unchanged even when ipxlat could not have
translated it, so native traffic selected by a broad rule is left to the
stack. An ICMP error from a router without a mapping, whose headers cannot be
parsed far enough to tell it is an error, is treated like any other packet with
an unmapped source.

A mapping never produces an address no node may use as a unicast endpoint,
such as a loopback, unspecified, multicast or broadcast address, whether in
the packet's own header or in the header quoted by an ICMP error. A packet
whose translation would need one is dropped with an administratively
prohibited error, like a Well-Known Prefix violation.

At prerouting, sending an ICMPv4 error about an IPv4 packet requires an IPv4
route to the packet's destination, as the stack would have used to forward it.
The routes of the examples below provide it.

Statistics
==========

Each object counts the packets it takes, and their bytes before translation,
by outcome and original family::

    translated 4to6 packets 1342 bytes 98113
    translated 6to4 packets 1290 bytes 1820455
    dropped 4to6 packets 1 bytes 84
    dropped 6to4 packets 0 bytes 0

``translated`` counts the packets handed to the translated family, and
``dropped`` those dropped instead, with or without an ICMP error, including
those without a route after translation at postrouting. Packets the object
leaves untranslated continue to the next statement, so a ``counter`` after it
in the same rule counts them. A packet evaluated by several rules is counted
by each of them.

The statistics behave like those of a named counter: a GRO or GSO aggregate
translated whole counts as one packet, ``nft -s`` omits them,
``nft reset ipxlat inet xlat siit`` lists and zeroes them, and restoring a
listing creates objects with the listed values.

Operational notes
=================

Overhead and MTU
----------------

The IPv6 header is 20 bytes larger than an IPv4 header without options, and
28 bytes larger when the translated packet needs a Fragment Header, so an IPv4
packet that fits its path may not fit after translation. A packet with DF set
then gets Packet Too Big feedback, which ipxlat translates into Fragmentation
Needed with the MTU reduced accordingly, while a packet with DF clear is
fragmented by IPv6 output at the translated route's MTU. RFC 7915 suggests
fragmenting such packets to a configurable size, 1280 bytes by default, since
their sender expects no feedback. ipxlat does not implement that size; an MTU
metric on the route, described below, is a coarser workaround, since it also
applies to packets with DF set and to native IPv6 traffic using the route.

If Packet Too Big feedback is lost on a known path, configure an MTU metric on
the translated-family route. It acts as an administrative ceiling while still
allowing Path MTU Discovery to learn a smaller value::

    ip -6 route replace 2001:db8:64::/96 via 2001:db8:1::1 dev wan0 mtu 1280

A CLAT can also advertise a smaller IPv4 MTU to its clients, for example with
the DHCP interface-MTU option, and TCP MSS clamping is another workaround.

Translation rewrites headers in place and updates checksums incrementally.
TCP and UDP GRO and GSO aggregates are translated once rather than per
segment, and checksum offload keeps working on the translated packet. Other
aggregates, such as tunnel or fraglist ones, are segmented and translated one
segment at a time.

Hops and metadata
-----------------

Translation itself does not decrement TTL or Hop Limit. A forwarded packet
loses one hop in the family that forwards it: the translated family after
prerouting translation, the original family before postrouting translation.

Metadata tied to the original family, such as the route, the conntrack entry
and the owning socket, is discarded before the packet enters the translated
family. The packet mark is preserved and used by the translated-family route
lookup. Packets translated at postrouting are routed as kernel-originated
traffic, so socket, cgroup and per-socket XFRM identity do not cross the family
switch and only global XFRM policy applies.

A packet translated at prerouting is received by the translated family on the
device the original packet arrived on. IPv6 must therefore stay enabled on an
IPv4-only input device: with ``disable_ipv6`` set there, the translated packets
are dropped, although the object counts them as translated.

UDP without checksum
--------------------

IPv4 permits a UDP checksum of zero while IPv6 does not. ipxlat computes the
missing checksum of an unfragmented datagram. A fragmented one cannot be
completed: its first fragment is dropped with an administratively prohibited
error, and the remaining fragments never reassemble. To drop all checksum-less
UDP instead, as RFC 7915 allows, add a rule ahead of the translation rule::

    meta nfproto ipv4 udp checksum 0 drop

Limitations
===========

* RFC 7757 hairpinning is not implemented.
* There is no RFC 6791 pool. ICMPv6 errors from routers that no mapping covers
  keep the dummy source ``192.0.0.8`` when translated at prerouting, and some
  IPv4 networks filter that address as a bogon, which can lose such errors,
  Packet Too Big included.
* The IPv6 Flow Label of translated packets is zero.
* Packets translated at postrouting lose their socket, so TCP Small Queues,
  pacing and cgroup egress policy no longer apply to them.
* AH cannot survive translation since it authenticates header fields ipxlat
  rewrites. ESP in transport mode carries transport checksums over the
  original addresses, which translation cannot update inside the encryption;
  tunnel mode is unaffected.
* Other transport protocols pass with their payload unchanged. Those whose
  checksum covers an IP pseudo-header, such as DCCP, only work with a
  checksum-neutral mapping.
