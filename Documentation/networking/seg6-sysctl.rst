.. SPDX-License-Identifier: GPL-2.0

====================
Seg6 Sysfs variables
====================


/proc/sys/net/conf/<iface>/seg6_* variables:
============================================

seg6_enabled - BOOL
	Accept or drop SR-enabled IPv6 packets on this interface.

	Relevant packets are those with SRH present and DA = local.

	* 0 - disabled (default)
	* not 0 - enabled

seg6_oam - BOOL
	Enable or disable SRv6 OAM processing on this ingress interface.

	This setting applies only to packets with a Segment Routing Header
	(SRH). At a seg6local endpoint, the kernel mirrors packets with the
	SRH OAM flag set via psample netlink messages that include a timestamp.

	This feature requires CONFIG_PSAMPLE=y and CONFIG_IPV6_SEG6_LWTUNNEL=y.

	* 0 - disabled (default)
	* not 0 - enabled

seg6_oam_rate - INTEGER
	Maximum number of packets mirrored to the OAM process per second
	when seg6_oam is enabled. The mirrored packets are rate limited
	with a per-interface token bucket, as required by RFC 9259.

	Setting this to 0 disables the rate limit. This is not
	recommended, as an O-flag flood could then exhaust CPU and memory.

	Default is 1000.

seg6_oam_burst - INTEGER
	Maximum number of mirrored packets that may accumulate in the
	rate limiter token bucket. Only effective when seg6_oam_rate is
	non-zero; with a non-zero rate, a burst of 0 prevents OAM
	mirroring entirely.

	Default is 1000.

seg6_require_hmac - INTEGER
	Define HMAC policy for ingress SR-enabled packets on this interface.

	* -1 - Ignore HMAC field
	* 0 - Accept SR packets without HMAC, validate SR packets with HMAC
	* 1 - Drop SR packets without HMAC, validate SR packets with HMAC

	Default is 0.

/proc/sys/net/ipv6/seg6_* variables:
====================================

seg6_flowlabel - INTEGER
	Controls the behaviour of computing the flowlabel of outer
	IPv6 header in case of SR T.encaps

	 == =======================================================
	 -1  set flowlabel to zero.
	  0  copy flowlabel from Inner packet in case of Inner IPv6
	     (Set flowlabel to 0 in case IPv4/L2)
	  1  Compute the flowlabel using seg6_make_flowlabel()
	 == =======================================================

	Default is 0.
