/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_VIRTIO_NET_H
#define _LINUX_VIRTIO_NET_H

#include <linux/if_tunnel.h>
#include <linux/if_vlan.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/jump_label.h>
#include <linux/netdevice.h>
#include <linux/seg6.h>
#include <linux/udp.h>
#include <net/ip.h>
#include <net/ip6_checksum.h>
#include <net/ipv6.h>
#include <net/nsh.h>
#include <net/tcp.h>
#include <net/tun_proto.h>
#include <net/geneve.h>
#include <net/udp.h>
#include <net/vxlan.h>
#include <uapi/linux/tcp.h>
#include <uapi/linux/virtio_net.h>

static inline bool virtio_net_hdr_match_proto(__be16 protocol, __u8 gso_type)
{
	switch (gso_type & ~VIRTIO_NET_HDR_GSO_ECN) {
	case VIRTIO_NET_HDR_GSO_TCPV4:
		return protocol == cpu_to_be16(ETH_P_IP);
	case VIRTIO_NET_HDR_GSO_TCPV6:
		return protocol == cpu_to_be16(ETH_P_IPV6);
	case VIRTIO_NET_HDR_GSO_UDP:
	case VIRTIO_NET_HDR_GSO_UDP_L4:
		return protocol == cpu_to_be16(ETH_P_IP) ||
		       protocol == cpu_to_be16(ETH_P_IPV6);
	default:
		return false;
	}
}

