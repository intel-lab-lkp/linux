// SPDX-License-Identifier: GPL-2.0-only
/*
 * Sony CXD2857ER ISDB-T/ISDB-S/ISDB-S3 demodulator and CXD2868 tuner
 *
 * Copyright (c) 2021 Davin zhang <Davin@tbsdtv.com> www.Turbosight.com
 * Copyright (c) 2024 otya <otya281@gmail.com>
 */

#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/int_log.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <media/dvb_frontend.h>

#include "cxd2857er.h"
#include "cxd2857er_priv.h"

enum cxd2857er_state {
	CXD2857ER_STATE_UNKNOWN,
	CXD2857ER_STATE_SLEEP,
	CXD2857ER_STATE_ACTIVE,
};

enum cxd2857er_tuner_mode {
	CXD2857ER_TUNER_NONE,
	CXD2857ER_TUNER_TERR,
	CXD2857ER_TUNER_SAT,
};

struct cxd2857er_priv {
	struct dvb_frontend fe;
	struct i2c_adapter *i2c;
	struct cxd2857er_config config;
	/* serialises the register accesses, which use bank switching */
	struct mutex lock;
	u8 slvt;
	u8 slvx;
	bool warm;
	/* type of the output stream, read by get_frontend without the lock */
	enum fe_stream_type stream_type;
	enum cxd2857er_state state;
	enum cxd2857er_tuner_mode tuner_mode;
	/* system the demodulator is set to, SYS_UNDEFINED when asleep */
	enum fe_delivery_system system;
	const struct cxd2857er_isdbt_bw *bw;
};

/* Largest burst written to the device, without the register address */
#define CXD2857ER_MAX_WRITE	20

/*
 * The register helpers below take a pointer to an error code. They do
 * nothing if it is already set, and set it if the transfer fails, so a
 * register sequence can be written without checking every access, and
 * stops at the first error.
 */
static int cxd2857er_write(struct cxd2857er_priv *priv, u8 addr, u8 reg,
			   const u8 *data, u8 len, int *err)
{
	u8 buf[CXD2857ER_MAX_WRITE + 1];
	struct i2c_msg msg = {
		.addr = addr,
		.flags = 0,
		.buf = buf,
		.len = len + 1,
	};
	int ret;

	if (*err)
		return *err;

	if (WARN_ON(len > CXD2857ER_MAX_WRITE)) {
		*err = -EINVAL;
		return *err;
	}

	buf[0] = reg;
	memcpy(&buf[1], data, len);

	ret = i2c_transfer(priv->i2c, &msg, 1);
	if (ret != 1) {
		*err = ret < 0 ? ret : -EIO;
		dev_err(&priv->i2c->dev,
			"i2c write to 0x%02x reg 0x%02x failed (%d)\n",
			addr, reg, *err);
	}

	return *err;
}

static int cxd2857er_wr(struct cxd2857er_priv *priv, u8 addr, u8 reg, u8 val,
			int *err)
{
	return cxd2857er_write(priv, addr, reg, &val, 1, err);
}

static int cxd2857er_read(struct cxd2857er_priv *priv, u8 addr, u8 reg,
			  u8 *data, u8 len, int *err)
{
	struct i2c_msg msg[] = {
		{ .addr = addr, .flags = 0, .buf = &reg, .len = 1 },
		{ .addr = addr, .flags = I2C_M_RD, .buf = data, .len = len },
	};
	int ret;

	if (*err)
		return *err;

	ret = i2c_transfer(priv->i2c, msg, ARRAY_SIZE(msg));
	if (ret != ARRAY_SIZE(msg)) {
		*err = ret < 0 ? ret : -EIO;
		dev_err(&priv->i2c->dev,
			"i2c read from 0x%02x reg 0x%02x failed (%d)\n",
			addr, reg, *err);
	}

	return *err;
}

static int cxd2857er_set_bits(struct cxd2857er_priv *priv, u8 addr, u8 reg,
			      u8 val, u8 mask, int *err)
{
	u8 old = 0;

	if (mask != 0xff) {
		cxd2857er_read(priv, addr, reg, &old, 1, err);
		val = (val & mask) | (old & ~mask);
	}

	return cxd2857er_wr(priv, addr, reg, val, err);
}

static int cxd2857er_set_bank_bits(struct cxd2857er_priv *priv, u8 addr,
				   u8 bank, u8 reg, u8 val, u8 mask, int *err)
{
	cxd2857er_wr(priv, addr, 0x00, bank, err);

	return cxd2857er_set_bits(priv, addr, reg, val, mask, err);
}

/* The tuner is behind an I2C repeater in the demodulator. */
static int cxd2857er_i2c_repeater(struct cxd2857er_priv *priv, bool enable,
				  int *err)
{
	cxd2857er_wr(priv, priv->slvx, 0x08, enable ? 0x01 : 0x00, err);
	if (!*err)
		msleep(20);

	return *err;
}

/* Close the I2C repeater, even after an error, and keep the first error */
static int cxd2857er_i2c_repeater_off(struct cxd2857er_priv *priv, int *err)
{
	int ret = 0;

	cxd2857er_i2c_repeater(priv, false, &ret);
	if (!*err)
		*err = ret;

	return *err;
}

static int cxd2857er_tuner_wr(struct cxd2857er_priv *priv, u8 reg, u8 val,
			      int *err)
{
	return cxd2857er_wr(priv, priv->config.tuner_addr, reg, val, err);
}

static int cxd2857er_tuner_write(struct cxd2857er_priv *priv, u8 reg,
				 const u8 *data, u8 len, int *err)
{
	return cxd2857er_write(priv, priv->config.tuner_addr, reg, data,
			       len, err);
}

static int cxd2857er_tuner_read(struct cxd2857er_priv *priv, u8 reg, u8 *val,
				int *err)
{
	return cxd2857er_read(priv, priv->config.tuner_addr, reg, val, 1,
			      err);
}

static u8 cxd2857er_tuner_xtal_reg(struct cxd2857er_priv *priv)
{
	return priv->config.tuner_xtal == CXD2857ER_TUNER_XTAL_24000_KHZ ?
	       0x03 : 0x02;
}

/* RSSI of the terrestrial input, in 0.01 dBm. Needs the I2C repeater. */
static int cxd2857er_read_rssi_isdbt(struct cxd2857er_priv *priv,
				     u32 frequency_khz, s32 *rssi)
{
	static const u8 agc_on[] = { 0xc4, 0x41 };
	static const u8 agc_start[] = { 0x7e, 0x06 };
	static const u8 sel_ifagc[] = { 0x05, 0x01 };
	static const u8 sel_rfagc[] = { 0x03, 0x01 };
	u8 ifagc = 0, rfagc = 0, cpu = 0, offset = 0, bpf = 0;
	s32 ifgain, rfgain, rfgain_max, if_bpf_gc;
	s32 agc_x140, max_agc_x140;
	unsigned int i;
	int ret = 0;

	cxd2857er_tuner_write(priv, 0x87, agc_on, sizeof(agc_on), &ret);
	cxd2857er_tuner_write(priv, 0x17, agc_start, sizeof(agc_start), &ret);
	if (ret)
		return ret;

	usleep_range(4000, 5000);

	cxd2857er_tuner_read(priv, 0x1a, &cpu, &ret);
	if (!ret && cpu)
		ret = -EIO;
	cxd2857er_tuner_read(priv, 0x19, &offset, &ret);
	cxd2857er_tuner_write(priv, 0x59, sel_ifagc, sizeof(sel_ifagc), &ret);
	cxd2857er_tuner_read(priv, 0x5b, &ifagc, &ret);
	cxd2857er_tuner_write(priv, 0x59, sel_rfagc, sizeof(sel_rfagc), &ret);
	cxd2857er_tuner_read(priv, 0x5b, &rfagc, &ret);
	cxd2857er_tuner_wr(priv, 0x59, 0x04, &ret);
	cxd2857er_tuner_wr(priv, 0x88, 0x00, &ret);
	cxd2857er_tuner_wr(priv, 0x87, 0xc0, &ret);
	cxd2857er_tuner_read(priv, 0x69, &bpf, &ret);
	if (ret)
		return ret;

	if_bpf_gc = cxd2857er_if_bpf_gc[bpf & 0x0f] * 100;
	agc_x140 = ifagc * 140;
	if (agc_x140 >= 10200)
		ifgain = if_bpf_gc + 820;
	else if (agc_x140 >= 7650)
		ifgain = if_bpf_gc + 1520 -
			 (700 * (agc_x140 - 7650) + 1275) / 2550;
	else
		ifgain = if_bpf_gc + 3860 - (agc_x140 * 780 + 1275) / 2550;

	max_agc_x140 = max(ifagc, rfagc) * 140;

	for (i = 0; i < ARRAY_SIZE(cxd2857er_rfgain_max) - 1; i++)
		if (frequency_khz < cxd2857er_rfgain_max[i].frequency_khz)
			break;
	rfgain_max = cxd2857er_rfgain_max[i].gain;

	for (i = 0; i < ARRAY_SIZE(cxd2857er_rfgain_curve); i++)
		if (max_agc_x140 < cxd2857er_rfgain_curve[i].agc_x140)
			break;
	if (i == ARRAY_SIZE(cxd2857er_rfgain_curve)) {
		rfgain = rfgain_max - 8384;
	} else if (i == 0) {
		rfgain = rfgain_max;
	} else {
		const struct cxd2857er_rfgain_segment *s =
			&cxd2857er_rfgain_curve[i - 1];

		rfgain = rfgain_max - s->offset -
			 ((max_agc_x140 - s->agc_x140) * s->slope + 12750) /
			 25500;
	}

	*rssi = -ifgain - rfgain - sign_extend32(offset & 0x0f, 3) * 100;

	return 0;
}

