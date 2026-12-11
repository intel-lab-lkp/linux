// SPDX-License-Identifier: GPL-2.0
/* QoS and DCB register programming for the rtl8365mb switch family
 *
 * The rtl8365mb backend of the shared rtl83xx-qos.c layer. rtl8365mb_setup()
 * calls its init functions directly; the shared layer reaches the rest through
 * the realtek_ops qos_* callbacks.
 */

#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/bug.h>
#include <linux/build_bug.h>
#include <linux/dcbnl.h>
#include <linux/regmap.h>
#include <linux/string.h>
#include <net/dsa.h>
#include <net/dscp.h>
#include <net/ieee8021q.h>

#include "realtek.h"
#include "rtl8365mb.h"
#include "rtl8365mb_qos.h"

/* The shared rtl83xx-qos.c layer hands this backend internal priorities
 * that are 802.1Q traffic types, one per traffic type. Family C stores them
 * as they are. Family D numbers its internal priorities like PCP values, as
 * its vendor API does, and takes the PCP of a newly inserted 802.1Q tag from
 * the internal priority, so it converts them at the register boundary
 * through the qos_* hooks of struct rtl8365mb_family_info.
 */
static_assert(RTL8365MB_NUM_INTERNAL_PRIOS == IEEE8021Q_TT_MAX);

#define RTL8365MB_QOS_REG_BITS				16

/* QoS priority and queue selectors are 3-bit fields on 4-bit boundaries,
 * four per register.
 */
#define RTL8365MB_QOS_SEL_BITS				3
#define RTL8365MB_QOS_SEL_STRIDE			4
#define RTL8365MB_QOS_SELS_PER_REG			4
#define RTL8365MB_QOS_SEL_OFFSET(_i) \
	(((_i) % RTL8365MB_QOS_SELS_PER_REG) * RTL8365MB_QOS_SEL_STRIDE)

static_assert(RTL8365MB_QOS_SEL_BITS <= RTL8365MB_QOS_SEL_STRIDE);
static_assert(RTL8365MB_QOS_SEL_STRIDE * RTL8365MB_QOS_SELS_PER_REG <=
	      RTL8365MB_QOS_REG_BITS);

/* qmaps: the queue id of each hardware priority, one table per qmap */
#define RTL8365MB_QOS_QMAP_TBL_REGS \
	(RTL8365MB_NUM_INTERNAL_PRIOS / RTL8365MB_QOS_SELS_PER_REG)
#define RTL8365MB_QOS_QMAP_TBL_REG(_m, _hw_prio) \
	(0x0904 + (_m) * RTL8365MB_QOS_QMAP_TBL_REGS + \
	 (_hw_prio) / RTL8365MB_QOS_SELS_PER_REG)

/* The qmap each port reads, one select per port */
#define RTL8365MB_QOS_PORT_QMAP_SEL_REG(_p) \
	(0x0900 + (_p) / RTL8365MB_QOS_SELS_PER_REG)

static_assert(BIT(RTL8365MB_QOS_SEL_BITS) == RTL8365MB_QOS_NUM_QMAPS);
/* Ports 0..7 fit in 0x0900..0x0901; 0x0902 does not read back */
static_assert(RTL8365MB_QOS_PORT_QMAP_SEL_REG(RTL8365MB_QOS_MAX_PORTS - 1) <=
	      0x0901);

/* qmap 7 is the table that select value 0 picks */
#define RTL8365MB_QOS_QMAP_DEFAULT			7

static_assert(RTL8365MB_QOS_QMAP_DEFAULT < RTL8365MB_QOS_NUM_QMAPS);

/* 802.1p (PCP) -> hardware priority remap */
#define RTL8365MB_QOS_1Q_REMAP_REG(_pcp) \
	(0x0865 + (_pcp) / RTL8365MB_QOS_SELS_PER_REG)

/* PCP given to untagged frames, one 3-bit field per port (family C only) */
#define RTL8365MB_QOS_PORT_UNTAG_PCP_REG(_p) \
	(0x0851 + (_p) / RTL8365MB_QOS_SELS_PER_REG)

/* Ports 0..7 fit in 0x0851..0x0852 */
static_assert(RTL8365MB_QOS_PORT_UNTAG_PCP_REG(RTL8365MB_QOS_MAX_PORTS - 1) <=
	      0x0852);

