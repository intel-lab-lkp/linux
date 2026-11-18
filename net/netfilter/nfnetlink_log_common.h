/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _NF_NETLINK_LOG_COMMON_H
#define _NF_NETLINK_LOG_COMMON_H

#include <linux/netdevice.h>
#include <linux/skbuff.h>
#include <net/netlink.h>
#include <linux/netfilter/nfnetlink_queue.h>
#include <linux/netfilter/nfnetlink_log.h>

/* nfnetlink_log and nfnetlink_queue suffer from copypaste; avoid adding
 * more and place shared code here.
 */
static __always_inline void assert_nfqnl_nfunl_hdrs(void)
{
	struct nfulnl_msg_packet_hw phwu;
	struct nfqnl_msg_packet_hw phwq;

	BUILD_BUG_ON(sizeof(phwu) != sizeof(phwq));

#define X(memb) offsetof(struct nfulnl_msg_packet_hw, memb) != \
		offsetof(struct nfqnl_msg_packet_hw, memb)

	BUILD_BUG_ON(X(hw_addrlen));
	BUILD_BUG_ON(X(hw_addr));
#undef X
#define X(memb) sizeof(phwu.memb) != sizeof(phwq.memb)
	BUILD_BUG_ON(X(hw_addrlen));
#undef X
}

/**
 * nfnetlink_put_hwaddr - Serialize L2 hardware address into netlink attr
 *
 * @nlskb: netlink message to append the attribute to.
 * @skb: the packet whose hardware address is being serialized.
 * @indev: the input device that received @skb.
 * @attr: netlink attribute type identifier.
 *
 * Extracts the MAC header from @skb using @indev's header_ops and appends
 * it as a netlink attribute of type @attr to @nlskb.
 *
 * UAPI NOTE: The attribute is serialized in a legacy container structure
 * (nfulnl_msg_packet_hw / nfqnl_msg_packet_hw) rather than a plain
 * nla_put(hwaddr, len).
 * The hw_addrlen member in that structure is redundant -- userspace knows
 * the size from the netlink attribute length -- but is retained for ABI
 * compatibility. nfnetlink_queue duplicates this layout; both structs are
 * layout-identical, so this one helper serves both.
 *
 * The maximum address length is 8 octets, even though netlink itself
 * supports longer addresses. This is a limitation of the
 * compound-structure ABI (hw_addr[8] member).
 *
 * This helper checks:
 *  - @indev is non-NULL and implements header_ops->parse.
 *  - network_header is not below mac_header (encapsulation), so
 *    skb_mac_header_len() does not wrap.
 *  - L2 header is present and at least @indev's hard_header_len, so
 *    header_ops->parse does not read past a short or missing header.
 *
 * @indev, not @skb->dev, is used: @skb->dev may have been changed since
 * the packet was received, so it is not necessarily the device whose
 * header_ops can parse the L2 header.
 *
 * Return: 0 on success or if the attribute is skipped (no parser, no or
 * short L2 header, or empty address), -EMSGSIZE if the tailroom of the
 * skb is insufficient to store the attribute header and payload.
 */
static inline int
nfnetlink_put_hwaddr(struct sk_buff *nlskb,
		     const struct sk_buff *skb,
		     const struct net_device *indev,
		     u16 attr)
{
	const struct header_ops *header_ops;
	char hw_addr[MAX_ADDR_LEN];
	unsigned int mac_len;
	int len;

	if (!indev || !skb_mac_header_was_set(skb))
		return 0;

	header_ops = READ_ONCE(indev->header_ops);
	if (!header_ops || !header_ops->parse)
		return 0;

	/* encap (ip_encap, xfrm) can set network_header < mac_header:
	 * skb_mac_header_len() would wrap and bypass the checks below.
	 */
	if (skb->network_header < skb->mac_header)
		return 0;

	mac_len = skb_mac_header_len(skb);
	/* parse() reads fixed offsets sized for the full header
	 * (ipgre: min_header_len 0, reads offset 12..15).
	 */
	if (mac_len == 0 || mac_len < indev->hard_header_len)
		return 0;

	len = header_ops->parse(skb, indev, hw_addr);
	if (len > 0) {
		struct nfulnl_msg_packet_hw phw;
		const int max_hwlen = (int)sizeof(phw.hw_addr);

		assert_nfqnl_nfunl_hdrs();

		/* UAPI limitation, must clamp. */
		if (len > max_hwlen)
			len = max_hwlen;

		memset(&phw, 0, sizeof(phw));
		memcpy(phw.hw_addr, hw_addr, len);
		phw.hw_addrlen = htons(len);

		return nla_put(nlskb, attr, sizeof(phw), &phw);
	}

	return 0;
}
#endif