/* RF level of the satellite input, in 0.001 dBm */
static int cxd2857er_read_rflevel_sat(struct cxd2857er_priv *priv,
				      s32 *rflevel)
{
	u8 data[2] = {};
	u32 ifagc, agc;
	int ret = 0;

	cxd2857er_wr(priv, priv->slvt, 0x00, 0xa0, &ret);
	cxd2857er_read(priv, priv->slvt, 0x1f, data, sizeof(data), &ret);
	if (ret)
		return ret;

	ifagc = ((data[0] & 0x1f) << 8) | data[1];
	/* ifagc * 14 / 4.03, in 0.01 dB, rounded half up */
	agc = (ifagc * 1400 + 202) / 403;
	*rflevel = ((s32)agc - 9700) * 10;

	return 0;
}

static s32 cxd2857er_cn_lookup(const struct cxd2857er_cn_entry *table,
			       size_t len, u32 value)
{
	size_t i;

	for (i = 1; i < len; i++)
		if (table[i].value < value)
			break;

	return table[i - 1].cnr;
}

/* CNR in 0.001 dB; *valid is false if the demodulator has no value yet */
static int cxd2857er_read_cnr_sat(struct cxd2857er_priv *priv, s32 *cnr,
				  bool *valid)
{
	u8 data[4] = {};
	u32 value;
	int ret = 0;

	*valid = false;

	if (priv->system == SYS_ISDBS3) {
		cxd2857er_wr(priv, priv->slvt, 0x00, 0xd0, &ret);
		cxd2857er_read(priv, priv->slvt, 0xf3, data, 4, &ret);
		if (ret || !(data[0] & 0x01))
			return ret;
		value = ((data[1] << 16) | (data[2] << 8) | data[3]) & 0x1ffff;
		*cnr = cxd2857er_cn_lookup(cxd2857er_isdbs3_cn,
					   ARRAY_SIZE(cxd2857er_isdbs3_cn),
					   value);
	} else {
		cxd2857er_wr(priv, priv->slvt, 0x00, 0xa1, &ret);
		cxd2857er_read(priv, priv->slvt, 0x10, data, 3, &ret);
		if (ret || !(data[0] & 0x01))
			return ret;
		value = ((data[1] << 8) | data[2]) & 0x1fff;
		*cnr = cxd2857er_cn_lookup(cxd2857er_isdbs_cn,
					   ARRAY_SIZE(cxd2857er_isdbs_cn),
					   value);
	}
	*valid = true;

	return 0;
}

/* CNR in 0.001 dB; *valid is false if the demodulator has no value yet */
static int cxd2857er_read_cnr_isdbt(struct cxd2857er_priv *priv, s32 *cnr,
				    bool *valid)
{
	u8 data[2] = {};
	u32 value;
	int ret = 0;

	*valid = false;

	cxd2857er_wr(priv, priv->slvt, 0x00, 0x60, &ret);
	cxd2857er_read(priv, priv->slvt, 0x28, data, sizeof(data), &ret);
	if (ret)
		return ret;

	value = (data[0] << 8) | data[1];
	if (!value)
		return 0;

	/* 10 * log10(value / 8) dB, with an offset of -1.5 dB */
	*cnr = (s32)div_u64((u64)intlog10(value) * 10000, 1 << 24) -
	       9031 - 1500;
	*valid = true;

	return 0;
}

static int cxd2857er_tuner_init(struct cxd2857er_priv *priv)
{
	static const u8 data5e[] = { 0x15, 0x00, 0x00 };
	static const u8 data99[] = { 0x7a, 0x01 };
	static const u8 data7b[] = { 0x02, 0x01 };
	bool ext_ref = priv->config.tuner_index > 1;
	u8 id = 0, cpu = 0;
	int ret = 0;
	/* registers 0x81 to 0x94 */
	u8 data81[] = {
		/* crystal / reference frequency */
		priv->config.tuner_xtal == CXD2857ER_TUNER_XTAL_24000_KHZ ?
			0x18 : 0x10,
		/* crystal oscillator, REFOUT and GPIO0 */
		ext_ref ? 0x00 : 0x84,
		ext_ref ? 0x00 : 0xa4,
		ext_ref ? 0x00 : 0x80,
		ext_ref ? 0x00 : 0x01,
		0x10,
		/* clock enable for the internal logic, CPU boot-up */
		0xc4, 0x40,
		0x10,
		/* internal RF AGC */
		0x00, 0x45, 0x75,
		/* analog block */
		0x07, 0x08, 0x00, 0x00, 0x10, 0x20, 0x0a, 0x00,
	};

	cxd2857er_tuner_read(priv, 0x7f, &id, &ret);
	if (ret)
		return ret;
	dev_dbg(&priv->i2c->dev, "tuner id 0x%02x\n", id & 0xfc);

	cxd2857er_tuner_wr(priv, 0x01, 0x00, &ret);
	cxd2857er_tuner_wr(priv, 0x67, 0x00, &ret);
	cxd2857er_tuner_wr(priv, 0x43, 0x06, &ret);
	cxd2857er_tuner_wr(priv, 0x45, 0x02, &ret);
	cxd2857er_tuner_write(priv, 0x5e, data5e, sizeof(data5e), &ret);
	cxd2857er_tuner_wr(priv, 0x0c, 0x14, &ret);
	cxd2857er_tuner_wr(priv, 0x0d, 0x00, &ret);
	cxd2857er_tuner_write(priv, 0x99, data99, sizeof(data99), &ret);
	cxd2857er_tuner_write(priv, 0x81, data81, sizeof(data81), &ret);
	cxd2857er_tuner_wr(priv, 0x9b, 0x00, &ret);
	if (ret)
		return ret;

	/* wait for the CPU of the tuner to boot */
	usleep_range(10000, 11000);

	cxd2857er_tuner_read(priv, 0x1a, &cpu, &ret);
	if (ret)
		return ret;
	if (cpu) {
		dev_err(&priv->i2c->dev, "tuner CPU error 0x%02x\n", cpu);
		return -EIO;
	}

	cxd2857er_tuner_wr(priv, 0x74, 0x12, &ret);
	cxd2857er_tuner_wr(priv, 0x67, 0x00, &ret);
	cxd2857er_tuner_wr(priv, 0x88, 0x00, &ret);
	cxd2857er_tuner_wr(priv, 0x87, 0xc0, &ret);
	cxd2857er_tuner_wr(priv, 0x80, 0x01, &ret);
	cxd2857er_tuner_wr(priv, 0x41, 0x07, &ret);
	cxd2857er_tuner_wr(priv, 0x42, 0x00, &ret);
	cxd2857er_tuner_wr(priv, 0x46, 0x00, &ret);
	cxd2857er_tuner_write(priv, 0x7b, data7b, sizeof(data7b), &ret);

	return ret;
}