/* Port-based (default) priority, one select per port */
#define RTL8365MB_QOS_PORT_PRI_REG(_p) \
	(0x0877 + (_p) / RTL8365MB_QOS_SELS_PER_REG)

/* Ports 0..7 fit in 0x0877..0x0878; the next one is at 0x087a */
static_assert(RTL8365MB_QOS_PORT_PRI_REG(RTL8365MB_QOS_MAX_PORTS - 1) <=
	      0x0878);

/* DSCP -> hardware priority, one table for the whole chip */
#define RTL8365MB_QOS_DSCP_PRI_REG(_d) \
	(0x0867 + (_d) / RTL8365MB_QOS_SELS_PER_REG)

static_assert(RTL8365MB_QOS_1Q_REMAP_REG(IEEE_8021Q_MAX_PRIORITIES - 1) <
	      RTL8365MB_QOS_DSCP_PRI_REG(0));
static_assert(RTL8365MB_QOS_DSCP_PRI_REG(DSCP_MAX - 1) <
	      RTL8365MB_QOS_PORT_PRI_REG(0));

/* Priority-decision weight tables. In the driver's model of the decision
 * hardware, a source ranks by its highest set weight bit (a one-hot rank), not
 * by numeric magnitude. A weight of zero disables the source.
 */
#define RTL8365MB_QOS_WEIGHT_BITS			8
#define RTL8365MB_QOS_WEIGHTS_PER_REG			2
#define RTL8365MB_QOS_PRIDEC_TBL0_BASE			0x087b
#define RTL8365MB_QOS_PRIDEC_TBL1_BASE			0x0885
#define RTL8365MB_QOS_PRIDEC_REG(_t, _s) \
	(((_t) == RTL8365MB_QOS_PRIDEC_TABLE_TRUSTED ? \
	  RTL8365MB_QOS_PRIDEC_TBL1_BASE : RTL8365MB_QOS_PRIDEC_TBL0_BASE) + \
	 (_s) / RTL8365MB_QOS_WEIGHTS_PER_REG)
#define RTL8365MB_QOS_PRIDEC_OFFSET(_s) \
	(((_s) % RTL8365MB_QOS_WEIGHTS_PER_REG) * RTL8365MB_QOS_WEIGHT_BITS)

static_assert(RTL8365MB_QOS_WEIGHT_BITS * RTL8365MB_QOS_WEIGHTS_PER_REG <=
	      RTL8365MB_QOS_REG_BITS);

/* In the driver's model, each port selects one of the two decision tables;
 * one bit per port.
 */
#define RTL8365MB_QOS_PRIDEC_TBL_SEL_REG		0x0889
#define RTL8365MB_QOS_PRIDEC_TABLE_UNTRUSTED		0
#define RTL8365MB_QOS_PRIDEC_TABLE_TRUSTED		1

static_assert(RTL8365MB_QOS_MAX_PORTS <= RTL8365MB_QOS_REG_BITS);

/* Priority-decision sources, in the hardware's numbering */
enum rtl8365mb_qos_pridec_src {
	RTL8365MB_QOS_PRIDEC_PORT = 0,
	RTL8365MB_QOS_PRIDEC_ACL = 1,
	RTL8365MB_QOS_PRIDEC_DSCP = 2,
	RTL8365MB_QOS_PRIDEC_1Q = 3,
	RTL8365MB_QOS_PRIDEC_SVLAN = 4,
	RTL8365MB_QOS_PRIDEC_CVLAN = 5,
	RTL8365MB_QOS_PRIDEC_DA = 6,
	RTL8365MB_QOS_PRIDEC_SA = 7,
	RTL8365MB_QOS_PRIDEC_NUM_SRC,
};

static_assert(RTL8365MB_QOS_PRIDEC_REG(RTL8365MB_QOS_PRIDEC_TABLE_UNTRUSTED,
				       RTL8365MB_QOS_PRIDEC_NUM_SRC - 1) <
	      RTL8365MB_QOS_PRIDEC_TBL1_BASE);
static_assert(RTL8365MB_QOS_PRIDEC_REG(RTL8365MB_QOS_PRIDEC_TABLE_TRUSTED,
				       RTL8365MB_QOS_PRIDEC_NUM_SRC - 1) <
	      RTL8365MB_QOS_PRIDEC_TBL_SEL_REG);

