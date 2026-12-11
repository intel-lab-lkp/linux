// SPDX-License-Identifier: GPL-2.0
/*
 * Microchip KSZ9897 register access through in-band management
 */

#include <linux/completion.h>
#include <linux/device.h>
#include <linux/dsa/ksz_common.h>
#include <linux/etherdevice.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/net.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_irq.h>
#include <linux/of_net.h>
#include <linux/platform_device.h>
#include <linux/random.h>
#include <linux/regmap.h>
#include <linux/rtnetlink.h>
#include <linux/skbuff.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>
#include <kunit/visibility.h>
#include <net/dsa.h>

#include "ksz_common.h"
#include "ksz_iba.h"
#include "ksz9477.h"
#include "ksz9477_reg.h"

#define KSZ_IBA_FORMAT			0x9800
#define KSZ_IBA_CODE_NORMAL		1
#define KSZ_IBA_MODE			1
#define KSZ_IBA_LENGTH			36
#define KSZ_IBA_FRAME_LENGTH		ETH_ZLEN
#define KSZ_IBA_RETRIES			3
#define KSZ_IBA_TIMEOUT			msecs_to_jiffies(800)
#define KSZ_IBA_TAIL_TAG_LENGTH		sizeof(__be16)
#define KSZ_IBA_RESPONSE_TAG_LENGTH	1
#define KSZ_IBA_TAIL_TAG_LOOKUP		BIT(10)

/*
 * IBA frame layout, excluding the Ethernet FCS. See the KSZ9897 data sheet,
 * "In-Band Management". Requests and bootstrap responses are padded to
 * ETH_ZLEN. Responses add one source-port byte once tail tagging is enabled.
 *
 *   0..5   destination MAC	18..19 format
 *   6..11  source MAC		20..21 reserved
 *   12..13 EtherType		22..23 response code
 *   14     mode		24..27 command/address
 *   15     sequence		28..31 value
 *   16..17 IBA length		32..59 padding, 60 source port
 */
#define KSZ_IBA_MODE_OFFSET		14
#define KSZ_IBA_SEQUENCE_OFFSET		15
#define KSZ_IBA_LENGTH_OFFSET		16
#define KSZ_IBA_FORMAT_OFFSET		18
#define KSZ_IBA_CODE_OFFSET		22
#define KSZ_IBA_COMMAND_OFFSET		24
#define KSZ_IBA_VALUE_OFFSET		28
#define KSZ_IBA_CMD_SHIFT		29
#define KSZ_IBA_CMD_BYTE_0		BIT(27)
#define KSZ_IBA_CMD_BYTE_1		BIT(26)
#define KSZ_IBA_CMD_BYTE_2		BIT(25)
#define KSZ_IBA_CMD_BYTE_3		BIT(24)
#define KSZ_IBA_CMD_16			(KSZ_IBA_CMD_BYTE_0 | \
					 KSZ_IBA_CMD_BYTE_1)
#define KSZ_IBA_CMD_32			(KSZ_IBA_CMD_16 | \
					 KSZ_IBA_CMD_BYTE_2 | \
					 KSZ_IBA_CMD_BYTE_3)
#define KSZ_IBA_ADDR_MASK		GENMASK(23, 0)

struct ksz_iba;

struct ksz_iba_regmap {
	struct ksz_iba *iba;
	unsigned int width;
};

struct ksz_iba {
	struct list_head list;
	struct platform_device *pdev;
	struct net_device *conduit;
	struct ksz_device *swdev;
	struct ksz_iba_regmap map[__KSZ_NUM_REGMAPS];
	struct packet_type packet_type;
	/* transfer_lock serialises register operations, which are
	 * request/response transactions sharing one sequence counter.
	 */
	struct mutex transfer_lock;
	/* response_lock protects waiting, expected_*, and response_value
	 * below against the receive path, which runs in softirq context.
	 */
	spinlock_t response_lock;
	struct completion response_done;
	u32 expected_command;
	u32 response_value;
	u8 destination[ETH_ALEN];
	u8 sequence;
	u8 expected_destination[ETH_ALEN];
	u8 expected_sequence;
	u8 tag_len;
	u32 cpu_port;
	bool expected_tail_tagging;
	bool waiting;
	bool tail_tagging;
	bool ptp_running;
	bool first;
	bool stopping;
	bool registered;
	bool packet_type_registered;
	bool conduit_opened;
	struct work_struct check_queue;
};

static LIST_HEAD(ksz_iba_instances);
static DEFINE_MUTEX(ksz_iba_instances_lock);

static const struct of_device_id ksz_iba_dt_ids[] = {
	{
		.compatible = "microchip,ksz9897-iba",
		.data = &ksz_switch_chips[KSZ9897],
	},
	{
		.compatible = "microchip,ksz9896-iba",
		.data = &ksz_switch_chips[KSZ9896],
	},
	{
		.compatible = "microchip,ksz9567-iba",
		.data = &ksz_switch_chips[KSZ9567],
	},
	{
		.compatible = "microchip,ksz8567-iba",
		.data = &ksz_switch_chips[KSZ8567],
	},
	{
		.compatible = "microchip,ksz9477-iba",
		.data = &ksz_switch_chips[KSZ9477],
	},
	{
		.compatible = "microchip,ksz9563-iba",
		.data = &ksz_switch_chips[KSZ9563],
	},
	{
		.compatible = "microchip,ksz8563-iba",
		.data = &ksz_switch_chips[KSZ8563],
	},
	{ }
};
MODULE_DEVICE_TABLE(of, ksz_iba_dt_ids);