static int cxd2857er_tuner_tune_sat(struct cxd2857er_priv *priv,
				    u32 frequency_khz)
{
	static const u8 data6a[] = { 0x00, 0x00 };
	static const u8 data74[] = { 0x12, 0xf9, 0x0f, 0x25, 0x44 };
	bool isdbs3 = priv->system == SYS_ISDBS3;
	/* the high band is for the left-hand circular IFs of ISDB-S3 */
	bool high = isdbs3 && frequency_khz > 2150000;
	u32 f = (frequency_khz + 2) / 4;
	u8 data04[] = {
		0xc4, 0x40, cxd2857er_tuner_xtal_reg(priv),
		isdbs3 ? 0x00 : 0x80,
		isdbs3 ? 0xb4 : 0x70,
		isdbs3 ? 0x78 : 0x1e,
		isdbs3 ? 0x08 : 0x02,
		isdbs3 ? 0x30 : 0x24,
	};
	u8 data0c[] = {
		high ? 0xfc : 0xfe,
		high ? 0x32 : 0x22,
		0x9e, 0x16,
		f & 0xff, (f >> 8) & 0xff, (f >> 16) & 0x0f,
		0xff, 0x00, 0x01,
	};
	int ret = 0;

	cxd2857er_tuner_wr(priv, 0x15, 0x12, &ret);
	cxd2857er_tuner_write(priv, 0x6a, data6a, sizeof(data6a), &ret);
	cxd2857er_tuner_write(priv, 0x74, data74, sizeof(data74), &ret);
	cxd2857er_tuner_wr(priv, 0x75, 0xf9, &ret);
	cxd2857er_tuner_wr(priv, 0x40, 0x07, &ret);
	cxd2857er_tuner_wr(priv, 0x41, 0x07, &ret);
	cxd2857er_tuner_wr(priv, 0x45, 0x03, &ret);
	cxd2857er_tuner_wr(priv, 0x48, 0x07, &ret);
	cxd2857er_tuner_write(priv, 0x04, data04, sizeof(data04), &ret);
	if (high) {
		cxd2857er_tuner_wr(priv, 0x45, 0x02, &ret);
		cxd2857er_tuner_wr(priv, 0x01, 0x03, &ret);
	} else {
		cxd2857er_tuner_wr(priv, 0x43, 0x04, &ret);
		cxd2857er_tuner_wr(priv, 0x01, 0x01, &ret);
	}
	cxd2857er_tuner_write(priv, 0x0c, data0c, sizeof(data0c), &ret);
	if (ret)
		return ret;

	/* wait for the tuner to settle */
	usleep_range(10000, 11000);

	cxd2857er_tuner_wr(priv, 0x05, 0x00, &ret);
	cxd2857er_tuner_wr(priv, 0x04, 0xc0, &ret);

	return ret;
}

static int cxd2857er_tuner_tune_terr(struct cxd2857er_priv *priv,
				     u32 frequency_khz)
{
	static const u8 data74[] = { 0x12, 0xf9, 0x0f, 0x05, 0x44 };
	static const u8 data87[] = { 0xc4, 0x40 };
	static const u8 data91[] = { 0x0a, 0x0f };
	static const u8 data9c[] = { 0x90, 0x00 };
	const struct cxd2857er_isdbt_bw *bw = priv->bw;
	u8 data5e[] = {
		0xee, 0x02, 0x9e, 0x67, cxd2857er_tuner_xtal_reg(priv),
		0x38, 0x1e, 0x02, 0x24,
	};
	/* registers 0x68 to 0x74 */
	u8 data68[] = {
		0x00,
		/* RF gain: auto; IF_BPF_GC: 7 */
		0x87,
		0x00,
		/* RF overload and internal RF AGC levels, same in all bands */
		0x0d, 0x33,
		/* IF filter centre offset 0, and bandwidth */
		bw->tuner_bw,
		(u8)bw->tuner_fif_offset & 0x1f,
		(u8)bw->tuner_bw_offset & 0x1f,
		/* RF frequency in kHz */
		frequency_khz & 0xff,
		(frequency_khz >> 8) & 0xff,
		(frequency_khz >> 16) & 0x1f,
		0xff, 0x11,
	};
	int ret = 0;

	cxd2857er_tuner_wr(priv, 0x01, 0x00, &ret);
	cxd2857er_tuner_write(priv, 0x74, data74, sizeof(data74), &ret);
	cxd2857er_tuner_write(priv, 0x87, data87, sizeof(data87), &ret);
	cxd2857er_tuner_wr(priv, 0x79, 0xa1, &ret);
	cxd2857er_tuner_wr(priv, 0x7d, 0x00, &ret);
	cxd2857er_tuner_wr(priv, 0x8d, 0x00, &ret);
	cxd2857er_tuner_wr(priv, 0x8e, 0x08, &ret);
	cxd2857er_tuner_write(priv, 0x91, data91, sizeof(data91), &ret);
	cxd2857er_tuner_write(priv, 0x9c, data9c, sizeof(data9c), &ret);
	cxd2857er_tuner_write(priv, 0x5e, data5e, sizeof(data5e), &ret);
	cxd2857er_set_bits(priv, priv->config.tuner_addr, 0x67, 0x00, 0x02,
			   &ret);
	cxd2857er_tuner_write(priv, 0x68, data68, sizeof(data68), &ret);
	if (ret)
		return ret;

	/* wait for the tuner to settle */
	msleep(50);

	cxd2857er_tuner_wr(priv, 0x88, 0x00, &ret);
	cxd2857er_tuner_wr(priv, 0x87, 0xc0, &ret);

	return ret;
}

/* Tune the tuner. Needs the I2C repeater. */
static int cxd2857er_tuner_tune(struct cxd2857er_priv *priv,
				u32 frequency_khz)
{
	static const u8 data5e[] = { 0x15, 0x00, 0x00 };
	enum cxd2857er_tuner_mode mode;
	int ret = 0;

	mode = priv->system == SYS_ISDBT ? CXD2857ER_TUNER_TERR :
	       CXD2857ER_TUNER_SAT;

	if (priv->tuner_mode == CXD2857ER_TUNER_TERR &&
	    mode == CXD2857ER_TUNER_SAT) {
		cxd2857er_tuner_wr(priv, 0x74, 0x02, &ret);
		cxd2857er_set_bits(priv, priv->config.tuner_addr, 0x67,
				   0x00, 0xfe, &ret);
		cxd2857er_tuner_write(priv, 0x5e, data5e, sizeof(data5e), &ret);
		cxd2857er_tuner_wr(priv, 0x88, 0x00, &ret);
		cxd2857er_tuner_wr(priv, 0x87, 0xc0, &ret);
		if (ret)
			return ret;
	}
	priv->tuner_mode = mode;

	if (mode == CXD2857ER_TUNER_SAT)
		return cxd2857er_tuner_tune_sat(priv, frequency_khz);

	return cxd2857er_tuner_tune_terr(priv, frequency_khz);
}

/* MPEG-2 TS output (ISDB-T, ISDB-S): 8-bit parallel */
static int cxd2857er_set_ts_clock(struct cxd2857er_priv *priv, int *err)
{
	u8 slvt = priv->slvt;

	cxd2857er_wr(priv, slvt, 0x00, 0x00, err);
	/* TS rate control off, TS input on */
	cxd2857er_set_bits(priv, slvt, 0xd3, 0x01, 0x01, err);
	cxd2857er_set_bits(priv, slvt, 0xde, 0x00, 0x01, err);
	cxd2857er_set_bits(priv, slvt, 0xda, 0x00, 0x01, err);
	/* TS clock period */
	cxd2857er_wr(priv, slvt, 0xd9, 0x08, err);
	/* TS clock frequency (OREG_CKSEL_TSTLVIF), with the clock stopped */
	cxd2857er_set_bits(priv, slvt, 0x32, 0x00, 0x01, err);
	cxd2857er_set_bits(priv, slvt, 0x33, 0x01, 0x03, err);
	cxd2857er_set_bits(priv, slvt, 0x32, 0x01, 0x01, err);
	/* OREG_TSIF_PCK_LENGTH in banks 0x10 and 0x40 */
	cxd2857er_wr(priv, slvt, 0x00, 0x10, err);
	cxd2857er_set_bits(priv, slvt, 0x66, 0x01, 0x01, err);
	cxd2857er_wr(priv, slvt, 0x00, 0x40, err);

	return cxd2857er_set_bits(priv, slvt, 0x66, 0x01, 0x01, err);
}