static inline int virtio_net_hdr_set_proto(struct sk_buff *skb,
					   const struct virtio_net_hdr *hdr)
{
	if (skb->protocol)
		return 0;

	switch (hdr->gso_type & ~VIRTIO_NET_HDR_GSO_ECN) {
	case VIRTIO_NET_HDR_GSO_TCPV4:
	case VIRTIO_NET_HDR_GSO_UDP:
	case VIRTIO_NET_HDR_GSO_UDP_L4:
		skb->protocol = cpu_to_be16(ETH_P_IP);
		break;
	case VIRTIO_NET_HDR_GSO_TCPV6:
		skb->protocol = cpu_to_be16(ETH_P_IPV6);
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

/* TODO: nothing virtio specific here, move to ip.h */

/*
 * Pull and minimally validate the IPv4 header at @nhoff.
 * Returns the header and stores the transport header offset in
 * @thoff, or NULL if truncated or malformed.  The whole header,
 * options included, is guaranteed linear on return.
 */
static inline struct iphdr *virtio_net_ip4_parse(struct sk_buff *skb,
						  unsigned int nhoff,
						  unsigned int *thoff)
{
	unsigned int ihl;
	struct iphdr *iph;

	if (!pskb_may_pull(skb, nhoff + sizeof(struct iphdr)))
		return NULL;

	iph = (struct iphdr *)(skb->data + nhoff);
	if (iph->version != 4 ||
	    iph->ihl < sizeof(struct iphdr) / sizeof(u32))
		return NULL;

	ihl = iph->ihl * sizeof(u32);
	*thoff = nhoff + ihl;
	/* Pull the options as well: the transport header offset
	 * returned above must be within the linear data.  iph goes
	 * stale across the pull.
	 */
	if (!pskb_may_pull(skb, nhoff + ihl))
		return NULL;

	return (struct iphdr *)(skb->data + nhoff);
}

/* Defined in net/core/dev.c, enabled while any network namespace
 * has net.core.virtio_net_hdr_validate set to 0.
 */
DECLARE_STATIC_KEY_FALSE(virtio_net_hdr_validate_disabled_key);

static inline bool virtio_net_hdr_validate_disabled(struct sk_buff *skb)
{
	const struct net *net;
	bool disabled;

	if (!static_branch_unlikely(&virtio_net_hdr_validate_disabled_key))
		return false;

	/* Not every caller is in an RCU section, and the device can
	 * change netns while tun_get_user() or packet_snd() run.
	 */
	rcu_read_lock();
	net = dev_net_rcu(skb->dev);
	disabled = !READ_ONCE(net->core.sysctl_virtio_net_hdr_validate);
	rcu_read_unlock();

	return disabled;
}

/* nsh_gso_segment() gives up once the GSO recursion count passes
 * IP_TUNNEL_RECURSION_LIMIT, and the IP header behind NSH counts too.
 */
#define VIRTIO_NET_NSH_MAX_DEPTH	4

/* Skip NSH headers as nsh_gso_segment() does, to the IP header behind
 * them.  An Ethernet frame or MPLS behind NSH is not followed.
 */
static inline bool
virtio_net_nsh_l3_start(struct sk_buff *skb, int *nhoff, __be16 *proto)
{
	int depth;

	for (depth = 0; *proto == htons(ETH_P_NSH); depth++) {
		const struct nshhdr *nsh;
		unsigned int len;

		if (depth == VIRTIO_NET_NSH_MAX_DEPTH)
			return false;
		if (!pskb_may_pull(skb, *nhoff + NSH_BASE_HDR_LEN))
			return false;
		nsh = (const struct nshhdr *)(skb->data + *nhoff);
		len = nsh_hdr_len(nsh);
		if (len < NSH_BASE_HDR_LEN)
			return false;
		*proto = tun_p_to_eth_p(nsh->np);
		*nhoff += len;
	}
	return true;
}

/* Where does the L3 header start, and what protocol is it?
 * With @has_eth, the frame starts with an Ethernet header, possibly
 * followed by VLAN tags. Otherwise the L3 header starts at the network
 * header offset the caller set up.
 *
 * The caller knows how the frame will be parsed later: the device
 * type does not tell, as tun can change it with TUNSETLINK.
 */
static inline bool
virtio_net_l3_start(struct sk_buff *skb, bool has_eth, int *nhoff,
		    __be16 *proto)
{
	if (has_eth) {
		__be16 h_proto;

		if (!pskb_may_pull(skb, ETH_HLEN))
			return false;
		h_proto = eth_hdr(skb)->h_proto;
		/* skb->protocol is a sender claim, and parts of the
		 * stack parse the packet per it: when it disagrees with
		 * the frame we do not know which view the packet will
		 * be parsed as, so do not validate.
		 */
		if (skb->protocol && skb->protocol != h_proto)
			return false;
		/* Fill in a missing claim from the frame, so that a later
		 * guess (virtio_net_hdr_set_proto()) cannot disagree
		 * with what is validated here.
		 */
		if (!skb->protocol)
			skb->protocol = h_proto;
		*nhoff = ETH_HLEN;
		*proto = h_proto;
		if (eth_type_vlan(*proto)) {
			*proto = __vlan_get_protocol(skb, *proto, nhoff);
			if (!*proto)
				return false;
		}
	} else {
		const struct iphdr *iph;

		*nhoff = skb_network_offset(skb);
		/* An unset network header shows up as an offset
		 * outside of the packet.
		 */
		if (*nhoff < 0 || (unsigned int)*nhoff >= skb->len)
			return false;
		/* No L2 header to cross-check with: take the protocol
		 * from the IP version at the network header.
		 */
		if (!pskb_may_pull(skb, *nhoff + 1))
			return false;
		iph = (const struct iphdr *)(skb->data + *nhoff);
		if (iph->version == 4)
			*proto = htons(ETH_P_IP);
		else if (iph->version == 6)
			*proto = htons(ETH_P_IPV6);
		else
			return false;
		if (skb->protocol && skb->protocol != *proto)
			return false;
		if (!skb->protocol)
			skb->protocol = *proto;
	}
	return true;
}

/* Walk the L3 header at @nhoff: where does its transport header
 * start, and which protocol is it?  Returns false if the header
 * is truncated, malformed or fragmented.
 */
static inline bool
virtio_net_l4_start(struct sk_buff *skb, unsigned int nhoff, __be16 proto,
		    unsigned int *thoff, int *ip_proto)
{
	if (proto == htons(ETH_P_IP)) {
		const struct iphdr *iph = virtio_net_ip4_parse(skb, nhoff, thoff);

		if (!iph || ip_is_fragment(iph))
			return false;
		*ip_proto = iph->protocol;
		return true;
	}

	if (proto == htons(ETH_P_IPV6)) {
		const struct ipv6hdr *iph;
		int flags = IP6_FH_F_AUTH;

		if (!pskb_may_pull(skb, nhoff + sizeof(*iph)))
			return false;
		iph = (const void *)(skb->data + nhoff);
		if (iph->version != 6)
			return false;
		*thoff = nhoff + sizeof(*iph);
		*ip_proto = iph->nexthdr;
		if (*ip_proto != IPPROTO_TCP && *ip_proto != IPPROTO_UDP) {
			*thoff = nhoff;
			/* Find the transport header behind any
			 * extension headers. IP6_FH_F_AUTH stops
			 * the walk at AH, so frames with AH are rejected.
			 */
			*ip_proto = ipv6_find_hdr(skb, thoff, -1, NULL,
						  &flags);
			if (*ip_proto < 0 || flags & IP6_FH_F_FRAG)
				return false;
		}
		return true;
	}

	return false;
}

/* Does checksum metadata match a known TCP or UDP header? */
static inline bool
virtio_net_csum_partial_ok_at_offset(struct sk_buff *skb, u8 hdr_gso_type,
				     unsigned int nhoff, __be16 proto)
{
	unsigned int thoff;
	int ip_proto;

	if (!virtio_net_l4_start(skb, nhoff, proto, &thoff, &ip_proto))
		return false;

	if (skb_checksum_start_offset(skb) != thoff)
		return false;

	/* No header field is read here, and __virtio_net_hdr_to_skb() made
	 * the checksum field linear: check the length without pulling the
	 * rest of the header into the head.
	 */
	switch (ip_proto) {
	case IPPROTO_TCP:
		if (skb->csum_offset != offsetof(struct tcphdr, check) ||
		    skb->len < thoff + sizeof(struct tcphdr))
			return false;
		break;
	case IPPROTO_UDP:
		if (skb->csum_offset != offsetof(struct udphdr, check) ||
		    skb->len < thoff + sizeof(struct udphdr))
			return false;
		break;
	default:
		return false;
	}

	switch (hdr_gso_type & ~VIRTIO_NET_HDR_GSO_ECN) {
	case VIRTIO_NET_HDR_GSO_NONE:
		return true;
	case VIRTIO_NET_HDR_GSO_TCPV4:
		return proto == htons(ETH_P_IP) && ip_proto == IPPROTO_TCP;
	case VIRTIO_NET_HDR_GSO_TCPV6:
		return proto == htons(ETH_P_IPV6) && ip_proto == IPPROTO_TCP;
	case VIRTIO_NET_HDR_GSO_UDP:
	case VIRTIO_NET_HDR_GSO_UDP_L4:
		return ip_proto == IPPROTO_UDP;
	default:
		return false;
	}
}

/* Skip an inner Ethernet header and its VLAN tags at *@off. */
static inline bool virtio_net_skip_teb(struct sk_buff *skb, unsigned int *off,
				       __be16 *proto)
{
	int depth;

	if (!pskb_may_pull(skb, *off + ETH_HLEN))
		return false;
	*proto = ((const struct ethhdr *)(skb->data + *off))->h_proto;
	*off += ETH_HLEN;
	for (depth = 0; eth_type_vlan(*proto); depth++) {
		const struct vlan_hdr *vh;

		if (depth == VLAN_MAX_DEPTH ||
		    !pskb_may_pull(skb, *off + VLAN_HLEN))
			return false;
		vh = (const void *)(skb->data + *off);
		*proto = vh->h_vlan_encapsulated_proto;
		*off += VLAN_HLEN;
	}
	return true;
}

/* Where does the tunnel header behind the UDP header at @th put the
 * inner network header?  Only the IANA ports of VXLAN and GENEVE are
 * known.  Returns 1 with *@off and *@proto set, 0 for another port,
 * -EINVAL if the tunnel header is truncated or malformed.
 */
static inline int virtio_net_udp_tnl_inner(struct sk_buff *skb,
					   unsigned int th, unsigned int *off,
					   __be16 *proto)
{
	const struct udphdr *uh;

	*off = th + sizeof(*uh);
	if (!pskb_may_pull(skb, *off))
		return -EINVAL;
	uh = (const void *)(skb->data + th);

	switch (ntohs(uh->dest)) {
	case IANA_VXLAN_UDP_PORT: {
		const struct vxlanhdr *vxh;

		if (!pskb_may_pull(skb, *off + sizeof(*vxh)))
			return -EINVAL;
		vxh = (const void *)(skb->data + *off);
		/* RFC 7348 5: the I flag is set for a valid VNI. */
		if (!(vxh->vx_flags & VXLAN_HF_VNI))
			return -EINVAL;
		*off += sizeof(*vxh);
		*proto = htons(ETH_P_TEB);
		break;
	}
	case GENEVE_UDP_PORT: {
		const struct genevehdr *gnvh;

		if (!pskb_may_pull(skb, *off + sizeof(*gnvh)))
			return -EINVAL;
		gnvh = (const void *)(skb->data + *off);
		/* RFC 8926 3.4: version 0; opt_len counts 4-byte words. */
		if (gnvh->ver != 0)
			return -EINVAL;
		*off += sizeof(*gnvh) + gnvh->opt_len * 4;
		*proto = gnvh->proto_type;
		break;
	}
	default:
		return 0;
	}

	if (*proto == htons(ETH_P_TEB) && !virtio_net_skip_teb(skb, off, proto))
		return -EINVAL;
	return 1;
}

/* Where is the inner network header of an IPIP, IPv6-in-IP, GRE, or
 * VXLAN or GENEVE (IANA port) packet whose transport header is at
 * @th?  Each is worked out from the headers in the packet, not from
 * anything the sender claims.
 */
static inline bool virtio_net_encap_inner(struct sk_buff *skb,
					  unsigned int th, int ip_proto,
					  unsigned int *off, __be16 *proto)
{
	const __be16 *greh;
	__be16 flags;

	switch (ip_proto) {
	case IPPROTO_IPIP:
		*off = th;
		*proto = htons(ETH_P_IP);
		return true;
	case IPPROTO_IPV6:
		*off = th;
		*proto = htons(ETH_P_IPV6);
		return true;
	case IPPROTO_GRE:
		if (!pskb_may_pull(skb, th + 4))
			return false;
		greh = (const void *)(skb->data + th);
		flags = greh[0];
		/* As gre_parse_header(): no routing, version 0
		 * (RFC 2784 2.1); checksum, key and sequence number
		 * (RFC 2890) are 4 bytes each.
		 */
		if (flags & (GRE_VERSION | GRE_ROUTING))
			return false;
		*proto = greh[1];
		*off = th + 4 + (flags & GRE_CSUM ? 4 : 0) +
		       (flags & GRE_KEY ? 4 : 0) + (flags & GRE_SEQ ? 4 : 0);
		if (*proto == htons(ETH_P_TEB))
			return virtio_net_skip_teb(skb, off, proto);
		return true;
	case IPPROTO_UDP:
		return virtio_net_udp_tnl_inner(skb, th, off, proto) > 0;
	default:
		return false;
	}
}

static inline bool
virtio_net_csum_partial_ok(struct sk_buff *skb, bool has_eth,
			   u8 hdr_gso_type)
{
	unsigned int thoff, inner;
	int nhoff, ip_proto;
	__be16 proto;

	if (!virtio_net_l3_start(skb, has_eth, &nhoff, &proto))
		return false;

	/* Here only: virtio_net_l3_start() is shared with the UDP tunnel
	 * GSO checks, and a tunnel GSO packet behind NSH is not one the
	 * stack segments.
	 */
	if (proto == htons(ETH_P_NSH) &&
	    !virtio_net_nsh_l3_start(skb, &nhoff, &proto))
		return false;

	if (virtio_net_csum_partial_ok_at_offset(skb, hdr_gso_type, nhoff,
						 proto))
		return true;

	/* A guest without tunnel offload, but with NETIF_F_HW_CSUM, leaves
	 * the inner checksum of IPIP, GRE or UDP tunnel packets partial:
	 * csum_start is at the inner transport header, behind the outer
	 * one.  That is not a mismatch, so look one encapsulation deep.
	 * Not for GSO, where segmentation would need the tunnel GSO type.
	 */
	if ((hdr_gso_type & ~VIRTIO_NET_HDR_GSO_ECN) != VIRTIO_NET_HDR_GSO_NONE ||
	    !virtio_net_l4_start(skb, nhoff, proto, &thoff, &ip_proto) ||
	    !virtio_net_encap_inner(skb, thoff, ip_proto, &inner, &proto))
		return false;

	return virtio_net_csum_partial_ok_at_offset(skb, hdr_gso_type, inner,
						   proto);
}

/*
 * Handle a packet whose checksum metadata does not match the packet:
 * GSO packets are dropped, as segmentation needs one checksum per
 * segment; others are completed in software.
 */
static inline int __virtio_net_resolve_csum_partial_mismatch(struct sk_buff *skb)
{
	if (skb_is_gso(skb))
		return -EINVAL;

	return skb_checksum_help(skb) ?: 1;
}

static inline int __virtio_net_hdr_to_skb(struct sk_buff *skb,
					  const struct virtio_net_hdr *hdr,
					  bool little_endian, u8 hdr_gso_type)
{
	unsigned int nh_min_len = sizeof(struct iphdr);
	unsigned int gso_type = 0;
	unsigned int thlen = 0;
	unsigned int p_off = 0;
	unsigned int ip_proto;

	if (hdr_gso_type != VIRTIO_NET_HDR_GSO_NONE) {
		switch (hdr_gso_type & ~VIRTIO_NET_HDR_GSO_ECN) {
		case VIRTIO_NET_HDR_GSO_TCPV4:
			gso_type = SKB_GSO_TCPV4;
			ip_proto = IPPROTO_TCP;
			thlen = sizeof(struct tcphdr);
			break;
		case VIRTIO_NET_HDR_GSO_TCPV6:
			gso_type = SKB_GSO_TCPV6;
			ip_proto = IPPROTO_TCP;
			thlen = sizeof(struct tcphdr);
			nh_min_len = sizeof(struct ipv6hdr);
			break;
		case VIRTIO_NET_HDR_GSO_UDP:
			gso_type = SKB_GSO_UDP;
			ip_proto = IPPROTO_UDP;
			thlen = sizeof(struct udphdr);
			break;
		case VIRTIO_NET_HDR_GSO_UDP_L4:
			gso_type = SKB_GSO_UDP_L4;
			ip_proto = IPPROTO_UDP;
			thlen = sizeof(struct udphdr);
			break;
		default:
			return -EINVAL;
		}

		if (hdr_gso_type & VIRTIO_NET_HDR_GSO_ECN)
			gso_type |= SKB_GSO_TCP_ECN;

		if (hdr->gso_size == 0)
			return -EINVAL;
	}

	skb_reset_mac_header(skb);

	if (hdr->flags & VIRTIO_NET_HDR_F_NEEDS_CSUM) {
		u32 start = __virtio16_to_cpu(little_endian, hdr->csum_start);
		u32 off = __virtio16_to_cpu(little_endian, hdr->csum_offset);
		u32 needed = start + max_t(u32, thlen, off + sizeof(__sum16));

		if (!pskb_may_pull(skb, needed))
			return -EINVAL;

		if (!skb_partial_csum_set(skb, start, off))
			return -EINVAL;
		if (skb_transport_offset(skb) < nh_min_len)
			return -EINVAL;

		nh_min_len = skb_transport_offset(skb);
		p_off = nh_min_len + thlen;
		if (!pskb_may_pull(skb, p_off))
			return -EINVAL;
	} else if (gso_type) {
		/* gso packets without NEEDS_CSUM do not set transport_offset.
		 * probe and drop if does not match one of the above types.
		 */
		struct flow_keys_basic keys;

		if (!skb->protocol) {
			skb->protocol = dev_parse_header_protocol(skb);
			if (!skb->protocol)
				virtio_net_hdr_set_proto(skb, hdr);
		}
retry:
		if (!skb_flow_dissect_flow_keys_basic(NULL, skb, &keys,
						      NULL, 0, 0, 0,
						      0)) {
			/* UFO does not specify ipv4 or 6: try both */
			if (gso_type & SKB_GSO_UDP &&
			    skb->protocol == htons(ETH_P_IP)) {
				skb->protocol = htons(ETH_P_IPV6);
				goto retry;
			}
			return -EINVAL;
		}

		p_off = keys.control.thoff + thlen;
		if (!pskb_may_pull(skb, p_off) ||
		    keys.basic.ip_proto != ip_proto ||
		    !virtio_net_hdr_match_proto(keys.basic.n_proto,
						hdr_gso_type))
			return -EINVAL;

		skb_set_transport_header(skb, keys.control.thoff);
	}

	if (hdr_gso_type != VIRTIO_NET_HDR_GSO_NONE) {
		u16 gso_size = __virtio16_to_cpu(little_endian, hdr->gso_size);
		unsigned int nh_off = p_off;
		struct skb_shared_info *shinfo = skb_shinfo(skb);

		switch (gso_type & ~SKB_GSO_TCP_ECN) {
		case SKB_GSO_UDP:
			/* UFO may not include transport header in gso_size. */
			nh_off -= thlen;
			break;
		case SKB_GSO_UDP_L4:
			if (!(hdr->flags & VIRTIO_NET_HDR_F_NEEDS_CSUM))
				return -EINVAL;
			if (skb->csum_offset != offsetof(struct udphdr, check))
				return -EINVAL;
			if (skb->len - p_off > gso_size * UDP_MAX_SEGMENTS)
				return -EINVAL;
			if (gso_type != SKB_GSO_UDP_L4)
				return -EINVAL;
			break;
		case SKB_GSO_TCPV4:
		case SKB_GSO_TCPV6:
			if (skb->ip_summed == CHECKSUM_PARTIAL &&
			    skb->csum_offset != offsetof(struct tcphdr, check))
				return -EINVAL;

			BUILD_BUG_ON(TCP_MIN_GSO_SIZE * GSO_MAX_SEGS < GSO_MAX_SIZE);
			gso_size = max(gso_size, TCP_MIN_GSO_SIZE);
			break;
		}

		/* Kernel has a special handling for GSO_BY_FRAGS. */
		if (gso_size == GSO_BY_FRAGS)
			return -EINVAL;

		/* Too small packets are not really GSO ones. */
		if (skb->len - nh_off > gso_size) {
			shinfo->gso_size = gso_size;
			shinfo->gso_type = gso_type;

			/* Header must be checked, and gso_segs computed. */
			shinfo->gso_type |= SKB_GSO_DODGY;
			shinfo->gso_segs = 0;
		}
	}

	return 0;
}

/*
 * @can_validate: false when the caller cannot tell how the frame will
 * be parsed.  The checksum metadata is then handled as if it did not
 * match.
 * @has_eth: the frame starts with an Ethernet header, see
 * virtio_net_l3_start().
 *
 * Return value:
 * 0 - success
 * >0 - checksum was completed in software (slow path)
 * <0 - failure
 */
static inline int
virtio_net_hdr_to_skb_checked(struct sk_buff *skb,
			      const struct virtio_net_hdr *hdr,
			      bool can_validate, bool has_eth,
			      bool little_endian)
{
	int ret = __virtio_net_hdr_to_skb(skb, hdr, little_endian,
					  hdr->gso_type);
	__be16 old_protocol;

	if (ret < 0)
		return ret;

	old_protocol = skb->protocol;
	/* Failsafe: a namespace opted out of the validation, trust the
	 * checksum metadata as before.  Checked here, once per packet, and
	 * in virtio_net_hdr_tnl_to_skb(); the helpers below do not.
	 */
	if (likely(skb->ip_summed != CHECKSUM_PARTIAL ||
		   virtio_net_hdr_validate_disabled(skb) ||
		   (can_validate &&
		    virtio_net_csum_partial_ok(skb, has_eth, hdr->gso_type))))
		return 0;

	/*
	 * Here we do not trust the checksum metadata.
	 * __virtio_net_hdr_to_skb set the transport header to csum_start
	 * from virtio hdr: unset it, so that it is probed later.  Not the
	 * value from before, which on an skb recycled by napi_reuse_skb()
	 * is the previous frame's.
	 */
	skb_unset_transport_header(skb);
	/* virtio_net_l3_start() may have filled in skb->protocol from a
	 * frame that then failed: leave the protocol as the caller had it.
	 */
	skb->protocol = old_protocol;

	return __virtio_net_resolve_csum_partial_mismatch(skb);
}

static inline int virtio_net_hdr_to_skb(struct sk_buff *skb,
					const struct virtio_net_hdr *hdr,
					bool has_eth, bool little_endian)
{
	return virtio_net_hdr_to_skb_checked(skb, hdr, true, has_eth,
					     little_endian);
}

/* This function must be called after virtio_net_hdr_from_skb(). */
static inline void __virtio_net_set_hdrlen(const struct sk_buff *skb,
					   struct virtio_net_hdr *hdr,
					   bool little_endian)
{
	u16 hdr_len;

	hdr_len = skb_transport_offset(skb);

	if (hdr->gso_type == VIRTIO_NET_HDR_GSO_UDP_L4)
		hdr_len += sizeof(struct udphdr);
	else
		hdr_len += tcp_hdrlen(skb);

	hdr->hdr_len = __cpu_to_virtio16(little_endian, hdr_len);
}

/* This function must be called after virtio_net_hdr_from_skb(). */
static inline void __virtio_net_set_tnl_hdrlen(const struct sk_buff *skb,
					       struct virtio_net_hdr *hdr)
{
	u16 hdr_len;

	hdr_len = skb_inner_transport_offset(skb);

	if (hdr->gso_type == VIRTIO_NET_HDR_GSO_UDP_L4)
		hdr_len += sizeof(struct udphdr);
	else
		hdr_len += inner_tcp_hdrlen(skb);

	hdr->hdr_len = __cpu_to_virtio16(true, hdr_len);
}

static inline int virtio_net_hdr_from_skb(const struct sk_buff *skb,
					  struct virtio_net_hdr *hdr,
					  bool little_endian,
					  bool has_data_valid,
					  int vlan_hlen)
{
	memset(hdr, 0, sizeof(*hdr));   /* no info leak */

	if (skb_is_gso(skb)) {
		struct skb_shared_info *sinfo = skb_shinfo(skb);

		/* This is a hint as to how much should be linear. */
		hdr->hdr_len = __cpu_to_virtio16(little_endian,
						 skb_headlen(skb));
		hdr->gso_size = __cpu_to_virtio16(little_endian,
						  sinfo->gso_size);
		if (sinfo->gso_type & SKB_GSO_TCPV4)
			hdr->gso_type = VIRTIO_NET_HDR_GSO_TCPV4;
		else if (sinfo->gso_type & SKB_GSO_TCPV6)
			hdr->gso_type = VIRTIO_NET_HDR_GSO_TCPV6;
		else if (sinfo->gso_type & SKB_GSO_UDP_L4)
			hdr->gso_type = VIRTIO_NET_HDR_GSO_UDP_L4;
		else
			return -EINVAL;
		if (sinfo->gso_type & SKB_GSO_TCP_ECN)
			hdr->gso_type |= VIRTIO_NET_HDR_GSO_ECN;
	} else
		hdr->gso_type = VIRTIO_NET_HDR_GSO_NONE;

	if (skb->ip_summed == CHECKSUM_PARTIAL) {
		hdr->flags = VIRTIO_NET_HDR_F_NEEDS_CSUM;
		hdr->csum_start = __cpu_to_virtio16(little_endian,
			skb_checksum_start_offset(skb) + vlan_hlen);
		hdr->csum_offset = __cpu_to_virtio16(little_endian,
				skb->csum_offset);
	} else if (has_data_valid &&
		   skb->ip_summed == CHECKSUM_UNNECESSARY) {
		hdr->flags = VIRTIO_NET_HDR_F_DATA_VALID;
	} /* else everything is zero */

	return 0;
}

static inline unsigned int virtio_l3min(bool is_ipv6)
{
	return is_ipv6 ? sizeof(struct ipv6hdr) : sizeof(struct iphdr);
}

/* Do the tunnel offsets match the outer headers in the frame?
 * The L3 header the tunnel claims must be the one the frame
 * carries, with UDP following it at @outer_th.
 */
static inline bool
virtio_net_tnl_offsets_ok(struct sk_buff *skb, bool has_eth, bool outer_isv6,
			  unsigned int outer_th, int *outer_nh)
{
	int nhoff;
	__be16 proto;
	unsigned int thoff;
	int ip_proto;

	if (!virtio_net_l3_start(skb, has_eth, &nhoff, &proto))
		return false;
	if (outer_isv6 != (proto == htons(ETH_P_IPV6)))
		return false;
	if (!virtio_net_l4_start(skb, nhoff, proto, &thoff, &ip_proto))
		return false;

	*outer_nh = nhoff;
	return ip_proto == IPPROTO_UDP && outer_th == thoff;
}

/* RFC 8200 8.1: with a Routing header the pseudo-header carries the
 * final destination, which at the sender is the last element of that
 * header.  A type 2 header has one address (RFC 6275 6.4.1) and the
 * segment routing header lists the last segment first (RFC 8754 2), so
 * for both it is the address behind the fixed part.  Other types are
 * not followed.
 */
static inline int
virtio_net_ip6_final_dst(struct sk_buff *skb, unsigned int nhoff,
			 struct in6_addr *dst)
{
	unsigned int start = nhoff + sizeof(struct ipv6hdr);
	unsigned int off = nhoff;
	const struct ipv6hdr *ip6h;
	struct ipv6_opt_hdr _hp;
	struct ipv6hdr _ip6h;
	bool found = false;
	int cnt = 0;
	u8 nexthdr;

	BUILD_BUG_ON(offsetof(struct rt2_hdr, addr) !=
		     offsetof(struct ipv6_sr_hdr, segments));

	ip6h = skb_header_pointer(skb, nhoff, sizeof(_ip6h), &_ip6h);
	if (!ip6h)
		return -EINVAL;
	nexthdr = ip6h->nexthdr;

	/* Walk every extension header, not to the first Routing header
	 * as ipv6_find_hdr() would: with two that both have segments
	 * left there is no one final destination to take, and RFC 8200
	 * 4.1 has a Routing header occur once at most, so drop it.  One
	 * with no segments left names no other destination than the
	 * IPv6 header does.
	 */
	while (ipv6_ext_hdr(nexthdr) && nexthdr != NEXTHDR_NONE) {
		const struct ipv6_opt_hdr *hp;
		unsigned int len;

		if (++cnt > IP6_MAX_EXT_HDRS_CNT)
			return -EINVAL;
		hp = skb_header_pointer(skb, start, sizeof(_hp), &_hp);
		if (!hp)
			return -EINVAL;
		if (nexthdr == NEXTHDR_FRAGMENT)
			len = sizeof(struct frag_hdr);
		else if (nexthdr == NEXTHDR_AUTH)
			len = ipv6_authlen(hp);
		else
			len = ipv6_optlen(hp);

		if (nexthdr == NEXTHDR_ROUTING) {
			const struct ipv6_rt_hdr *rh;
			struct ipv6_rt_hdr _rh;

			rh = skb_header_pointer(skb, start, sizeof(_rh), &_rh);
			if (!rh)
				return -EINVAL;
			if (rh->segments_left) {
				if (found)
					return -EINVAL;
				if (rh->type != IPV6_SRCRT_TYPE_2 &&
				    rh->type != IPV6_SRCRT_TYPE_4)
					return -EINVAL;
				if (len < sizeof(struct rt2_hdr))
					return -EINVAL;
				found = true;
				off = start;
			}
		}
		nexthdr = hp->nexthdr;
		start += len;
	}

	if (!found)
		return skb_copy_bits(skb, nhoff +
				     offsetof(struct ipv6hdr, daddr),
				     dst, sizeof(*dst));
	return skb_copy_bits(skb, off + offsetof(struct rt2_hdr, addr),
			     dst, sizeof(*dst));
}

/* Is the inner network header where the tunnel header puts it?
 * inner_nh_offset is a sender claim; an inner packet can carry
 * something that parses as a valid L3 header at the claimed offset
 * while the real one, and so the real transport header, is elsewhere.
 * For the IANA ports of VXLAN and GENEVE the real offset follows from
 * the tunnel header, so check the claim against it.  Other ports
 * cannot be told apart here, and are left as they are.
 */
static inline bool
virtio_net_tnl_inner_nh_ok(struct sk_buff *skb, unsigned int outer_th,
			   unsigned int inner_nh, __be16 inner_proto)
{
	unsigned int off;
	__be16 proto;
	int ret;

	ret = virtio_net_udp_tnl_inner(skb, outer_th, &off, &proto);
	if (ret <= 0)
		return !ret;
	return off == inner_nh && proto == inner_proto;
}

/* Fill in the outer UDP checksum of a tunnel packet that is not GSO.
 * While the inner checksum is still CHECKSUM_PARTIAL this is local
 * checksum offload, as udp_set_csum() does for udp_tunnel_xmit_skb(),
 * and needs the transport header at @outer_th; @nhoff is the outer
 * network header virtio_net_tnl_offsets_ok() found.  Once the inner
 * checksum has been completed the datagram is summed in full.
 *
 * The pseudo-header comes from the frame, not from the seed the sender
 * put in uh->check: the addresses of the outer IP header, or the final
 * destination in an IPv6 Routing header, and the length of the UDP
 * header, which skb->len exceeds when the frame is padded.
 *
 * udp_set_csum() itself is not used: it is built with CONFIG_INET,
 * which virtio_net does not depend on.
 *
 * Returns 1 if the inner checksum had to be completed in software, as
 * virtio_net_hdr_tnl_to_skb() does, 0 otherwise, <0 on failure.
 */
static inline int
virtio_net_tnl_set_outer_csum(struct sk_buff *skb, bool outer_isv6,
			      int nhoff, unsigned int outer_th)
{
	struct in6_addr daddr6;
	struct udphdr *uh;
	__wsum csum;
	int len, err;
	int ret = 0;

	if (outer_isv6 && virtio_net_ip6_final_dst(skb, nhoff, &daddr6))
		return -EINVAL;

	err = skb_ensure_writable(skb, outer_th + sizeof(*uh));
	if (err)
		return err;

	/* len is from the frame: bound it before it is used. */
	uh = (struct udphdr *)(skb->data + outer_th);
	len = ntohs(uh->len);
	if (len < sizeof(*uh) || len > skb->len - outer_th)
		return -EINVAL;

	/* lco_csum() takes the inner checksum, once completed, to cancel
	 * out of the outer sum.  That holds when the inner sum ends where
	 * the datagram ends, and an even number of bytes after the UDP
	 * header.  The offsets are the sender's and the frame can be
	 * padded: if either fails, complete the inner checksum first.
	 */
	if (skb->ip_summed == CHECKSUM_PARTIAL &&
	    ((skb_checksum_start_offset(skb) - outer_th) & 1 ||
	     outer_th + len != skb->len)) {
		err = skb_checksum_help(skb);
		if (err)
			return err;
		uh = (struct udphdr *)(skb->data + outer_th);
		ret = 1;
	}

	uh->check = 0;
	if (skb->ip_summed == CHECKSUM_PARTIAL) {
		csum = lco_csum(skb);
	} else {
		/* Sum the datagram alone: uh->len, not skb->len - outer_th,
		 * which also counts non-zero Ethernet padding and so
		 * miscomputes the outer checksum.
		 */
		csum = skb_checksum(skb, outer_th, len, 0);
	}

	if (outer_isv6) {
		const struct ipv6hdr *ip6h = (void *)(skb->data + nhoff);

		uh->check = udp_v6_check(len, &ip6h->saddr, &daddr6, csum);
	} else {
		const struct iphdr *iph = (void *)(skb->data + nhoff);

		uh->check = udp_v4_check(len, iph->saddr, iph->daddr, csum);
	}
	if (uh->check == 0)
		uh->check = CSUM_MANGLED_0;

	return ret;
}

/*
 * Return value:
 * 0 - success
 * >0 - checksum was completed in software (slow path)
 * <0 - failure
 */
static inline int
virtio_net_hdr_tnl_to_skb(struct sk_buff *skb,
			  const struct virtio_net_hdr_v1_hash_tunnel *vhdr,
			  bool has_eth,
			  bool tnl_hdr_negotiated,
			  bool tnl_csum_negotiated,
			  bool little_endian)
{
	const struct virtio_net_hdr *hdr = (const struct virtio_net_hdr *)vhdr;
	unsigned int inner_nh, outer_th, inner_th;
	unsigned int inner_l3min, outer_l3min;
	u8 gso_inner_type, gso_tunnel_type;
	__be16 inner_proto;
	bool outer_isv6, inner_isv6;
	int outer_nh;
	int ret;

	gso_tunnel_type = hdr->gso_type & VIRTIO_NET_HDR_GSO_UDP_TUNNEL;
	if (!gso_tunnel_type)
		return virtio_net_hdr_to_skb(skb, hdr, has_eth, little_endian);

	/* Tunnel not supported/negotiated, but the hdr asks for it. */
	if (!tnl_hdr_negotiated)
		return -EINVAL;
	if (hdr->flags & VIRTIO_NET_HDR_F_UDP_TUNNEL_CSUM &&
	    !tnl_csum_negotiated)
		return -EINVAL;

	/* Either ipv4 or ipv6. */
	if (gso_tunnel_type == VIRTIO_NET_HDR_GSO_UDP_TUNNEL)
		return -EINVAL;

	/* The UDP tunnel must carry a GSO packet, but no UFO. */
	gso_inner_type = hdr->gso_type & ~(VIRTIO_NET_HDR_GSO_ECN |
					   VIRTIO_NET_HDR_GSO_UDP_TUNNEL);
	if (!gso_inner_type || gso_inner_type == VIRTIO_NET_HDR_GSO_UDP)
		return -EINVAL;

	/* Rely on csum being present. */
	if (!(hdr->flags & VIRTIO_NET_HDR_F_NEEDS_CSUM))
		return -EINVAL;

	/* Validate offsets. */
	outer_isv6 = gso_tunnel_type & VIRTIO_NET_HDR_GSO_UDP_TUNNEL_IPV6;
	inner_isv6 = gso_inner_type == VIRTIO_NET_HDR_GSO_TCPV6;
	inner_l3min = virtio_l3min(inner_isv6);
	outer_l3min = ETH_HLEN + virtio_l3min(outer_isv6);

	inner_th = __virtio16_to_cpu(true, hdr->csum_start);
	inner_nh = le16_to_cpu(vhdr->inner_nh_offset);
	outer_th = le16_to_cpu(vhdr->outer_th_offset);
	if (outer_th < outer_l3min ||
	    inner_nh < outer_th + sizeof(struct udphdr) ||
	    inner_th < inner_nh + inner_l3min)
		return -EINVAL;

	/* Let the basic parsing deal with plain GSO features. */
	ret = __virtio_net_hdr_to_skb(skb, hdr, true,
				      hdr->gso_type & ~gso_tunnel_type);
	if (ret)
		return ret;

	if (!virtio_net_tnl_offsets_ok(skb, has_eth, outer_isv6, outer_th,
				       &outer_nh))
		return -EINVAL;

	/* In case of USO, the inner protocol is still unknown and
	 * `inner_isv6` is just a guess, additional parsing is needed.
	 * The previous validation ensures that accessing an ipv4 inner
	 * network header is safe.
	 */
	if (gso_inner_type == VIRTIO_NET_HDR_GSO_UDP_L4) {
		struct iphdr *iphdr = (struct iphdr *)(skb->data + inner_nh);

		inner_isv6 = iphdr->version == 6;
		inner_l3min = virtio_l3min(inner_isv6);
		if (inner_th < inner_nh + inner_l3min)
			return -EINVAL;
	}

	inner_proto = inner_isv6 ? htons(ETH_P_IPV6) : htons(ETH_P_IP);

	/* NEEDS_CSUM is set, so this is CHECKSUM_PARTIAL. */
	if (unlikely(!virtio_net_hdr_validate_disabled(skb) &&
		     (!virtio_net_tnl_inner_nh_ok(skb, outer_th, inner_nh,
						 inner_proto) ||
		      !virtio_net_csum_partial_ok_at_offset(skb, gso_inner_type,
							    inner_nh,
							    inner_proto)))) {
		/* __virtio_net_hdr_to_skb set the transport header to
		 * csum_start: unset it, as virtio_net_hdr_to_skb_checked()
		 * does.
		 */
		skb_unset_transport_header(skb);

		ret = __virtio_net_resolve_csum_partial_mismatch(skb);
		if (ret > 0 && hdr->flags & VIRTIO_NET_HDR_F_UDP_TUNNEL_CSUM) {
			int err = virtio_net_tnl_set_outer_csum(skb, outer_isv6,
								outer_nh,
								outer_th);

			if (err < 0)
				return err;
		}
		return ret;
	}

	skb_set_inner_protocol(skb, inner_proto);
	if (hdr->flags & VIRTIO_NET_HDR_F_UDP_TUNNEL_CSUM) {
		skb_shinfo(skb)->gso_type |= SKB_GSO_UDP_TUNNEL_CSUM;
	} else {
		skb_shinfo(skb)->gso_type |= SKB_GSO_UDP_TUNNEL;
	}

	skb->inner_transport_header = inner_th + skb_headroom(skb);
	skb->inner_network_header = inner_nh + skb_headroom(skb);
	skb->inner_mac_header = inner_nh + skb_headroom(skb);
	skb->transport_header = outer_th + skb_headroom(skb);
	skb->encapsulation = 1;

	if (!skb_is_gso(skb)) {
		/* Too small to segment.  Senders do tag small packets with
		 * GSO headers, e.g. packetdrill sets gso_type and gso_size
		 * with --mss, whatever the packet size.  Nothing consumes
		 * the seed the sender left in the outer uh->check without
		 * GSO, so compute the outer checksum if one was asked for.
		 */
		skb_shinfo(skb)->gso_type &= ~(SKB_GSO_UDP_TUNNEL_CSUM |
					       SKB_GSO_UDP_TUNNEL);
		if (hdr->flags & VIRTIO_NET_HDR_F_UDP_TUNNEL_CSUM) {
			ret = virtio_net_tnl_set_outer_csum(skb, outer_isv6,
							    outer_nh,
							    outer_th);
			if (ret < 0)
				return ret;
			/* The inner checksum was completed in software:
			 * nothing is left to offload in the inner packet,
			 * as on the mismatch path above.
			 */
			if (ret)
				skb->encapsulation = 0;
			return ret;
		}
	}

	return 0;
}

/* Checksum-related fields validation for the driver */
static inline int virtio_net_handle_csum_offload(struct sk_buff *skb,
						 struct virtio_net_hdr *hdr,
						 bool tnl_csum_negotiated)
{
	if (!(hdr->gso_type & VIRTIO_NET_HDR_GSO_UDP_TUNNEL)) {
		if (!(hdr->flags & VIRTIO_NET_HDR_F_DATA_VALID))
			return 0;

		skb->ip_summed = CHECKSUM_UNNECESSARY;
		if (!(hdr->flags & VIRTIO_NET_HDR_F_UDP_TUNNEL_CSUM))
			return 0;

		/* tunnel csum packets are invalid when the related
		 * feature has not been negotiated
		 */
		if (!tnl_csum_negotiated)
			return -EINVAL;
		skb->csum_level = 1;
		return 0;
	}

	/* DATA_VALID is mutually exclusive with NEEDS_CSUM, and GSO
	 * over UDP tunnel requires the latter
	 */
	if (hdr->flags & VIRTIO_NET_HDR_F_DATA_VALID)
		return -EINVAL;
	return 0;
}

/*
 * vlan_hlen always refers to the outermost MAC header. That also
 * means it refers to the only MAC header, if the packet does not carry
 * any encapsulation.
 */
static inline int
virtio_net_hdr_tnl_from_skb(const struct sk_buff *skb,
			    struct virtio_net_hdr_v1_hash_tunnel *vhdr,
			    bool tnl_hdr_negotiated,
			    bool little_endian,
			    int vlan_hlen,
			    bool has_data_valid,
			    bool feature_hdrlen)
{
	struct virtio_net_hdr *hdr = (struct virtio_net_hdr *)vhdr;
	unsigned int inner_nh, outer_th;
	int tnl_gso_type;
	int ret;

	tnl_gso_type = skb_shinfo(skb)->gso_type & (SKB_GSO_UDP_TUNNEL |
						    SKB_GSO_UDP_TUNNEL_CSUM);
	if (!tnl_gso_type) {
		ret = virtio_net_hdr_from_skb(skb, hdr, little_endian,
					      has_data_valid, vlan_hlen);
		if (ret)
			return ret;

		if (feature_hdrlen && hdr->hdr_len)
			__virtio_net_set_hdrlen(skb, hdr, little_endian);

		return ret;
	}

	/* Tunnel support not negotiated but skb ask for it. */
	if (!tnl_hdr_negotiated)
		return -EINVAL;

	vhdr->hash_hdr.hash_value_lo = 0;
	vhdr->hash_hdr.hash_value_hi = 0;
        vhdr->hash_hdr.hash_report = 0;
        vhdr->hash_hdr.padding = 0;

	/* Let the basic parsing deal with plain GSO features. */
	skb_shinfo(skb)->gso_type &= ~tnl_gso_type;
	ret = virtio_net_hdr_from_skb(skb, hdr, true, false, vlan_hlen);
	skb_shinfo(skb)->gso_type |= tnl_gso_type;
	if (ret)
		return ret;

	if (feature_hdrlen && hdr->hdr_len)
		__virtio_net_set_tnl_hdrlen(skb, hdr);

	/* skb->protocol is the VLAN protocol when the tag is in the
	 * packet data.
	 */
	if (vlan_get_protocol(skb) == htons(ETH_P_IPV6))
		hdr->gso_type |= VIRTIO_NET_HDR_GSO_UDP_TUNNEL_IPV6;
	else
		hdr->gso_type |= VIRTIO_NET_HDR_GSO_UDP_TUNNEL_IPV4;

	if (skb_shinfo(skb)->gso_type & SKB_GSO_UDP_TUNNEL_CSUM)
		hdr->flags |= VIRTIO_NET_HDR_F_UDP_TUNNEL_CSUM;

	/* Like csum_start, the offsets must account for a VLAN tag
	 * the caller inserts in the frame.
	 */
	inner_nh = skb->inner_network_header - skb_headroom(skb) + vlan_hlen;
	outer_th = skb->transport_header - skb_headroom(skb) + vlan_hlen;
	vhdr->inner_nh_offset = cpu_to_le16(inner_nh);
	vhdr->outer_th_offset = cpu_to_le16(outer_th);
	return 0;
}

#endif /* _LINUX_VIRTIO_NET_H */
