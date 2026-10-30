/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _NF_NETLINK_LOG_COMMON_H
#define _NF_NETLINK_LOG_COMMON_H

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
 * nfnetlink_put_hwaddr - Serialize the L2 hardware address into a netlink attribute.
 * @nlskb: netlink message to append the attribute to.
 * @skb: the packet whose hardware address is being serialized.
 * @indev: the input device; must equal @skb->dev.
 * @attr: netlink attribute type identifier.
 *
 * Extracts the MAC header from @skb using dev_parse_header() and appends
 * it as a netlink attribute of type @attr to @nlskb.
 *
 * UAPI NOTE: The attribute is serialized in a legacy container structure
 * (nfnl_msg_packet_hw) rather than a plain nla_put(hwaddr, len). The
 * hw_addrlen member in that structure is redundant -- userspace already
 * knows the size from the netlink attribute length -- but is retained
 * for ABI compatibility. nfnetlink_queue duplicates this layout; both
 * structs are layout-identical, so this one helper serves both.
 *
 * The maximum address length is 8 octets (MAX_ADDR_LEN / ETH_ALEN upper
 * bound), even though netlink itself supports longer addresses. This is a
 * limitation of the compound-structure ABI, not of netlink.
 *
 * This helper checks:
 *  - @skb->dev is non-NULL.
 *  - @indev is equal @skb->dev; dev_parse_header() dereferences
 *    dev->header_ops on skb->dev, so a mismatched device (e.g. egress
 *    device on an egress path) would parse the wrong L2 header.
 *  - L2 header is present.
 *
 * Return: -EMSGSIZE if the tailroom of the skb is insufficient to store
 * the attribute header and payload.
 */
static inline int
nfnetlink_put_hwaddr(struct sk_buff *nlskb,
		     const struct sk_buff *skb,
		     const struct net_device *indev,
		     u16 attr)
{
	char hw_addr[MAX_ADDR_LEN];
	unsigned int mac_len;
	int len;

	if (!skb->dev ||
	    indev != skb->dev ||
	    !skb_mac_header_was_set(skb))
		return 0;

	mac_len = skb_mac_header_len(skb);
	if (mac_len == 0)
		return 0;

	len = dev_parse_header(skb, hw_addr);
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