/* TLV output (ISDB-S3): 8-bit parallel */
static int cxd2857er_set_tlv_clock(struct cxd2857er_priv *priv, int *err)
{
	u8 slvt = priv->slvt;

	cxd2857er_wr(priv, slvt, 0x00, 0x01, err);
	cxd2857er_set_bits(priv, slvt, 0xe7, 0x01, 0x01, err);
	/* OTLV_SERIALEN = 0, OTLV_PAR2SEL = 0 */
	cxd2857er_set_bank_bits(priv, slvt, 0x01, 0xc1, 0x00, 0x80, err);
	cxd2857er_set_bank_bits(priv, slvt, 0x01, 0xcf, 0x00, 0x01, err);
	cxd2857er_wr(priv, slvt, 0x00, 0x56, err);
	cxd2857er_set_bits(priv, slvt, 0x83, 0x04, 0x07, err);
	/* TLV clock frequency, with the clock stopped */
	cxd2857er_wr(priv, slvt, 0x00, 0x00, err);
	cxd2857er_set_bits(priv, slvt, 0x32, 0x00, 0x01, err);
	cxd2857er_set_bits(priv, slvt, 0x33, 0x02, 0x03, err);

	return cxd2857er_set_bits(priv, slvt, 0x32, 0x01, 0x01, err);
}

/* Soft reset, then start or stop the TS or TLV output */
static int cxd2857er_set_stream_output(struct cxd2857er_priv *priv,
				       bool enable, int *err)
{
	u8 sel = 0;

	cxd2857er_wr(priv, priv->slvt, 0x00, 0x00, err);
	cxd2857er_wr(priv, priv->slvt, 0xfe, 0x01, err);
	/* OREG_TSTLVALPSEL */
	cxd2857er_read(priv, priv->slvt, 0xa9, &sel, 1, err);
	if (*err)
		return *err;

	if (!(sel & 0x03)) {
		/* TS output */
		cxd2857er_wr(priv, priv->slvt, 0x00, 0x00, err);
		cxd2857er_wr(priv, priv->slvt, 0xc3, enable ? 0x00 : 0x01, err);
	} else if (sel & 0x01) {
		/* TLV output */
		cxd2857er_wr(priv, priv->slvt, 0x00, 0x01, err);
		cxd2857er_wr(priv, priv->slvt, 0xc0, enable ? 0x00 : 0x01, err);
	}

	return *err;
}

/* Put the TSDATA pins in high impedance or drive them */
static int cxd2857er_set_ts_hiz(struct cxd2857er_priv *priv, bool hiz,
				int *err)
{
	cxd2857er_wr(priv, priv->slvt, 0x00, 0x00, err);

	return cxd2857er_wr(priv, priv->slvt, 0x81, hiz ? 0xff : 0x00, err);
}

static int cxd2857er_sleep_isdbt(struct cxd2857er_priv *priv, int *err)
{
	static const u8 data38[] = { 0x01, 0x02 };
	u8 slvt = priv->slvt, slvx = priv->slvx;

	cxd2857er_wr(priv, slvt, 0x00, 0x10, err);
	cxd2857er_wr(priv, slvt, 0x69, 0x05, err);
	cxd2857er_wr(priv, slvt, 0x6b, 0x07, err);
	cxd2857er_wr(priv, slvt, 0x9d, 0x14, err);
	cxd2857er_wr(priv, slvt, 0xd3, 0x00, err);
	cxd2857er_wr(priv, slvt, 0xed, 0x01, err);
	cxd2857er_wr(priv, slvt, 0xe2, 0x4e, err);
	cxd2857er_wr(priv, slvt, 0xf2, 0x03, err);
	cxd2857er_wr(priv, slvt, 0xde, 0x32, err);
	cxd2857er_wr(priv, slvt, 0x00, 0x15, err);
	cxd2857er_wr(priv, slvt, 0xde, 0x03, err);
	cxd2857er_wr(priv, slvt, 0x00, 0x17, err);
	cxd2857er_write(priv, slvt, 0x38, data38, sizeof(data38), err);
	cxd2857er_wr(priv, slvt, 0x00, 0x1e, err);
	cxd2857er_wr(priv, slvt, 0x73, 0x00, err);
	cxd2857er_wr(priv, slvt, 0x00, 0x63, err);
	cxd2857er_wr(priv, slvt, 0x81, 0x01, err);
	/* TADC setting */
	cxd2857er_wr(priv, slvx, 0x00, 0x00, err);
	cxd2857er_wr(priv, slvx, 0x18, 0x01, err);
	cxd2857er_wr(priv, slvt, 0x00, 0x00, err);
	cxd2857er_wr(priv, slvt, 0x49, 0x33, err);
	cxd2857er_wr(priv, slvt, 0x4b, 0x21, err);
	/* demodulator soft reset, clock off, TS/TLV select to default */
	cxd2857er_wr(priv, slvt, 0xfe, 0x01, err);
	cxd2857er_wr(priv, slvt, 0x2c, 0x00, err);
	cxd2857er_wr(priv, slvt, 0xa9, 0x00, err);
	/* demodulator mode to default */
	return cxd2857er_wr(priv, slvx, 0x17, 0x01, err);
}

static int cxd2857er_sleep_sat(struct cxd2857er_priv *priv, int *err)
{
	static const u8 data43[] = { 0x0a, 0x0a };
	u8 slvt = priv->slvt, slvx = priv->slvx;

	if (priv->system == SYS_ISDBS3) {
		cxd2857er_wr(priv, slvt, 0x00, 0xa3, err);
		cxd2857er_write(priv, slvt, 0x43, data43, sizeof(data43), err);
	}
	cxd2857er_wr(priv, slvx, 0x00, 0x00, err);
	cxd2857er_wr(priv, slvx, 0x18, 0x01, err);
	cxd2857er_wr(priv, slvt, 0x00, 0x00, err);
	cxd2857er_wr(priv, slvt, 0x6a, 0x11, err);
	cxd2857er_wr(priv, slvt, 0x4b, 0x21, err);
	cxd2857er_wr(priv, slvx, 0x28, 0x13, err);
	cxd2857er_wr(priv, slvt, 0xfe, 0x01, err);
	cxd2857er_wr(priv, slvt, 0x2c, 0x00, err);
	cxd2857er_wr(priv, slvt, 0xa9, 0x00, err);
	cxd2857er_wr(priv, slvt, 0x2d, 0x00, err);
	cxd2857er_wr(priv, slvx, 0x17, 0x01, err);
	cxd2857er_wr(priv, slvt, 0x00, 0xa0, err);

	return cxd2857er_wr(priv, slvt, 0xd7, 0xa0, err);
}

static int cxd2857er_do_sleep(struct cxd2857er_priv *priv)
{
	int ret = 0;

	if (priv->state == CXD2857ER_STATE_ACTIVE) {
		cxd2857er_set_stream_output(priv, false, &ret);
		cxd2857er_wr(priv, priv->slvt, 0x00, 0x00, &ret);
		cxd2857er_set_bits(priv, priv->slvt, 0x80, 0x1f, 0x1f, &ret);
		cxd2857er_set_ts_hiz(priv, true, &ret);

		switch (priv->system) {
		case SYS_ISDBT:
			cxd2857er_sleep_isdbt(priv, &ret);
			break;
		case SYS_ISDBS:
		case SYS_ISDBS3:
			cxd2857er_sleep_sat(priv, &ret);
			break;
		default:
			break;
		}
		if (ret)
			return ret;
	}

	priv->state = CXD2857ER_STATE_SLEEP;
	priv->tuner_mode = CXD2857ER_TUNER_NONE;
	priv->system = SYS_UNDEFINED;
	WRITE_ONCE(priv->stream_type, FE_STREAM_TYPE_UNKNOWN);

	return 0;
}