static const struct regmap_config ksz_iba_regmap_config[] = {
	[KSZ_REGMAP_8] = {
		.name = "8",
		.reg_bits = 16,
		.val_bits = 8,
		.reg_stride = 1,
		.max_register = U16_MAX,
		.cache_type = REGCACHE_NONE,
		.lock = ksz_regmap_lock,
		.unlock = ksz_regmap_unlock,
	},
	[KSZ_REGMAP_16] = {
		.name = "16",
		.reg_bits = 16,
		.val_bits = 16,
		.reg_stride = 1,
		.max_register = U16_MAX,
		.cache_type = REGCACHE_NONE,
		.lock = ksz_regmap_lock,
		.unlock = ksz_regmap_unlock,
	},
	[KSZ_REGMAP_32] = {
		.name = "32",
		.reg_bits = 16,
		.val_bits = 32,
		.reg_stride = 1,
		.max_register = U16_MAX,
		.cache_type = REGCACHE_NONE,
		.lock = ksz_regmap_lock,
		.unlock = ksz_regmap_unlock,
	},
};

static u32 ksz_iba_size(unsigned int width, u32 reg)
{
	switch (width) {
	case 8:
		return KSZ_IBA_CMD_BYTE_0 >> (reg & 3);
	case 16:
		if (reg & 2)
			return KSZ_IBA_CMD_16 >> 2;
		if (reg & 1)
			return KSZ_IBA_CMD_16 >> 1;
		return KSZ_IBA_CMD_16;
	default:
		return KSZ_IBA_CMD_32;
	}
}

VISIBLE_IF_KUNIT
u32 ksz_iba_encode(unsigned int width, u32 reg, u32 value)
{
	switch (width) {
	case 8:
		return (value & 0xff) << ((3 - (reg & 3)) * 8);
	case 16:
		value &= 0xffff;
		if (!(reg & 2))
			value <<= (reg & 1) ? 8 : 16;
		return value;
	default:
		return value;
	}
}
EXPORT_SYMBOL_IF_KUNIT(ksz_iba_encode);

VISIBLE_IF_KUNIT
u32 ksz_iba_decode(unsigned int width, u32 reg, u32 value)
{
	switch (width) {
	case 8:
		return (value >> ((3 - (reg & 3)) * 8)) & 0xff;
	case 16:
		if (!(reg & 2))
			value >>= (reg & 1) ? 8 : 16;
		return value & 0xffff;
	default:
		return value;
	}
}
EXPORT_SYMBOL_IF_KUNIT(ksz_iba_decode);

VISIBLE_IF_KUNIT
u32 ksz_iba_command(unsigned int operation, unsigned int width, u32 reg)
{
	return (operation << KSZ_IBA_CMD_SHIFT) |
	       ksz_iba_size(width, reg) | (reg & KSZ_IBA_ADDR_MASK);
}
EXPORT_SYMBOL_IF_KUNIT(ksz_iba_command);

VISIBLE_IF_KUNIT
unsigned int ksz_iba_attempts(unsigned int operation)
{
	return operation == KSZ_IBA_CMD_READ ? KSZ_IBA_RETRIES : 1;
}
EXPORT_SYMBOL_IF_KUNIT(ksz_iba_attempts);