/* Priority-decision weights. The baseline trusts only the port-based priority;
 * every other source is disabled (weight 0). The port default holds the lowest
 * one-hot rank, BIT(0).
 */
#define RTL8365MB_QOS_WEIGHT_DISABLED			0
#define RTL8365MB_QOS_WEIGHT_PORT			BIT(0)

/* Priority-decision source of each apptrust slot */
static const u8 rtl8365mb_qos_apptrust_src[] = {
	[RTL83XX_APPTRUST_DSCP]	= RTL8365MB_QOS_PRIDEC_DSCP,
	[RTL83XX_APPTRUST_PCP]	= RTL8365MB_QOS_PRIDEC_1Q,
};

/* On family C the 1Q source also classifies untagged frames by their configured
 * PCP. Ranked above DSCP, it would hide DSCP from untagged IP frames. Family D
 * has no configurable untagged PCP and rejects PCP trust.
 */
static_assert(RTL83XX_APPTRUST_DSCP < RTL83XX_APPTRUST_PCP);

static_assert(ARRAY_SIZE(rtl8365mb_qos_apptrust_src) ==
	      RTL83XX_APPTRUST_COUNT);

/* Register of source @_s in the trusted decision table */
#define RTL8365MB_QOS_APPTRUST_REG(_s) \
	RTL8365MB_QOS_PRIDEC_REG(RTL8365MB_QOS_PRIDEC_TABLE_TRUSTED, _s)

/* The top trusted rank must fit in the weight field */
static_assert((RTL8365MB_QOS_WEIGHT_PORT <<
	       ARRAY_SIZE(rtl8365mb_qos_apptrust_src)) <
	      BIT(RTL8365MB_QOS_WEIGHT_BITS));

/* Each trusted slot outranks the port default and every later slot */
static u8 rtl8365mb_qos_apptrust_weight(unsigned int slot)
{
	return RTL8365MB_QOS_WEIGHT_PORT <<
	       (ARRAY_SIZE(rtl8365mb_qos_apptrust_src) - slot);
}

static u32 rtl8365mb_qos_sel_mask(unsigned int idx)
{
	unsigned int off = RTL8365MB_QOS_SEL_OFFSET(idx);

	return GENMASK(off + RTL8365MB_QOS_SEL_BITS - 1, off);
}

/* Mask of the weight of priority-decision source @src in its register */
static u32 rtl8365mb_qos_weight_mask(unsigned int src)
{
	unsigned int off = RTL8365MB_QOS_PRIDEC_OFFSET(src);

	return GENMASK(off + RTL8365MB_QOS_WEIGHT_BITS - 1, off);
}

static int rtl8365mb_qos_regmap_update_field(struct realtek_priv *priv,
					     u32 reg, u32 mask, u32 val)
{
	return regmap_update_bits(priv->map, reg, mask, field_prep(mask, val));
}

/* Return the field value, or a negative errno if the register read fails */
static int rtl8365mb_qos_regmap_read_field(struct realtek_priv *priv,
					   u32 reg, u32 mask)
{
	u32 data;
	int ret;

	ret = regmap_read(priv->map, reg, &data);
	if (ret)
		return ret;

	return field_get(mask, data);
}

/* Unused ports carry no traffic; no per-port QoS request is made for them */
static int rtl8365mb_qos_check_port(struct realtek_priv *priv, int port)
{
	if (WARN_ON_ONCE(dsa_is_unused_port(&priv->ds, port)))
		return -EINVAL;

	return 0;
}

/* Family C stores the traffic type as the chip's priority */
int rtl8365mb_c_qos_iprio_to_hw(u8 iprio)
{
	return iprio;
}

int rtl8365mb_c_qos_hw_to_iprio(u8 hw)
{
	return hw;
}

int rtl8365mb_c_qos_set_untag_pcp(struct realtek_priv *priv, int port,
				  u8 untag_pcp)
{
	return rtl8365mb_qos_regmap_update_field(priv,
						 RTL8365MB_QOS_PORT_UNTAG_PCP_REG(port),
						 rtl8365mb_qos_sel_mask(port),
						 untag_pcp);
}

/* Family D numbers its internal priorities like PCP values */
int rtl8365mb_d_qos_iprio_to_hw(u8 iprio)
{
	return ieee8021q_tt_to_pcp(iprio);
}