static int cxd2857er_isdbt_band_setting(struct cxd2857er_priv *priv,
					int *err)
{
	const struct cxd2857er_isdbt_bw *bw = priv->bw;
	u8 slvt = priv->slvt;
	u8 iffreq[] = {
		(bw->iffreq >> 16) & 0xff,
		(bw->iffreq >> 8) & 0xff,
		bw->iffreq & 0xff,
	};

	cxd2857er_wr(priv, slvt, 0x00, 0x10, err);
	cxd2857er_write(priv, slvt, 0x9f, bw->nominal_rate,
			sizeof(bw->nominal_rate), err);
	cxd2857er_write(priv, slvt, 0xa6, bw->itb_coef, sizeof(bw->itb_coef),
			err);
	cxd2857er_write(priv, slvt, 0xb6, iffreq, sizeof(iffreq), err);
	cxd2857er_wr(priv, slvt, 0xd7, bw->channel_width, err);
	cxd2857er_write(priv, slvt, 0xd9, bw->reg_10_d9,
			sizeof(bw->reg_10_d9), err);
	cxd2857er_wr(priv, slvt, 0x00, 0x12, err);
	cxd2857er_wr(priv, slvt, 0x71, bw->reg_12_71, err);
	cxd2857er_wr(priv, slvt, 0x00, 0x15, err);

	return cxd2857er_wr(priv, slvt, 0xbe, bw->reg_15_be, err);
}

static int cxd2857er_sleep_to_isdbt(struct cxd2857er_priv *priv)
{
	static const u8 datace[] = { 0x00, 0x00 };
	static const u8 data38[] = { 0x00, 0x03 };
	static const u8 data33[] = { 0x00, 0x03, 0x3b };
	static const u8 dataa8[] = { 0xb7, 0x1b };
	u8 slvt = priv->slvt, slvx = priv->slvx;
	int ret = 0;

	cxd2857er_set_ts_clock(priv, &ret);
	cxd2857er_wr(priv, slvx, 0x00, 0x00, &ret);
	cxd2857er_wr(priv, slvx, 0x17, 0x06, &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0x00, &ret);
	cxd2857er_wr(priv, slvt, 0xa9, 0x00, &ret);
	cxd2857er_wr(priv, slvt, 0x2c, 0x01, &ret);
	cxd2857er_wr(priv, slvt, 0x4b, 0x74, &ret);
	cxd2857er_wr(priv, slvt, 0x49, 0x00, &ret);
	cxd2857er_wr(priv, slvx, 0x18, 0x00, &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0x11, &ret);
	cxd2857er_wr(priv, slvt, 0x6a, 0x50, &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0x10, &ret);
	cxd2857er_wr(priv, slvt, 0xa5, 0x01, &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0x00, &ret);
	cxd2857er_write(priv, slvt, 0xce, datace, sizeof(datace), &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0x10, &ret);
	cxd2857er_wr(priv, slvt, 0x69, 0x04, &ret);
	cxd2857er_wr(priv, slvt, 0x6b, 0x03, &ret);
	cxd2857er_wr(priv, slvt, 0x9d, 0x50, &ret);
	cxd2857er_wr(priv, slvt, 0xd3, 0x06, &ret);
	cxd2857er_wr(priv, slvt, 0xed, 0x00, &ret);
	cxd2857er_wr(priv, slvt, 0xe2, 0xce, &ret);
	cxd2857er_wr(priv, slvt, 0xf2, 0x13, &ret);
	cxd2857er_wr(priv, slvt, 0xde, 0x2e, &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0x15, &ret);
	cxd2857er_wr(priv, slvt, 0xde, 0x02, &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0x17, &ret);
	cxd2857er_write(priv, slvt, 0x38, data38, sizeof(data38), &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0x1e, &ret);
	cxd2857er_wr(priv, slvt, 0x73, 0x68, &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0x63, &ret);
	cxd2857er_wr(priv, slvt, 0x81, 0x00, &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0x11, &ret);
	cxd2857er_write(priv, slvt, 0x33, data33, sizeof(data33), &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0x60, &ret);
	cxd2857er_write(priv, slvt, 0xa8, dataa8, sizeof(dataa8), &ret);
	cxd2857er_isdbt_band_setting(priv, &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0x00, &ret);
	cxd2857er_set_bits(priv, slvt, 0x80, 0x08, 0x1f, &ret);
	cxd2857er_set_ts_hiz(priv, false, &ret);

	return ret;
}

static int cxd2857er_sleep_to_isdbs(struct cxd2857er_priv *priv)
{
	static const u8 datace[] = { 0x00, 0x00 };
	static const u8 data20[] = { 0x07, 0x37, 0x0a };
	u8 slvt = priv->slvt, slvx = priv->slvx;
	int ret = 0;

	cxd2857er_set_ts_clock(priv, &ret);
	cxd2857er_wr(priv, slvx, 0x00, 0x00, &ret);
	cxd2857er_wr(priv, slvx, 0x17, 0x0c, &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0x00, &ret);
	cxd2857er_wr(priv, slvt, 0x2d, 0x00, &ret);
	cxd2857er_wr(priv, slvt, 0xa9, 0x00, &ret);
	cxd2857er_wr(priv, slvt, 0x2c, 0x01, &ret);
	cxd2857er_wr(priv, slvx, 0x28, 0x31, &ret);
	cxd2857er_wr(priv, slvt, 0x4b, 0x31, &ret);
	cxd2857er_wr(priv, slvt, 0x6a, 0x00, &ret);
	cxd2857er_wr(priv, slvx, 0x18, 0x00, &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0x00, &ret);
	cxd2857er_wr(priv, slvt, 0x20, 0x01, &ret);
	cxd2857er_write(priv, slvt, 0xce, datace, sizeof(datace), &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0xae, &ret);
	cxd2857er_write(priv, slvt, 0x20, data20, sizeof(data20), &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0xa0, &ret);
	cxd2857er_wr(priv, slvt, 0xd7, 0x00, &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0x00, &ret);
	cxd2857er_set_bits(priv, slvt, 0x80, 0x10, 0x1f, &ret);
	cxd2857er_set_ts_hiz(priv, false, &ret);

	return ret;
}

