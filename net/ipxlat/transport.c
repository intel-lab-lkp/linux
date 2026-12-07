// SPDX-License-Identifier: GPL-2.0
/*  IPXLAT - Stateless IP/ICMP Translation (SIIT) engine
 *
 *  Copyright (C) 2024- Alberto Leiva Popper <ydahhrk@gmail.com>
 *  Copyright (C) 2026- Mandelbit SRL
 *  Copyright (C) 2026- Daniel Gröber <dxld@darkboxed.org>
 *
 *  Author:	Alberto Leiva Popper <ydahhrk@gmail.com>
 *		Antonio Quartulli <antonio@mandelbit.com>
 *		Daniel Gröber <dxld@darkboxed.org>
 *		Ralf Lici <ralf@mandelbit.com>
 */

#include <net/ip.h>
#include <net/ip6_checksum.h>

#include "transport.h"

int ipxlat_set_partial_csum(struct sk_buff *skb, u16 csum_offset)
{
	if (likely(skb_partial_csum_set(skb, skb_transport_offset(skb),
					csum_offset)))
		return 0;
	return -EINVAL;
}

/* sums of only the address terms of the IPv6 and IPv4 pseudo-headers */
static __wsum ipxlat_pseudohdr6_csum(const struct ipv6hdr *hdr)
{
	return ~csum_unfold(csum_ipv6_magic(&hdr->saddr, &hdr->daddr, 0, 0, 0));
}

static __wsum ipxlat_pseudohdr4_csum(const struct iphdr *hdr)
{
	return csum_tcpudp_nofold(hdr->saddr, hdr->daddr, 0, 0, 0);
}

__sum16 ipxlat_46_update_l4_csum(__sum16 csum16, const struct iphdr *in_ip4,
				 const struct ipv6hdr *out_ip6)
{
	__wsum csum;

	csum = ~csum_unfold(csum16);

	/* only address terms change for TCP and UDP */
	csum = csum_sub(csum, ipxlat_pseudohdr4_csum(in_ip4));
	csum = csum_add(csum, ipxlat_pseudohdr6_csum(out_ip6));
	return csum_fold(csum);
}

__sum16 ipxlat_46_update_l4_seed(__sum16 seed, const struct iphdr *in_ip4,
				 const struct ipv6hdr *out_ip6)
{
	__wsum csum = csum_unfold(seed);

	csum = csum_sub(csum, ipxlat_pseudohdr4_csum(in_ip4));
	csum = csum_add(csum, ipxlat_pseudohdr6_csum(out_ip6));
	return ~csum_fold(csum);
}

__sum16 ipxlat_64_update_l4_seed(__sum16 seed, const struct ipv6hdr *in_ip6,
				 const struct iphdr *out_ip4)
{
	__wsum csum = csum_unfold(seed);

	csum = csum_sub(csum, ipxlat_pseudohdr6_csum(in_ip6));
	csum = csum_add(csum, ipxlat_pseudohdr4_csum(out_ip4));
	return ~csum_fold(csum);
}

__sum16 ipxlat_64_update_l4_csum(__sum16 csum16, const struct ipv6hdr *in_ip6,
				 const struct iphdr *out_ip4)
{
	__wsum csum;

	csum = ~csum_unfold(csum16);

	/* only address terms change for TCP and UDP */
	csum = csum_sub(csum, ipxlat_pseudohdr6_csum(in_ip6));
	csum = csum_add(csum, ipxlat_pseudohdr4_csum(out_ip4));
	return csum_fold(csum);
}

__sum16 ipxlat_l4_csum_ipv6(const struct in6_addr *saddr,
			    const struct in6_addr *daddr,
			    const struct sk_buff *skb, unsigned int l4_off,
			    unsigned int l4_len, u8 proto)
{
	return csum_ipv6_magic(saddr, daddr, l4_len, proto,
			       skb_checksum(skb, l4_off, l4_len, 0));
}

static int ipxlat_ensure_tailroom(struct sk_buff *skb, const unsigned int grow)
{
	if (!grow || skb_tailroom(skb) >= grow)
		return 0;

	/* tail growth may reallocate backing storage and move skb data */
	return pskb_expand_head(skb, 0, grow - skb_tailroom(skb), GFP_ATOMIC);
}

int ipxlat_icmp_relayout(struct sk_buff *skb,
			 const struct ipxlat_icmp_layout *layout)
{
	const unsigned int out_ext_off = layout->hdr_len +
					    layout->out_quote_len +
					    layout->out_pad_len;
	const unsigned int in_ext_off = layout->hdr_len +
					   layout->in_quote_len;
	const unsigned int new_len = out_ext_off +
				     layout->out_ext_len;
	const unsigned int old_len = skb->len;
	unsigned int grow = 0;
	int err;

	/* reserve tailroom before extending the translated layout */
	if (unlikely(new_len > old_len)) {
		grow = new_len - old_len;

		err = ipxlat_ensure_tailroom(skb, grow);
		if (unlikely(err))
			return err;

		__skb_put(skb, grow);
	}

	if (unlikely(layout->out_ext_len))
		memmove(skb->data + out_ext_off, skb->data + in_ext_off,
			layout->out_ext_len);

	if (unlikely(layout->out_pad_len))
		memset(skb->data + layout->hdr_len + layout->out_quote_len,
		       0, layout->out_pad_len);

	if (unlikely(new_len < old_len)) {
		err = pskb_trim(skb, new_len);
		if (unlikely(err))
			return err;
	}

	return 0;
}

int ipxlat_finalize_offload(struct sk_buff *skb, u8 l4_proto, bool is_fragment,
			    u32 gso_from, u32 gso_to)
{
	struct skb_shared_info *shinfo;
	bool preserve_l4_hash;

	if (unlikely(skb->ip_summed == CHECKSUM_COMPLETE))
		skb->ip_summed = CHECKSUM_NONE;

	if (!skb_is_gso(skb))
		goto out_hash;

	/* align with forwarding paths that reject LRO skbs before xmit */
	if (unlikely(skb_warn_if_lro(skb)))
		return -EINVAL;

	shinfo = skb_shinfo(skb);
	switch (l4_proto) {
	case IPPROTO_TCP:
		/* Segment payload size is unchanged by address-family
		 * translation so there's no need to touch gso_size.
		 * A fixed IP ID only means something for IPv4 segments.
		 */
		if (shinfo->gso_type & gso_from) {
			shinfo->gso_type &= ~(gso_from | SKB_GSO_TCP_FIXEDID);
			shinfo->gso_type |= gso_to;
		} else if (unlikely(!(shinfo->gso_type & gso_to))) {
			return -EINVAL;
		}
		break;
	case IPPROTO_UDP:
		break;
	case IPPROTO_ICMP:
		/* for ICMP there is no GSO transform: clear stale offload
		 * metadata so the stack treats it as a normal frame
		 */
		skb_gso_reset(skb);
		break;
	default:
		/* other GSO types need an explicit cross-family mapping */
		return -EINVAL;
	}

out_hash:
	preserve_l4_hash = !is_fragment &&
			   (l4_proto == IPPROTO_TCP || l4_proto == IPPROTO_UDP);
	if (likely(preserve_l4_hash))
		skb_clear_hash_if_not_l4(skb);
	else
		skb_clear_hash(skb);
	return 0;
}