int rtl8365mb_d_qos_hw_to_iprio(u8 hw)
{
	return ieee8021q_pcp_to_tt(hw);
}

/* Convert an internal priority (an 802.1Q traffic type) to the value the
 * chip uses. Return the value or a negative errno.
 */
static int rtl8365mb_qos_iprio_to_hw(struct realtek_priv *priv, u8 iprio)
{
	return rtl8365mb_get_family_info(priv)->qos_iprio_to_hw(iprio);
}

/* Convert a chip priority back to an internal priority (a traffic type) */
static int rtl8365mb_qos_hw_to_iprio(struct realtek_priv *priv, u8 hw)
{
	return rtl8365mb_get_family_info(priv)->qos_hw_to_iprio(hw);
}

int rtl8365mb_qos_get_port_prio(struct realtek_priv *priv, int port)
{
	int val;

	val = rtl8365mb_qos_regmap_read_field(priv,
					      RTL8365MB_QOS_PORT_PRI_REG(port),
					      rtl8365mb_qos_sel_mask(port));
	if (val < 0)
		return val;

	return rtl8365mb_qos_hw_to_iprio(priv, val);
}

int rtl8365mb_qos_set_port_prio(struct realtek_priv *priv, int port, u8 iprio,
				u8 untag_pcp)
{
	const struct rtl8365mb_family_info *fi;
	u32 reg = RTL8365MB_QOS_PORT_PRI_REG(port);
	u32 mask = rtl8365mb_qos_sel_mask(port);
	int hw, ret;

	fi = rtl8365mb_get_family_info(priv);

	ret = rtl8365mb_qos_check_port(priv, port);
	if (ret)
		return ret;

	hw = rtl8365mb_qos_iprio_to_hw(priv, iprio);
	if (hw < 0)
		return hw;

	if (fi->qos_set_untag_pcp) {
		ret = fi->qos_set_untag_pcp(priv, port, untag_pcp);
		if (ret)
			return ret;
	}

	return rtl8365mb_qos_regmap_update_field(priv, reg, mask, hw);
}

int rtl8365mb_qos_set_pcp_prio(struct realtek_priv *priv, u8 pcp, u8 iprio)
{
	u32 reg = RTL8365MB_QOS_1Q_REMAP_REG(pcp);
	u32 mask = rtl8365mb_qos_sel_mask(pcp);
	int hw;

	hw = rtl8365mb_qos_iprio_to_hw(priv, iprio);
	if (hw < 0)
		return hw;

	return rtl8365mb_qos_regmap_update_field(priv, reg, mask, hw);
}

int rtl8365mb_qos_get_dscp_prio(struct realtek_priv *priv, u8 dscp)
{
	int val;

	val = rtl8365mb_qos_regmap_read_field(priv,
					      RTL8365MB_QOS_DSCP_PRI_REG(dscp),
					      rtl8365mb_qos_sel_mask(dscp));
	if (val < 0)
		return val;

	return rtl8365mb_qos_hw_to_iprio(priv, val);
}

int rtl8365mb_qos_set_dscp_prio(struct realtek_priv *priv, u8 dscp, u8 iprio)
{
	u32 reg = RTL8365MB_QOS_DSCP_PRI_REG(dscp);
	u32 mask = rtl8365mb_qos_sel_mask(dscp);
	int hw;

	hw = rtl8365mb_qos_iprio_to_hw(priv, iprio);
	if (hw < 0)
		return hw;

	return rtl8365mb_qos_regmap_update_field(priv, reg, mask, hw);
}

static int rtl8365mb_qos_set_port_qmap(struct realtek_priv *priv, int port,
				       int qmap)
{
	u32 reg = RTL8365MB_QOS_PORT_QMAP_SEL_REG(port);
	/* Field value v selects qmap v - 1; 0 selects qmap 7 */
	u32 val = (qmap + 1) % RTL8365MB_QOS_NUM_QMAPS;
	u32 mask = rtl8365mb_qos_sel_mask(port);

	return rtl8365mb_qos_regmap_update_field(priv, reg, mask, val);
}

static int rtl8365mb_qos_set_qmap_qid(struct realtek_priv *priv, int qmap,
				      u8 hw_prio, u8 qid)
{
	u32 reg = RTL8365MB_QOS_QMAP_TBL_REG(qmap, hw_prio);
	u32 mask = rtl8365mb_qos_sel_mask(hw_prio);

	return rtl8365mb_qos_regmap_update_field(priv, reg, mask, qid);
}