static int cxd2857er_sleep_to_isdbs3(struct cxd2857er_priv *priv)
{
	static const u8 data43[] = { 0x0b, 0x0b };
	static const u8 data46[] = { 0x04, 0x91 };
	static const u8 data61[] = { 0x48, 0xfe, 0x4e, 0x6e, 0xfe };
	static const u8 data67[] = { 0x4e, 0x6e };
	static const u8 data90[] = { 0x10, 0x03, 0x10 };
	static const u8 data18[] = { 0x33, 0xeb };
	static const u8 data21[] = { 0x4e, 0x80, 0x80, 0x10 };
	static const u8 data51[] = { 0xb3, 0xb3, 0xc3 };
	static const u8 datad6[] = { 0x60, 0x70 };
	static const u8 data20[] = { 0x08, 0x70, 0x64 };
	u8 slvt = priv->slvt, slvx = priv->slvx;
	int ret = 0;

	cxd2857er_set_tlv_clock(priv, &ret);
	cxd2857er_wr(priv, slvx, 0x00, 0x00, &ret);
	cxd2857er_wr(priv, slvx, 0x17, 0x0d, &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0x00, &ret);
	cxd2857er_wr(priv, slvt, 0x2d, 0x00, &ret);
	/* TLV output (OREG_TSTLVSEL = 1) */
	cxd2857er_wr(priv, slvt, 0xa9, 0x01, &ret);
	cxd2857er_wr(priv, slvt, 0x2c, 0x01, &ret);
	cxd2857er_wr(priv, slvx, 0x28, 0x31, &ret);
	cxd2857er_wr(priv, slvt, 0x4b, 0x31, &ret);
	cxd2857er_wr(priv, slvt, 0x6a, 0x00, &ret);
	cxd2857er_wr(priv, slvx, 0x18, 0x00, &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0x00, &ret);
	cxd2857er_wr(priv, slvt, 0x20, 0x01, &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0xa3, &ret);
	cxd2857er_write(priv, slvt, 0x43, data43, sizeof(data43), &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0xae, &ret);
	cxd2857er_write(priv, slvt, 0x46, data46, sizeof(data46), &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0xb6, &ret);
	cxd2857er_wr(priv, slvt, 0x74, 0x59, &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0xd5, &ret);
	cxd2857er_write(priv, slvt, 0x61, data61, sizeof(data61), &ret);
	cxd2857er_write(priv, slvt, 0x67, data67, sizeof(data67), &ret);
	cxd2857er_write(priv, slvt, 0x90, data90, sizeof(data90), &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0xd6, &ret);
	cxd2857er_write(priv, slvt, 0x18, data18, sizeof(data18), &ret);
	cxd2857er_wr(priv, slvt, 0x1c, 0x59, &ret);
	cxd2857er_wr(priv, slvt, 0x1e, 0x6e, &ret);
	cxd2857er_write(priv, slvt, 0x21, data21, sizeof(data21), &ret);
	cxd2857er_write(priv, slvt, 0x51, data51, sizeof(data51), &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0xda, &ret);
	cxd2857er_wr(priv, slvt, 0xbc, 0x02, &ret);
	cxd2857er_write(priv, slvt, 0xd6, datad6, sizeof(datad6), &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0xae, &ret);
	cxd2857er_write(priv, slvt, 0x20, data20, sizeof(data20), &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0xda, &ret);
	cxd2857er_wr(priv, slvt, 0xcb, 0x01, &ret);
	cxd2857er_wr(priv, slvt, 0xc1, 0x01, &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0xa0, &ret);
	cxd2857er_wr(priv, slvt, 0xd7, 0x00, &ret);
	cxd2857er_wr(priv, slvt, 0x00, 0x00, &ret);
	cxd2857er_set_bits(priv, slvt, 0x80, 0x10, 0x1f, &ret);
	cxd2857er_set_ts_hiz(priv, false, &ret);

	return ret;
}

/*
 * ISDB-S: select the TS by its TS_ID. Without a valid TS_ID, select the
 * first TS of the carrier by its relative number (0) instead.
 */
static int cxd2857er_set_isdbs_tsid(struct cxd2857er_priv *priv,
				    u32 stream_id)
{
	bool relative = stream_id == 0 || stream_id > 0xffff;
	u16 id = relative ? 0 : stream_id;
	u8 data[] = { id >> 8, id & 0xff, relative };
	int ret = 0;

	cxd2857er_wr(priv, priv->slvt, 0x00, 0xc0, &ret);
	cxd2857er_write(priv, priv->slvt, 0xe9, data, sizeof(data), &ret);

	return ret;
}

/* ISDB-S3: select the stream by its 16-bit transmission stream ID */
static int cxd2857er_set_isdbs3_stream_id(struct cxd2857er_priv *priv,
					  u32 stream_id)
{
	u8 data[] = { (stream_id >> 8) & 0xff, stream_id & 0xff };
	int ret = 0;

	cxd2857er_wr(priv, priv->slvt, 0x00, 0xd0, &ret);
	cxd2857er_write(priv, priv->slvt, 0x87, data, sizeof(data), &ret);

	return ret;
}

static int cxd2857er_set_system(struct cxd2857er_priv *priv,
				struct dtv_frontend_properties *c)
{
	enum fe_delivery_system system = c->delivery_system;
	int ret = 0;

	if (priv->state == CXD2857ER_STATE_ACTIVE && priv->system == system) {
		/* only stop the output and change the band or the stream */
		switch (system) {
		case SYS_ISDBT:
			cxd2857er_wr(priv, priv->slvt, 0x00, 0x00, &ret);
			cxd2857er_wr(priv, priv->slvt, 0xc3, 0x01, &ret);
			return cxd2857er_isdbt_band_setting(priv, &ret);
		case SYS_ISDBS:
			ret = cxd2857er_set_isdbs_tsid(priv, c->stream_id);
			cxd2857er_wr(priv, priv->slvt, 0x00, 0x00, &ret);
			return cxd2857er_wr(priv, priv->slvt, 0xc3, 0x01, &ret);
		case SYS_ISDBS3:
			ret = cxd2857er_set_isdbs3_stream_id(priv, c->stream_id);
			cxd2857er_wr(priv, priv->slvt, 0x00, 0x01, &ret);
			return cxd2857er_wr(priv, priv->slvt, 0xc0, 0x01, &ret);
		default:
			return -EINVAL;
		}
	}

	if (priv->state == CXD2857ER_STATE_ACTIVE) {
		ret = cxd2857er_do_sleep(priv);
		if (ret)
			return ret;
	}

	priv->system = system;
	switch (system) {
	case SYS_ISDBT:
		ret = cxd2857er_sleep_to_isdbt(priv);
		break;
	case SYS_ISDBS:
		ret = cxd2857er_set_isdbs_tsid(priv, c->stream_id);
		if (!ret)
			ret = cxd2857er_sleep_to_isdbs(priv);
		break;
	case SYS_ISDBS3:
		ret = cxd2857er_set_isdbs3_stream_id(priv, c->stream_id);
		if (!ret)
			ret = cxd2857er_sleep_to_isdbs3(priv);
		break;
	default:
		ret = -EINVAL;
		break;
	}
	if (ret) {
		/* the demodulator is in an unknown state: redo it next time */
		priv->system = SYS_UNDEFINED;
		return ret;
	}

	priv->state = CXD2857ER_STATE_ACTIVE;

	return 0;
}

static int cxd2857er_do_init(struct cxd2857er_priv *priv)
{
	u8 slvt = priv->slvt, slvx = priv->slvx;
	int ret = 0;

	/* clear all registers */
	cxd2857er_wr(priv, slvx, 0x02, 0x00, &ret);
	if (ret)
		return ret;
	usleep_range(4000, 5000);

	cxd2857er_wr(priv, slvx, 0x00, 0x00, &ret);
	cxd2857er_wr(priv, slvx, 0x10, 0x01, &ret);
	cxd2857er_wr(priv, slvx, 0x18, 0x01, &ret);
	cxd2857er_wr(priv, slvx, 0x28, 0x13, &ret);
	cxd2857er_wr(priv, slvx, 0x17, 0x01, &ret);
	/* crystal oscillator and clock mode */
	cxd2857er_wr(priv, slvx, 0x1d, 0x00, &ret);
	cxd2857er_wr(priv, slvx, 0x14, priv->config.xtal, &ret);
	cxd2857er_wr(priv, slvx, 0x1c, 0x03, &ret);
	if (ret)
		return ret;
	usleep_range(6000, 7000);
	cxd2857er_wr(priv, slvx, 0x50, 0x00, &ret);
	if (ret)
		return ret;
	usleep_range(5000, 6000);
	cxd2857er_wr(priv, slvx, 0x10, 0x00, &ret);
	if (ret)
		return ret;
	usleep_range(5000, 6000);

	priv->state = CXD2857ER_STATE_SLEEP;

	/* I2C bus to the tuner */
	cxd2857er_set_bank_bits(priv, slvx, 0x00, 0x1a, 0x01, 0xff, &ret);
	if (ret)
		return ret;
	usleep_range(2000, 3000);

	cxd2857er_i2c_repeater(priv, true, &ret);
	if (ret)
		return ret;
	ret = cxd2857er_tuner_init(priv);
	cxd2857er_i2c_repeater_off(priv, &ret);
	if (ret)
		return ret;

	/* 8-bit parallel TS and TLV output */
	cxd2857er_set_bank_bits(priv, slvt, 0xa0, 0xb9, 0x01, 0x01, &ret);
	/* OTLV_SERIALEN = 0, OTLV_PAR2SEL = 0, MSB on TSDATA[7] */
	cxd2857er_set_bank_bits(priv, slvt, 0x01, 0xc1, 0x00, 0x80, &ret);
	cxd2857er_set_bank_bits(priv, slvt, 0x01, 0xcf, 0x00, 0x01, &ret);
	cxd2857er_set_bank_bits(priv, slvt, 0x01, 0xc1, 0x00, 0x10, &ret);
	/* OSERIALEN = 0 */
	cxd2857er_set_bank_bits(priv, slvt, 0x00, 0xc4, 0x00, 0x80, &ret);
	cxd2857er_set_bank_bits(priv, slvt, 0x01, 0xc8, 0x00, 0x08, &ret);
	cxd2857er_wr(priv, slvx, 0x00, 0x01, &ret);
	cxd2857er_wr(priv, slvx, 0xf3, 0x02, &ret);
	cxd2857er_set_bank_bits(priv, slvx, 0x00, 0xa5, 0x04, 0x0f, &ret);
	cxd2857er_set_bank_bits(priv, slvx, 0x00, 0x82, 0x00, 0x04, &ret);
	/* leave SLV-X on bank 0x00, where the I2C repeater register is */
	cxd2857er_wr(priv, slvx, 0x00, 0x00, &ret);
	if (ret)
		return ret;

	priv->warm = true;

	return 0;
}