VISIBLE_IF_KUNIT
int ksz_iba_validate_control(u32 control, unsigned int cpu_port)
{
	if (!(control & SW_IBA_ENABLE))
		return -ENODEV;

	if (((control >> SW_IBA_PORT_S) & SW_IBA_PORT_M) != cpu_port)
		return -EINVAL;

	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(ksz_iba_validate_control);

VISIBLE_IF_KUNIT
unsigned int ksz_iba_transfer_attempts(unsigned int operation,
				       bool tail_tag_transition)
{
	return tail_tag_transition ? 2 : ksz_iba_attempts(operation);
}
EXPORT_SYMBOL_IF_KUNIT(ksz_iba_transfer_attempts);

static struct sk_buff *ksz_iba_request(struct ksz_iba *iba, u32 command,
				       u32 value, u8 sequence,
				       const u8 source[ETH_ALEN])
{
	struct sk_buff *skb;
	u8 *frame;

	skb = alloc_skb(LL_RESERVED_SPACE(iba->conduit) +
			KSZ_IBA_FRAME_LENGTH + KSZ_IBA_TAIL_TAG_LENGTH,
			GFP_KERNEL);
	if (!skb)
		return NULL;

	skb_reserve(skb, LL_RESERVED_SPACE(iba->conduit));
	frame = skb_put_zero(skb, KSZ_IBA_FRAME_LENGTH);
	ether_addr_copy(frame, iba->destination);
	ether_addr_copy(frame + ETH_ALEN, source);
	put_unaligned_be16(KSZ_IBA_ETHERTYPE, frame + 12);
	frame[KSZ_IBA_MODE_OFFSET] = KSZ_IBA_MODE;
	frame[KSZ_IBA_SEQUENCE_OFFSET] = sequence;
	put_unaligned_be16(KSZ_IBA_LENGTH, frame + KSZ_IBA_LENGTH_OFFSET);
	put_unaligned_be16(KSZ_IBA_FORMAT, frame + KSZ_IBA_FORMAT_OFFSET);
	put_unaligned_be16(KSZ_IBA_CODE_NORMAL, frame + KSZ_IBA_CODE_OFFSET);
	put_unaligned_be32(command, frame + KSZ_IBA_COMMAND_OFFSET);
	put_unaligned_be32(value, frame + KSZ_IBA_VALUE_OFFSET);
	if (iba->tail_tagging || iba->first) {
		u8 tag_len = iba->tag_len;

		/* A quirk of hardware accepts request with larger length
		 * whether the switch is using tail tagging or not.  This
		 * length is different for KSZ9897 where the tag length is 2.
		 */
		if (iba->first) {
			if (tag_len == 2)
				tag_len = 3;
		}
		if (iba->ptp_running)
			put_unaligned_be32(0, skb_put(skb, 4));
		put_unaligned_be16(KSZ_IBA_TAIL_TAG_LOOKUP,
				   skb_put(skb, tag_len));
	}

	skb->dev = iba->conduit;
	skb->protocol = htons(KSZ_IBA_ETHERTYPE);
	skb_reset_mac_header(skb);
	skb_set_network_header(skb, ETH_HLEN);
	return skb;
}

static bool ksz_iba_ptp_transition(unsigned int width, u32 reg, u32 value,
				   bool *enabled)
{
	if (width == 8) {
		if (reg > 0)
			reg--;
		else
			return false;
	}
	if (reg != REG_PTP_MSG_CONF1)
		return false;
	if (width == 32)
		value >>= 16;

	*enabled = value & PTP_ENABLE;
	return true;
}

VISIBLE_IF_KUNIT
bool ksz_iba_tail_tag_transition(unsigned int operation, unsigned int width,
				 u32 reg, u32 value, u32 cpu_port_ctrl,
				 bool *enabled)
{
	if (operation != KSZ_IBA_CMD_WRITE || width != 8)
		return false;

	if (reg != cpu_port_ctrl)
		return false;

	*enabled = value & PORT_TAIL_TAG_ENABLE;
	return true;
}
EXPORT_SYMBOL_IF_KUNIT(ksz_iba_tail_tag_transition);

static int ksz_iba_transfer(struct ksz_iba *iba, unsigned int operation,
			    unsigned int width, u32 reg, u32 *value)
{
	bool tail_tag_transition = false;
	bool tail_tag_enabled = false;
	bool ptp_transition = false;
	bool initial_tail_tagging;
	bool ptp_enabled = false;
	unsigned int attempts;
	int ret = -ETIMEDOUT;
	unsigned long flags;
	u32 command;
	int attempt;

	if (READ_ONCE(iba->stopping))
		return -ESHUTDOWN;
	if (!netif_running(iba->conduit)) {
		if (net_ratelimit())
			netdev_err(iba->conduit,
				   "IBA %s reg %#x width %u failed: %d\n",
				   operation == KSZ_IBA_CMD_READ ?
				   "read" : "write", reg, width, -ENETDOWN);
		return -ENETDOWN;
	}

	command = ksz_iba_command(operation, width, reg);
	if (operation == KSZ_IBA_CMD_WRITE && width == 8 &&
	    iba->swdev->dev_ops) {
		u32 cpu_port_ctrl =
			iba->swdev->dev_ops->get_port_addr(iba->swdev->cpu_port,
							   REG_PORT_CTRL_0);
		tail_tag_transition =
			ksz_iba_tail_tag_transition(operation, width, reg,
						    *value, cpu_port_ctrl,
						    &tail_tag_enabled);
	}

	/* Check whether PTP is disabled/enabled when tail tagging is on. */
	if (operation == KSZ_IBA_CMD_WRITE && iba->tail_tagging)
		ptp_transition = ksz_iba_ptp_transition(width, reg, *value,
							&ptp_enabled);
	attempts = ksz_iba_transfer_attempts(operation, tail_tag_transition);
	mutex_lock(&iba->transfer_lock);
	initial_tail_tagging = iba->tail_tagging;
	if (READ_ONCE(iba->stopping)) {
		ret = -ESHUTDOWN;
		goto out_unlock;
	}

	for (attempt = 0; attempt < attempts; attempt++) {
		struct sk_buff *skb;
		u8 source[ETH_ALEN];
		u8 sequence;

		if (READ_ONCE(iba->stopping)) {
			ret = -ESHUTDOWN;
			break;
		}

		/* A warm reboot may leave CPU-port tail tagging enabled. */
		iba->tail_tagging = initial_tail_tagging ^ (attempt & 1);
		if (++iba->sequence == 0)
			++iba->sequence;
		sequence = iba->sequence;
		netif_addr_lock_bh(iba->conduit);
		ether_addr_copy(source, iba->conduit->dev_addr);
		netif_addr_unlock_bh(iba->conduit);
		skb = ksz_iba_request(iba, command,
				      ksz_iba_encode(width, reg, *value),
				      sequence, source);
		if (!skb) {
			ret = -ENOMEM;
			break;
		}

		reinit_completion(&iba->response_done);
		spin_lock_irqsave(&iba->response_lock, flags);
		iba->expected_command = command;
		iba->expected_sequence = sequence;
		if (tail_tag_transition)
			iba->expected_tail_tagging = tail_tag_enabled;
		else
			iba->expected_tail_tagging = iba->tail_tagging;
		ether_addr_copy(iba->expected_destination, source);
		iba->waiting = true;
		spin_unlock_irqrestore(&iba->response_lock, flags);

		ret = dev_queue_xmit(skb);
		if (net_xmit_eval(ret)) {
			ret = net_xmit_errno(ret);
			spin_lock_irqsave(&iba->response_lock, flags);
			iba->waiting = false;
			spin_unlock_irqrestore(&iba->response_lock, flags);
			break;
		}

		if (wait_for_completion_timeout(&iba->response_done,
						KSZ_IBA_TIMEOUT)) {
			if (READ_ONCE(iba->stopping)) {
				ret = -ESHUTDOWN;
				break;
			}
			*value = ksz_iba_decode(width, reg,
						iba->response_value);
			if (tail_tag_transition)
				iba->tail_tagging = tail_tag_enabled;
			if (ptp_transition)
				iba->ptp_running = ptp_enabled;
			ret = 0;
			break;
		}

		spin_lock_irqsave(&iba->response_lock, flags);
		iba->waiting = false;
		spin_unlock_irqrestore(&iba->response_lock, flags);
		ret = -ETIMEDOUT;
	}

	spin_lock_irqsave(&iba->response_lock, flags);
	iba->waiting = false;
	spin_unlock_irqrestore(&iba->response_lock, flags);
	if (ret)
		iba->tail_tagging = initial_tail_tagging;
out_unlock:
	mutex_unlock(&iba->transfer_lock);
	if (ret && ret != -ESHUTDOWN && net_ratelimit())
		netdev_err(iba->conduit,
			   "IBA %s reg %#x width %u failed: %d\n",
			   operation == KSZ_IBA_CMD_READ ?
			   "read" : "write", reg, width, ret);
	return ret;
}

static int ksz_iba_reg_read(void *context, unsigned int reg,
			    unsigned int *value)
{
	struct ksz_iba_regmap *map = context;
	u32 data = 0;
	int ret;

	ret = ksz_iba_transfer(map->iba, KSZ_IBA_CMD_READ, map->width,
			       reg, &data);
	if (!ret)
		*value = data;
	if (ret == -ESHUTDOWN) {
		*value = 0;
		return 0;
	}
	return ret;
}

static int ksz_iba_reg_write(void *context, unsigned int reg,
			     unsigned int value)
{
	struct ksz_iba_regmap *map = context;
	u32 data = value;
	int ret;

	ret = ksz_iba_transfer(map->iba, KSZ_IBA_CMD_WRITE, map->width, reg,
			       &data);
	if (ret == -ESHUTDOWN)
		return 0;
	return ret;
}

static const struct regmap_bus ksz_iba_regmap_bus = {
	.reg_read = ksz_iba_reg_read,
	.reg_write = ksz_iba_reg_write,
};

VISIBLE_IF_KUNIT
bool ksz_iba_response_matches(const u8 *frame, size_t frame_len, bool *init,
			      const struct ksz_iba_response_match *match)
{
	size_t expected_len;

	expected_len = ETH_ZLEN +
		(match->tail_tagging ? KSZ_IBA_RESPONSE_TAG_LENGTH : 0);

	/* The very first request uses a larger length.  The length of the
	 * response can indicate tail tagging is enabled or not.  For KSZ9897
	 * with tag length 2 the size is 64 bytes.
	 */
	if (*init) {
		if (frame_len == 64)
			frame_len -= 4;

		/* Tail tagging is not enabled. */
		if (frame_len != 61)
			*init = false;
		else
			frame_len -= 1;
	}
	if (frame_len != expected_len)
		return false;

	return ether_addr_equal(frame, match->destination) &&
	       ether_addr_equal(frame + ETH_ALEN, match->source) &&
	       get_unaligned_be16(frame + 12) == KSZ_IBA_ETHERTYPE &&
	       frame[KSZ_IBA_MODE_OFFSET] == KSZ_IBA_MODE &&
	       frame[KSZ_IBA_SEQUENCE_OFFSET] == match->sequence &&
	       get_unaligned_be16(frame + KSZ_IBA_LENGTH_OFFSET) ==
			KSZ_IBA_LENGTH &&
	       get_unaligned_be16(frame + KSZ_IBA_FORMAT_OFFSET) ==
			KSZ_IBA_FORMAT &&
	       get_unaligned_be16(frame + KSZ_IBA_CODE_OFFSET) ==
			KSZ_IBA_CODE_NORMAL &&
	       get_unaligned_be32(frame + KSZ_IBA_COMMAND_OFFSET) ==
			match->command &&
	       (!match->tail_tagging || frame[frame_len - 1] == 0);
}
EXPORT_SYMBOL_IF_KUNIT(ksz_iba_response_matches);

static bool ksz_iba_receive(struct ksz_iba *iba, struct sk_buff *skb)
{
	struct ksz_iba_response_match match;
	bool complete_response = false;
	size_t pulled_header_len;
	unsigned long flags;
	size_t frame_len;
	const u8 *frame;

	if (READ_ONCE(iba->stopping) || !skb_mac_header_was_set(skb))
		return false;

	frame = skb_mac_header(skb);
	if (frame > skb->data)
		return false;
	pulled_header_len = skb->data - frame;
	frame_len = pulled_header_len + skb->len;
	if (!pskb_may_pull(skb, skb->len))
		return false;
	frame = skb_mac_header(skb);

	spin_lock_irqsave(&iba->response_lock, flags);
	match.destination = iba->expected_destination;
	match.source = iba->destination;
	match.sequence = iba->expected_sequence;
	match.command = iba->expected_command;
	match.tail_tagging = iba->expected_tail_tagging;
	if (iba->waiting &&
	    ksz_iba_response_matches(frame, frame_len, &iba->first, &match)) {
		iba->response_value =
			get_unaligned_be32(frame + KSZ_IBA_VALUE_OFFSET);
		iba->waiting = false;
		complete_response = true;
	}
	spin_unlock_irqrestore(&iba->response_lock, flags);

	if (complete_response)
		complete(&iba->response_done);

	/* When this variable is not cleared tail tagging is on. */
	if (iba->first) {
		iba->tail_tagging = true;
		iba->first = false;
	}

	return complete_response;
}

static bool ksz_iba_management_receive(struct dsa_switch *ds,
				       struct sk_buff *skb)
{
	struct ksz_device *swdev = ds->priv;
	struct ksz_iba *iba = swdev->priv;
	bool matched;

	if (eth_hdr(skb)->h_proto != htons(KSZ_IBA_ETHERTYPE))
		return false;

	matched = ksz_iba_receive(iba, skb);
	if (matched)
		consume_skb(skb);

	return matched;
}

static int ksz_iba_packet_receive(struct sk_buff *skb,
				  struct net_device *dev,
				  struct packet_type *packet_type,
				  struct net_device *orig_dev)
{
	struct ksz_iba *iba = container_of(packet_type, struct ksz_iba,
					   packet_type);
	struct sk_buff *clone;

	if (eth_hdr(skb)->h_proto == htons(KSZ_IBA_ETHERTYPE)) {
		/*
		 * Packet taps share the skb with the protocol handler.  Parse a
		 * clone because pskb_may_pull() may alter its argument.
		 */
		clone = skb_clone(skb, GFP_ATOMIC);
		if (clone) {
			ksz_iba_receive(iba, clone);
			consume_skb(clone);
		} else {
			dev_warn_ratelimited(&iba->conduit->dev,
					     "failed to clone IBA response\n");
		}
	}
	consume_skb(skb);
	return NET_RX_SUCCESS;
}

static int ksz_iba_prepare_switch(struct ksz_device *dev)
{
	u8 vlan_controls = PORT_VLAN_LOOKUP_VID_0 | PORT_INGRESS_FILTER;
	struct ksz_iba *iba = dev->priv;
	unsigned int control;
	int port;
	int ret;

	if (iba->cpu_port >= dev->info->port_cnt ||
	    !dsa_is_cpu_port(dev->ds, iba->cpu_port))
		return -EINVAL;

	ret = regmap_read(ksz_regmap_32(dev), REG_SW_IBA__4, &control);
	if (ret)
		return dev_err_probe(dev->dev, ret,
				     "failed to read IBA port selection\n");

	ret = ksz_iba_validate_control(control, iba->cpu_port);
	if (ret == -ENODEV)
		return dev_err_probe(dev->dev, ret,
				     "hardware IBA is disabled\n");
	if (ret)
		return dev_err_probe(dev->dev, ret,
				     "hardware IBA port %u does not match CPU port %u\n",
				     (control >> SW_IBA_PORT_S) & SW_IBA_PORT_M,
				     iba->cpu_port);

	/*
	 * A full switch reset disables the only register transport. Restore
	 * VLAN state which can otherwise strand standalone DSA ports after a
	 * warm reboot or after use of a management utility.
	 */
	ret = regmap_update_bits(ksz_regmap_8(dev), REG_SW_LUE_CTRL_0,
				 SW_VLAN_ENABLE | SW_DROP_INVALID_VID, 0);
	if (ret)
		return ret;

	for (port = 0; port < dev->info->port_cnt; port++) {
		ret = ksz_pwrite16(dev, port, REG_PORT_DEFAULT_VID, 1);
		if (ret)
			return ret;
		ret = ksz_prmw8(dev, port, REG_PORT_LUE_CTRL,
				vlan_controls, 0);
		if (ret)
			return ret;
		ret = ksz_prmw8(dev, port, REG_PORT_MRI_MAC_CTRL,
				PORT_DROP_NON_VLAN, 0);
		if (ret)
			return ret;
	}

	return 0;
}

static int ksz_iba_register_switch(struct ksz_iba *iba)
{
	const struct ksz_chip_data *chip;
	struct regmap_config config;
	struct ksz_device *swdev;
	int ret;
	int i;

	chip = device_get_match_data(&iba->pdev->dev);
	if (!chip)
		return -EINVAL;

	/* Bootstrap register access until the DSA tagger is connected. */
	iba->packet_type.type = htons(ETH_P_ALL);
	iba->packet_type.func = ksz_iba_packet_receive;
	iba->packet_type.dev = iba->conduit;
	iba->packet_type.ignore_outgoing = true;
	dev_add_pack(&iba->packet_type);
	iba->packet_type_registered = true;

	swdev = ksz_switch_alloc(&iba->pdev->dev, chip, iba);
	if (!swdev) {
		ret = -ENOMEM;
		goto err_remove_packet_type;
	}
	iba->swdev = swdev;
	swdev->chip_id = chip->chip_id;
	swdev->no_reset = true;
	swdev->prepare_setup = ksz_iba_prepare_switch;
	swdev->management_rcv = ksz_iba_management_receive;

	/* Assume KSZ9897 family is used. */
	iba->tag_len = KSZ_IBA_TAIL_TAG_LENGTH;
	if (ksz_is_9893_family(swdev))
		iba->tag_len = 1;

	for (i = 0; i < __KSZ_NUM_REGMAPS; i++) {
		config = ksz_iba_regmap_config[i];
		iba->map[i].iba = iba;
		iba->map[i].width = config.val_bits;
		config.lock_arg = &swdev->regmap_mutex;
		config.wr_table = chip->wr_table;
		config.rd_table = chip->rd_table;
		swdev->regmap[i] = devm_regmap_init(&iba->pdev->dev,
						    &ksz_iba_regmap_bus,
						    &iba->map[i],
						    &config);
		if (IS_ERR(swdev->regmap[i])) {
			ret = PTR_ERR(swdev->regmap[i]);
			goto err_remove_packet_type;
		}
	}

	ret = of_irq_get(iba->pdev->dev.of_node, 0);
	if (ret > 0)
		swdev->irq = ret;

	ret = ksz_switch_register(swdev);
	if (ret)
		goto err_remove_packet_type;

	/* The per-switch tagger callback owns management receive from now on.
	 */
	dev_remove_pack(&iba->packet_type);
	iba->packet_type_registered = false;
	iba->registered = true;
	netdev_info(iba->conduit, "registered %s DSA switch over IBA\n",
		    chip->dev_name);
	return 0;

err_remove_packet_type:
	if (iba->packet_type_registered) {
		dev_remove_pack(&iba->packet_type);
		iba->packet_type_registered = false;
	}
	return ret;
}

static int ksz_iba_find_conduit(struct device_node *switch_np,
				struct device_node **conduit_np,
				u32 *cpu_port)
{
	struct device_node *candidate;
	struct device_node *ports;
	struct device_node *port;
	int ret = -EINVAL;

	*conduit_np = NULL;

	ports = of_get_child_by_name(switch_np, "ethernet-ports");
	if (!ports)
		ports = of_get_child_by_name(switch_np, "ports");
	if (!ports)
		return -EINVAL;

	for_each_available_child_of_node(ports, port) {
		candidate = of_parse_phandle(port, "ethernet", 0);
		if (!candidate)
			continue;
		if (*conduit_np ||
		    of_property_read_u32(port, "reg", cpu_port)) {
			of_node_put(candidate);
			of_node_put(port);
			goto out;
		}
		*conduit_np = candidate;
	}

	if (*conduit_np)
		ret = 0;

out:
	if (ret) {
		of_node_put(*conduit_np);
		*conduit_np = NULL;
	}
	of_node_put(ports);
	return ret;
}

static int ksz_iba_ensure_conduit_running(struct ksz_iba *iba)
{
	int ret = 0;

	rtnl_lock();
	if (!netif_running(iba->conduit)) {
		ret = dev_open(iba->conduit, NULL);
		if (!ret)
			iba->conduit_opened = true;
	}
	rtnl_unlock();

	/* Need to wait for queue ready to be able to send packet to switch.
	 * Note a large timeout value is used because the MAC driver may
	 * output messages to the console port thus slowing down the link up
	 * indication.
	 */
	poll_timeout_us(int noop = qdisc_tx_is_noop(iba->conduit), !noop, 100,
			800000, false);

	return ret;
}

static void ksz_iba_close_conduit(struct ksz_iba *iba)
{
	if (!iba->conduit_opened)
		return;

	rtnl_lock();
	dev_close(iba->conduit);
	rtnl_unlock();
	iba->conduit_opened = false;
}

VISIBLE_IF_KUNIT
bool ksz_iba_supplier_unbinding(enum dl_dev_state state)
{
	return state == DL_DEV_UNBINDING;
}
EXPORT_SYMBOL_IF_KUNIT(ksz_iba_supplier_unbinding);

static void check_queue_work(struct work_struct *work)
{
	struct ksz_iba *iba = container_of(work, struct ksz_iba, check_queue);
	struct ksz_device *dev = iba->swdev;
	struct dsa_switch *ds = dev->ds;

	/* For USB MAC driver like LAN78XX using old PHY model there is no wait
	 * to get transmit queue ready, but for new driver using phylink model
	 * the wait can be up to 400 ms.  That is why a task is used to check
	 * the transmit queue is ready rather than indicating IBA is ready
	 * directly in ksz_iba_start_transfers().  With a fix to that driver
	 * the wait can be lower to 40 ms.
	 */
	poll_timeout_us(int ready = netif_carrier_ok(iba->conduit) &&
			!qdisc_tx_is_noop(iba->conduit), ready, 1000, 400000,
			false);
	dev->iba_off = false;

	/* Use this indication to avoid waiting again if a real suspend/resume
	 * was executed when the conduit is down.
	 */
	dev->suspending = true;
	if (ds->ops->resume)
		ds->ops->resume(ds);
	dev->suspending = false;
}

static void ksz_iba_stop_transfers(struct ksz_iba *iba)
{
	struct ksz_device *dev = iba->swdev;
	struct dsa_switch *ds = dev->ds;

	/* Already turn off register access. */
	if (dev->iba_off)
		return;

	dev->iba_off = true;

	/* Suspend tasks like reading MIB counters. */
	dev->suspending = true;
	if (ds->ops->suspend)
		ds->ops->suspend(ds);

	WRITE_ONCE(iba->stopping, true);
	complete_all(&iba->response_done);
	mutex_lock(&iba->transfer_lock);
	mutex_unlock(&iba->transfer_lock);
}

static void ksz_iba_start_transfers(struct ksz_iba *iba)
{
	WRITE_ONCE(iba->stopping, false);
	schedule_work(&iba->check_queue);
}

static int ksz_iba_probe(struct platform_device *pdev)
{
	static const u8 default_destination[ETH_ALEN] = {
		0x00, 0x10, 0xa1, 0xff, 0xff, 0xff
	};
	struct device_node *conduit_np;
	struct net_device *conduit;
	int destination_len, ret;
	const u8 *destination;
	struct ksz_iba *iba;
	u32 cpu_port;

	ret = ksz_iba_find_conduit(pdev->dev.of_node, &conduit_np, &cpu_port);
	if (ret)
		return dev_err_probe(&pdev->dev, -EINVAL,
				     "need exactly one DSA CPU-port ethernet phandle\n");
	conduit = of_find_net_device_by_node(conduit_np);
	of_node_put(conduit_np);
	if (!conduit)
		return -EPROBE_DEFER;

	iba = devm_kzalloc(&pdev->dev, sizeof(*iba), GFP_KERNEL);
	if (!iba) {
		put_device(&conduit->dev);
		return -ENOMEM;
	}

	iba->pdev = pdev;
	iba->conduit = conduit;
	iba->cpu_port = cpu_port;
	INIT_LIST_HEAD(&iba->list);
	ether_addr_copy(iba->destination, default_destination);
	destination = of_get_property(pdev->dev.of_node,
				      "microchip,iba-destination-mac-address",
				      &destination_len);
	if (destination) {
		if (destination_len != ETH_ALEN ||
		    !is_valid_ether_addr(destination)) {
			ret = dev_err_probe(&pdev->dev, -EINVAL,
					    "invalid IBA destination MAC address\n");
			goto err_put_conduit;
		}
		ether_addr_copy(iba->destination, destination);
	}

	mutex_init(&iba->transfer_lock);
	spin_lock_init(&iba->response_lock);
	init_completion(&iba->response_done);
	iba->sequence = get_random_u8();
	iba->first = true;

	ret = ksz_iba_ensure_conduit_running(iba);
	if (ret) {
		dev_err_probe(&pdev->dev, ret,
			      "failed to open IBA conduit %s\n", conduit->name);
		goto err_open_conduit;
	}

	ret = ksz_iba_register_switch(iba);
	if (ret)
		goto err_register_switch;

	INIT_WORK(&iba->check_queue, check_queue_work);
	platform_set_drvdata(pdev, iba->swdev);

	mutex_lock(&ksz_iba_instances_lock);
	list_add_tail(&iba->list, &ksz_iba_instances);
	mutex_unlock(&ksz_iba_instances_lock);

	return 0;

err_register_switch:
	dev_err_probe(&pdev->dev, ret,
		      "failed to register DSA switch over IBA\n");
	ksz_iba_close_conduit(iba);
err_open_conduit:
	platform_set_drvdata(pdev, NULL);
err_put_conduit:
	put_device(&conduit->dev);
	return ret;
}

static void ksz_iba_remove(struct platform_device *pdev)
{
	struct ksz_device *swdev = platform_get_drvdata(pdev);
	enum dl_dev_state supplier_state = DL_DEV_NO_DRIVER;
	struct ksz_iba *iba = swdev->priv;
	bool supplier_unbinding;

	mutex_lock(&ksz_iba_instances_lock);
	list_del_init(&iba->list);
	mutex_unlock(&ksz_iba_instances_lock);

	if (iba->conduit->dev.parent)
		supplier_state = iba->conduit->dev.parent->links.status;
	supplier_unbinding = ksz_iba_supplier_unbinding(supplier_state);
	if (supplier_unbinding)
		ksz_iba_stop_transfers(iba);

	if (iba->registered) {
		if (!supplier_unbinding) {
			/* Keep replies visible while DSA disconnects the
			 * tagger.
			 */
			dev_add_pack(&iba->packet_type);
			iba->packet_type_registered = true;
		}
		ksz_switch_remove(iba->swdev);
	}
	if (!supplier_unbinding)
		ksz_iba_stop_transfers(iba);
	if (iba->packet_type_registered)
		dev_remove_pack(&iba->packet_type);
	ksz_iba_close_conduit(iba);
	put_device(&iba->conduit->dev);
	platform_set_drvdata(pdev, NULL);
}

static DEFINE_SIMPLE_DEV_PM_OPS(ksz_iba_pm_ops,
				ksz_switch_suspend, ksz_switch_resume);

static struct platform_driver ksz_iba_driver = {
	.probe = ksz_iba_probe,
	.remove = ksz_iba_remove,
	.driver = {
		.name = "ksz-iba",
		.of_match_table = ksz_iba_dt_ids,
		.pm = &ksz_iba_pm_ops,
	},
};

static void ksz_iba_reprobe(struct work_struct *work);
static DECLARE_WORK(ksz_iba_reprobe_work, ksz_iba_reprobe);

struct ksz_iba_conduit_match {
	struct net_device *netdev;
	bool found;
};

static int ksz_iba_match_conduit(struct device *dev, void *data)
{
	struct ksz_iba_conduit_match *match = data;
	struct device_node *conduit_np;
	struct net_device *conduit;
	u32 cpu_port;
	int ret;

	if (!dev->of_node || !of_match_node(ksz_iba_dt_ids, dev->of_node))
		return 0;

	ret = ksz_iba_find_conduit(dev->of_node, &conduit_np, &cpu_port);
	if (ret)
		return 0;
	conduit = of_find_net_device_by_node(conduit_np);
	of_node_put(conduit_np);
	if (!conduit)
		return 0;

	match->found = conduit == match->netdev;
	put_device(&conduit->dev);
	return match->found;
}

static int ksz_iba_netdevice_event(struct notifier_block *unused,
				   unsigned long event, void *ptr)
{
	struct net_device *netdev = netdev_notifier_info_to_dev(ptr);
	struct ksz_iba_conduit_match match = { .netdev = netdev };
	struct ksz_iba *iba;

	if (event == NETDEV_GOING_DOWN || event == NETDEV_UP) {
		/* The supplier can hold the platform device lock while
		 * unregistering the conduit.  Track live instances separately
		 * so GOING_DOWN can always quiesce IBA before DSA teardown
		 * issues transactions.
		 */
		mutex_lock(&ksz_iba_instances_lock);
		list_for_each_entry(iba, &ksz_iba_instances, list) {
			if (iba->conduit != netdev)
				continue;
			if (event == NETDEV_GOING_DOWN)
				ksz_iba_stop_transfers(iba);
			else
				ksz_iba_start_transfers(iba);
		}
		mutex_unlock(&ksz_iba_instances_lock);
		return NOTIFY_DONE;
	}

	if (event == NETDEV_REGISTER) {
		bus_for_each_dev(&platform_bus_type, NULL, &match,
				 ksz_iba_match_conduit);
		if (match.found)
			schedule_work(&ksz_iba_reprobe_work);
	}

	return NOTIFY_DONE;
}

static struct notifier_block ksz_iba_netdevice_notifier = {
	.notifier_call = ksz_iba_netdevice_event,
};

static void ksz_iba_reprobe(struct work_struct *work)
{
	int ret;

	ret = driver_attach(&ksz_iba_driver.driver);
	if (ret)
		pr_err_ratelimited("ksz-iba: conduit reprobe failed: %d\n", ret);
}

static int __init ksz_iba_init(void)
{
	int ret;

	ret = platform_driver_register(&ksz_iba_driver);
	if (ret)
		return ret;

	ret = register_netdevice_notifier(&ksz_iba_netdevice_notifier);
	if (ret) {
		platform_driver_unregister(&ksz_iba_driver);
		return ret;
	}

	return 0;
}
module_init(ksz_iba_init);

static void __exit ksz_iba_exit(void)
{
	unregister_netdevice_notifier(&ksz_iba_netdevice_notifier);
	cancel_work_sync(&ksz_iba_reprobe_work);
	platform_driver_unregister(&ksz_iba_driver);
}
module_exit(ksz_iba_exit);

MODULE_AUTHOR("Dipinder Chhabra <dipinder_chhabra@dell.com>");
MODULE_DESCRIPTION("Microchip KSZ9897 in-band management transport");
MODULE_LICENSE("GPL");