/* At reset, qmap 0 uses only queue 0, and qmap k (1..6) uses queues 0..k-1 and
 * queue 7. Follow that layout: with more than one queue in use, map the top
 * traffic class to queue 7.
 */
#define RTL8365MB_QOS_QID_TOP				7

static u8 rtl8365mb_qos_tc_to_qid(unsigned int num_queues, u8 tc)
{
	if (num_queues > 1 && tc == num_queues - 1)
		return RTL8365MB_QOS_QID_TOP;

	return tc;
}

int rtl8365mb_qos_qmap_init(struct realtek_priv *priv)
{
	unsigned int nq = priv->ds.num_tx_queues;
	struct dsa_port *dp;
	int hw_prio, ret;

	/* The table is indexed by the chip's priority, which is the traffic
	 * type on family C and the PCP on family D.
	 */
	for (hw_prio = 0; hw_prio < RTL8365MB_NUM_INTERNAL_PRIOS; hw_prio++) {
		int tt = rtl8365mb_qos_hw_to_iprio(priv, hw_prio);
		int tc;
		u8 qid;

		if (tt < 0)
			return tt;

		tc = ieee8021q_tt_to_tc(tt, nq);
		if (tc < 0)
			return tc;

		qid = rtl8365mb_qos_tc_to_qid(nq, tc);
		ret = rtl8365mb_qos_set_qmap_qid(priv,
						 RTL8365MB_QOS_QMAP_DEFAULT,
						 hw_prio, qid);
		if (ret)
			return ret;
	}

	/* Unused ports carry no traffic; their select is left alone */
	dsa_switch_for_each_available_port(dp, &priv->ds) {
		ret = rtl8365mb_qos_set_port_qmap(priv, dp->index,
						  RTL8365MB_QOS_QMAP_DEFAULT);
		if (ret)
			return ret;
	}

	return 0;
}

static int rtl8365mb_qos_set_pridec(struct realtek_priv *priv, int table,
				    int src, u8 weight)
{
	u32 reg = RTL8365MB_QOS_PRIDEC_REG(table, src);
	u32 mask = rtl8365mb_qos_weight_mask(src);

	return rtl8365mb_qos_regmap_update_field(priv, reg, mask, weight);
}

static int rtl8365mb_qos_get_pridec(struct realtek_priv *priv, int table,
				    int src)
{
	u32 reg = RTL8365MB_QOS_PRIDEC_REG(table, src);
	u32 mask = rtl8365mb_qos_weight_mask(src);

	return rtl8365mb_qos_regmap_read_field(priv, reg, mask);
}

/* Program every source in both tables rather than relying on the reset state */
int rtl8365mb_qos_pridec_init(struct realtek_priv *priv)
{
	int table, ret;

	for (table = RTL8365MB_QOS_PRIDEC_TABLE_UNTRUSTED;
	     table <= RTL8365MB_QOS_PRIDEC_TABLE_TRUSTED; table++) {
		int src;

		for (src = 0; src < RTL8365MB_QOS_PRIDEC_NUM_SRC; src++) {
			u8 weight = src == RTL8365MB_QOS_PRIDEC_PORT ?
				    RTL8365MB_QOS_WEIGHT_PORT :
				    RTL8365MB_QOS_WEIGHT_DISABLED;

			ret = rtl8365mb_qos_set_pridec(priv, table, src,
						       weight);
			if (ret)
				return ret;
		}
	}

	/* In the driver's model, a clear bit selects the untrusted table */
	return regmap_write(priv->map, RTL8365MB_QOS_PRIDEC_TBL_SEL_REG, 0);
}

/* Read the trust state of each apptrust slot from the trusted table */
static int rtl8365mb_qos_apptrust_read(struct realtek_priv *priv, bool *trust)
{
	int table = RTL8365MB_QOS_PRIDEC_TABLE_TRUSTED;
	int i;

	for (i = 0; i < ARRAY_SIZE(rtl8365mb_qos_apptrust_src); i++) {
		u8 src = rtl8365mb_qos_apptrust_src[i];
		int weight;

		weight = rtl8365mb_qos_get_pridec(priv, table, src);
		if (weight < 0)
			return weight;

		trust[i] = weight != RTL8365MB_QOS_WEIGHT_DISABLED;
	}

	return 0;
}