static int cxd2857er_init(struct dvb_frontend *fe)
{
	struct cxd2857er_priv *priv = fe->demodulator_priv;
	struct dtv_frontend_properties *c = &fe->dtv_property_cache;
	int ret = 0;

	mutex_lock(&priv->lock);
	if (!priv->warm)
		ret = cxd2857er_do_init(priv);
	mutex_unlock(&priv->lock);
	if (ret) {
		dev_err(&priv->i2c->dev, "init failed (%d)\n", ret);
		return ret;
	}

	c->strength.len = 1;
	c->strength.stat[0].scale = FE_SCALE_NOT_AVAILABLE;
	c->cnr.len = 1;
	c->cnr.stat[0].scale = FE_SCALE_NOT_AVAILABLE;

	return 0;
}

static int cxd2857er_sleep(struct dvb_frontend *fe)
{
	struct cxd2857er_priv *priv = fe->demodulator_priv;
	int ret;

	mutex_lock(&priv->lock);
	ret = cxd2857er_do_sleep(priv);
	mutex_unlock(&priv->lock);

	return ret;
}

/*
 * The card may lose power during a system suspend, so redo the full
 * initialisation of the demodulator and the tuner on resume, which calls
 * the init operation. A normal close only puts the demodulator to sleep.
 */
static int cxd2857er_suspend(struct dvb_frontend *fe)
{
	struct cxd2857er_priv *priv = fe->demodulator_priv;
	int ret;

	mutex_lock(&priv->lock);
	ret = cxd2857er_do_sleep(priv);
	priv->warm = false;
	priv->state = CXD2857ER_STATE_UNKNOWN;
	mutex_unlock(&priv->lock);

	return ret;
}

static int cxd2857er_check_params(struct cxd2857er_priv *priv,
				  struct dtv_frontend_properties *c)
{
	u32 bandwidth_hz;
	unsigned int i;

	switch (c->delivery_system) {
	case SYS_ISDBT:
		if (c->frequency > 1002 * MHz)
			return -EINVAL;
		bandwidth_hz = c->bandwidth_hz ?: 6000000;
		for (i = 0; i < ARRAY_SIZE(cxd2857er_isdbt_bws); i++) {
			if (cxd2857er_isdbt_bws[i].bandwidth_hz ==
			    bandwidth_hz) {
				priv->bw = &cxd2857er_isdbt_bws[i];
				return 0;
			}
		}
		return -EINVAL;
	case SYS_ISDBS3:
		/* the core checks it too, but not when retuning on resume */
		if (c->stream_id > 0xffff)
			return -EINVAL;
		fallthrough;
	case SYS_ISDBS:
		/* frequencies are in kHz */
		if (c->frequency < 1032000)
			return -EINVAL;
		return 0;
	default:
		return -EINVAL;
	}
}

static int cxd2857er_set_frontend(struct dvb_frontend *fe)
{
	struct cxd2857er_priv *priv = fe->demodulator_priv;
	struct dtv_frontend_properties *c = &fe->dtv_property_cache;
	u32 frequency_khz;
	int ret;

	dev_dbg(&priv->i2c->dev,
		"delivery_system=%u frequency=%u bandwidth_hz=%u symbol_rate=%u stream_id=%u\n",
		c->delivery_system, c->frequency, c->bandwidth_hz,
		c->symbol_rate, c->stream_id);

	frequency_khz = c->delivery_system == SYS_ISDBT ?
			c->frequency / 1000 : c->frequency;

	mutex_lock(&priv->lock);

	WRITE_ONCE(priv->stream_type, FE_STREAM_TYPE_UNKNOWN);
	WRITE_ONCE(c->stream_type, FE_STREAM_TYPE_UNKNOWN);

	ret = cxd2857er_check_params(priv, c);
	if (ret)
		goto out;

	if (!priv->warm) {
		ret = cxd2857er_do_init(priv);
		if (ret)
			goto out;
	}

	ret = cxd2857er_set_system(priv, c);
	if (ret)
		goto out;

	cxd2857er_i2c_repeater(priv, true, &ret);
	if (ret)
		goto out;
	ret = cxd2857er_tuner_tune(priv, frequency_khz);
	cxd2857er_i2c_repeater_off(priv, &ret);

	/* soft reset, then start the output */
	cxd2857er_wr(priv, priv->slvt, 0x00, 0x00, &ret);
	cxd2857er_wr(priv, priv->slvt, 0xfe, 0x01, &ret);
	cxd2857er_set_stream_output(priv, true, &ret);
out:
	mutex_unlock(&priv->lock);
	if (ret) {
		dev_err(&priv->i2c->dev, "set_frontend failed (%d)\n", ret);
		return ret;
	}

	/* kept from the out-of-tree driver; the reason is not documented */
	msleep(20);

	return 0;
}

/*
 * The status bits are the ones the out-of-tree driver reads, where the
 * AGC and TMCC lock bits of the satellite systems were left unused:
 * - ISDB-T, bank 0x60, 0x10: [4] unlock detected, [1] sync, [0] TS lock
 * - ISDB-S, bank 0xa0, 0x10-0x12: 0x10[5] AGC lock, 0x12[5] TMCC lock,
 *   0x12[6] TS lock
 * - ISDB-S3, bank 0xa0, 0x10-0x11: 0x10[5] AGC lock, 0x11[7] TMCC lock,
 *   0x11[6] TS/TLV lock
 */
static int cxd2857er_read_lock(struct cxd2857er_priv *priv,
			       enum fe_status *status)
{
	bool agc = false, tmcc = false, lock = false;
	u8 data[3] = {};
	int ret = 0;

	*status = 0;

	switch (priv->system) {
	case SYS_ISDBT:
		cxd2857er_wr(priv, priv->slvt, 0x00, 0x60, &ret);
		cxd2857er_read(priv, priv->slvt, 0x10, data, 1, &ret);
		if (ret || (data[0] & 0x10) || !(data[0] & 0x02))
			return ret;
		*status = FE_HAS_SIGNAL | FE_HAS_CARRIER;
		lock = data[0] & 0x01;
		break;
	case SYS_ISDBS:
		cxd2857er_wr(priv, priv->slvt, 0x00, 0xa0, &ret);
		cxd2857er_read(priv, priv->slvt, 0x10, data, 3, &ret);
		agc = data[0] & 0x20;
		tmcc = data[2] & 0x20;
		lock = data[2] & 0x40;
		break;
	case SYS_ISDBS3:
		cxd2857er_wr(priv, priv->slvt, 0x00, 0xa0, &ret);
		cxd2857er_read(priv, priv->slvt, 0x10, data, 2, &ret);
		agc = data[0] & 0x20;
		tmcc = data[1] & 0x80;
		lock = data[1] & 0x40;
		break;
	default:
		break;
	}
	if (ret)
		return ret;