int rtl8365mb_qos_get_apptrust(struct realtek_priv *priv, int port, bool *trust,
			       unsigned int n)
{
	u32 trusted_ports;
	int ret;

	if (n != ARRAY_SIZE(rtl8365mb_qos_apptrust_src))
		return -EINVAL;

	ret = regmap_read(priv->map, RTL8365MB_QOS_PRIDEC_TBL_SEL_REG,
			  &trusted_ports);
	if (ret)
		return ret;

	/* On the untrusted table nothing but the port default is trusted. */
	if (!(trusted_ports & BIT(port))) {
		memset(trust, 0, n * sizeof(*trust));
		return 0;
	}

	return rtl8365mb_qos_apptrust_read(priv, trust);
}

/* The trusted table is shared by all ports. A port may switch to it only if it
 * trusts the same sources as the other ports already on it.
 */
static int rtl8365mb_qos_apptrust_check_shared(struct realtek_priv *priv,
					       int port, const bool *trust)
{
	bool other[ARRAY_SIZE(rtl8365mb_qos_apptrust_src)];
	u32 trusted_ports;
	int ret;

	ret = regmap_read(priv->map, RTL8365MB_QOS_PRIDEC_TBL_SEL_REG,
			  &trusted_ports);
	if (ret)
		return ret;

	if (!(trusted_ports & ~BIT(port)))
		return 0;

	ret = rtl8365mb_qos_apptrust_read(priv, other);
	if (ret)
		return ret;

	if (memcmp(trust, other, sizeof(other))) {
		dev_err(priv->dev,
			"trust profile is switch-wide; another port already trusts different sources\n");
		return -EBUSY;
	}

	return 0;
}

int rtl8365mb_qos_set_apptrust(struct realtek_priv *priv, int port,
			       const bool *trust, unsigned int n)
{
	const struct rtl8365mb_family_info *fi;
	u32 reg = RTL8365MB_QOS_APPTRUST_REG(rtl8365mb_qos_apptrust_src[0]);
	u32 mask = 0, val = 0;
	bool any = false;
	int ret, i;

	if (n != ARRAY_SIZE(rtl8365mb_qos_apptrust_src))
		return -EINVAL;

	fi = rtl8365mb_get_family_info(priv);

	ret = rtl8365mb_qos_check_port(priv, port);
	if (ret)
		return ret;

	/* Without a configurable PCP for untagged frames, the switch cannot
	 * assign the requested PCP before 802.1Q priority classification.
	 */
	if (!fi->qos_set_untag_pcp && trust[RTL83XX_APPTRUST_PCP]) {
		dev_err(priv->dev, "PCP apptrust is not supported on this chip\n");
		return -EOPNOTSUPP;
	}

	for (i = 0; i < n; i++)
		any |= trust[i];

	if (!any)
		return regmap_clear_bits(priv->map,
					 RTL8365MB_QOS_PRIDEC_TBL_SEL_REG,
					 BIT(port));

	ret = rtl8365mb_qos_apptrust_check_shared(priv, port, trust);
	if (ret)
		return ret;

	/* Collect all slot weights into one mask and value and write them once,
	 * so a failed write cannot leave the trusted table half programmed.
	 */
	for (i = 0; i < n; i++) {
		u8 weight = trust[i] ? rtl8365mb_qos_apptrust_weight(i) :
				       RTL8365MB_QOS_WEIGHT_DISABLED;
		u8 src = rtl8365mb_qos_apptrust_src[i];
		u32 src_mask = rtl8365mb_qos_weight_mask(src);

		/* A slot missing from rtl8365mb_qos_apptrust_src[] is 0, which
		 * is the port source. Reject it. Also reject a source whose
		 * weight is in a different register than reg.
		 */
		if (WARN_ON_ONCE(src == RTL8365MB_QOS_PRIDEC_PORT ||
				 RTL8365MB_QOS_APPTRUST_REG(src) != reg))
			return -EINVAL;

		mask |= src_mask;
		val |= field_prep(src_mask, weight);
	}

	ret = regmap_update_bits(priv->map, reg, mask, val);
	if (ret)
		return ret;

	return regmap_set_bits(priv->map, RTL8365MB_QOS_PRIDEC_TBL_SEL_REG,
			       BIT(port));
}