	if (agc)
		*status |= FE_HAS_SIGNAL;
	if (tmcc)
		*status |= FE_HAS_CARRIER;
	if (lock)
		*status |= FE_HAS_SIGNAL | FE_HAS_CARRIER | FE_HAS_VITERBI |
			   FE_HAS_SYNC | FE_HAS_LOCK;

	return 0;
}

static int cxd2857er_read_status(struct dvb_frontend *fe,
				 enum fe_status *status)
{
	struct cxd2857er_priv *priv = fe->demodulator_priv;
	struct dtv_frontend_properties *c = &fe->dtv_property_cache;
	enum fe_stream_type stream_type = FE_STREAM_TYPE_UNKNOWN;
	bool locked = false, valid = false;
	s32 level = 0, cnr = 0;
	int ret = 0;

	*status = 0;
	c->strength.len = 1;
	c->strength.stat[0].scale = FE_SCALE_NOT_AVAILABLE;
	c->cnr.len = 1;
	c->cnr.stat[0].scale = FE_SCALE_NOT_AVAILABLE;

	mutex_lock(&priv->lock);

	if (priv->state != CXD2857ER_STATE_ACTIVE ||
	    priv->system != c->delivery_system)
		goto out;

	ret = cxd2857er_read_lock(priv, status);
	if (ret)
		goto out;
	locked = *status & FE_HAS_LOCK;

	/*
	 * Provisional: the driver always sets the demodulator to output TLV
	 * on ISDB-S3, and it does not read the TMCC, for which there is no
	 * register documentation, to know the type of the selected stream.
	 */
	if (priv->system == SYS_ISDBS3 && locked)
		stream_type = FE_STREAM_TYPE_TLV;

	/* signal strength */
	if (priv->system == SYS_ISDBT) {
		cxd2857er_i2c_repeater(priv, true, &ret);
		if (ret)
			goto out;
		ret = cxd2857er_read_rssi_isdbt(priv, c->frequency / 1000,
						&level);
		cxd2857er_i2c_repeater_off(priv, &ret);
		if (ret)
			goto out;
		/* 0.01 dBm to 0.001 dBm, with a 4.5 dB offset */
		level = level * 10 - 4500;
	} else {
		ret = cxd2857er_read_rflevel_sat(priv, &level);
		if (ret)
			goto out;
	}
	c->strength.stat[0].scale = FE_SCALE_DECIBEL;
	c->strength.stat[0].svalue = level;

	/* CNR */
	if (priv->system == SYS_ISDBT) {
		if (locked)
			ret = cxd2857er_read_cnr_isdbt(priv, &cnr, &valid);
	} else {
		ret = cxd2857er_read_cnr_sat(priv, &cnr, &valid);
	}
	if (ret)
		goto out;
	if (valid) {
		c->cnr.stat[0].scale = FE_SCALE_DECIBEL;
		c->cnr.stat[0].svalue = cnr;
	}

out:
	if (ret) {
		c->strength.stat[0].scale = FE_SCALE_NOT_AVAILABLE;
		c->cnr.stat[0].scale = FE_SCALE_NOT_AVAILABLE;
		stream_type = FE_STREAM_TYPE_UNKNOWN;
	}
	WRITE_ONCE(priv->stream_type, stream_type);
	/* the bridge reads the type from the cache to feed the demux */
	WRITE_ONCE(c->stream_type, stream_type);
	mutex_unlock(&priv->lock);

	return ret;
}

static int cxd2857er_get_frontend(struct dvb_frontend *fe,
				  struct dtv_frontend_properties *p)
{
	struct cxd2857er_priv *priv = fe->demodulator_priv;

	/* FE_STREAM_TYPE_UNKNOWN unless the demodulator is locked on ISDB-S3 */
	p->stream_type = READ_ONCE(priv->stream_type);

	if (p->delivery_system != SYS_ISDBS3)
		return 0;

	p->rolloff = ROLLOFF_3;
	/*
	 * Provisional: the TMCC is not read, for lack of register
	 * documentation, so the modulation and the code rate of the
	 * selected stream are not known, even when locked.
	 */
	p->modulation = QAM_AUTO;
	p->fec_inner = FEC_AUTO;

	return 0;
}

static int cxd2857er_tune(struct dvb_frontend *fe, bool re_tune,
			  unsigned int mode_flags, unsigned int *delay,
			  enum fe_status *status)
{
	int ret;

	if (re_tune) {
		ret = cxd2857er_set_frontend(fe);
		if (ret)
			return ret;
	}
	*delay = HZ;

	return cxd2857er_read_status(fe, status);
}

static enum dvbfe_algo cxd2857er_get_frontend_algo(struct dvb_frontend *fe)
{
	return DVBFE_ALGO_HW;
}

static void cxd2857er_release(struct dvb_frontend *fe)
{
	struct cxd2857er_priv *priv = fe->demodulator_priv;

	mutex_destroy(&priv->lock);
	kfree(priv);
}

static const struct dvb_frontend_ops cxd2857er_ops = {
	.delsys = { SYS_ISDBT, SYS_ISDBS, SYS_ISDBS3 },
	.info = {
		.name = "Sony CXD2857ER",
		/*
		 * ISDB-T from 45 MHz, satellite IFs up to 3224 MHz for the
		 * left-hand circular carriers of ISDB-S3. The limits of each
		 * system are checked in set_frontend.
		 */
		.frequency_min_hz = 45 * MHz,
		.frequency_max_hz = 3224 * MHz,
		.frequency_stepsize_hz = 1 * kHz,
		.caps = FE_CAN_INVERSION_AUTO |
			FE_CAN_FEC_AUTO |
			FE_CAN_QAM_AUTO |
			FE_CAN_TRANSMISSION_MODE_AUTO |
			FE_CAN_GUARD_INTERVAL_AUTO |
			FE_CAN_HIERARCHY_AUTO |
			FE_CAN_MULTISTREAM,
	},

	.init = cxd2857er_init,
	.sleep = cxd2857er_sleep,
	.suspend = cxd2857er_suspend,
	.release = cxd2857er_release,
	.set_frontend = cxd2857er_set_frontend,
	.get_frontend = cxd2857er_get_frontend,
	.tune = cxd2857er_tune,
	.get_frontend_algo = cxd2857er_get_frontend_algo,
	.read_status = cxd2857er_read_status,
};

struct dvb_frontend *cxd2857er_attach(const struct cxd2857er_config *config,
				      struct i2c_adapter *i2c)
{
	struct cxd2857er_priv *priv;
	u8 id_hi = 0, id_lo = 0;
	u16 id;
	int ret = 0;

	priv = kzalloc_obj(*priv);
	if (!priv)
		return NULL;

	priv->i2c = i2c;
	priv->config = *config;
	priv->slvt = config->addr_slvt;
	priv->slvx = config->addr_slvt + 2;
	priv->state = CXD2857ER_STATE_UNKNOWN;
	priv->system = SYS_UNDEFINED;
	mutex_init(&priv->lock);

	cxd2857er_wr(priv, priv->slvx, 0x00, 0x00, &ret);
	cxd2857er_read(priv, priv->slvx, 0xfb, &id_hi, 1, &ret);
	cxd2857er_read(priv, priv->slvx, 0xfd, &id_lo, 1, &ret);
	if (ret)
		goto err;

	id = ((id_hi & 0x03) << 8) | id_lo;
	if (id != CXD2857ER_CHIP_ID) {
		dev_err(&i2c->dev, "unknown chip id 0x%03x\n", id);
		goto err;
	}

	memcpy(&priv->fe.ops, &cxd2857er_ops, sizeof(priv->fe.ops));
	priv->fe.demodulator_priv = priv;

	dev_info(&i2c->dev, "Sony CXD2857ER found at 0x%02x\n",
		 config->addr_slvt);

	return &priv->fe;

err:
	mutex_destroy(&priv->lock);
	kfree(priv);
	return NULL;
}
EXPORT_SYMBOL_GPL(cxd2857er_attach);

MODULE_DESCRIPTION("Sony CXD2857ER ISDB-T/S/S3 demodulator and CXD2868 tuner driver");
MODULE_AUTHOR("Davin zhang <Davin@tbsdtv.com>, otya <otya281@gmail.com>");
MODULE_LICENSE("GPL");
