// SPDX-License-Identifier: GPL-2.0-only
/*
 * NXP TFA9873 class-D speaker amplifier (no on-chip DSP).
 *
 * The board settings come from the NXP "container" file (tfa98xx.cnt) that
 * also drives the vendor driver: the device list matching our I2C address
 * holds bitfield writes (TDM slot setup, boost and protection settings) and
 * each profile holds bitfield writes applied when entering it (up to the
 * "default" marker).  Speaker protection runs on a DSP outside the amplifier
 * and is not supported here.
 */

#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/unaligned.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#define TFA9873_SYS_CTRL0	0x00
#define  TFA9873_PWDN		BIT(0)
#define  TFA9873_I2CR		BIT(1)
#define  TFA9873_AMPE		BIT(3)
#define TFA9873_SYS_CTRL1	0x01
#define  TFA9873_MANSCONF	BIT(2)
#define TFA9873_REVISIONNUMBER	0x03
#define TFA9873_STATUS0		0x10
#define TFA9873_STATUS1		0x11
#define TFA9873_STATUS3		0x13
#define TFA9873_STATE		0x14

#define TFA9873_REV		0x73
#define TFA9874_REV		0x74

struct tfa_reg_val {
	u8 reg;
	u16 val;
};

/* "optimal settings" of the NXP reference driver, per full revision */
static const struct tfa_reg_val tfa9874_a0[] = {
	{ 0x02, 0x22a8 }, { 0x51, 0x0020 }, { 0x52, 0x57dc }, { 0x58, 0x16a4 },
	{ 0x61, 0x0110 }, { 0x66, 0x0701 }, { 0x6f, 0x00a3 }, { 0x70, 0x07f8 },
	{ 0x73, 0x0007 }, { 0x74, 0x5068 }, { 0x75, 0x0d28 }, { 0x83, 0x0594 },
	{ 0x84, 0x0001 }, { 0x85, 0x0001 }, { 0x88, 0x0000 }, { 0xc4, 0x2001 },
};

static const struct tfa_reg_val tfa9874_b0[] = {
	{ 0x02, 0x22a8 }, { 0x51, 0x0020 }, { 0x52, 0x57dc }, { 0x58, 0x16a4 },
	{ 0x61, 0x0110 }, { 0x66, 0x0701 }, { 0x6f, 0x00a3 }, { 0x70, 0x07f8 },
	{ 0x73, 0x0047 }, { 0x74, 0x5068 }, { 0x75, 0x0d28 }, { 0x83, 0x0595 },
	{ 0x84, 0x0001 }, { 0x85, 0x0001 }, { 0x88, 0x0000 }, { 0xc4, 0x2001 },
};

static const struct tfa_reg_val tfa9874_c0[] = {
	{ 0x02, 0x22c8 }, { 0x52, 0x57dc }, { 0x53, 0x003e }, { 0x56, 0x0400 },
	{ 0x61, 0x0110 }, { 0x6f, 0x00a5 }, { 0x70, 0x07f8 }, { 0x73, 0x0047 },
	{ 0x74, 0x5098 }, { 0x75, 0x8d28 }, { 0x80, 0x0000 }, { 0x83, 0x0799 },
	{ 0x84, 0x0081 },
};

/* container descriptor types */
#define DSC_PROFILE		1
#define DSC_DEFAULT		17
#define DSC_BITFIELD		16

struct tfa_bf {
	u16 value;
	u16 field;	/* reg << 8 | pos << 4 | (len - 1) */
};

struct tfa9873 {
	struct device *dev;
	struct regmap *regmap;
	struct gpio_desc *reset;
	unsigned int rev;
	const struct tfa_reg_val *opt;
	unsigned int num_opt;
	struct tfa_bf *init;
	unsigned int num_init;
	struct tfa_bf *prof;
	unsigned int num_prof;
};

static int tfa9873_write_bf(struct tfa9873 *tfa, const struct tfa_bf *bf)
{
	unsigned int reg = bf->field >> 8;
	unsigned int pos = (bf->field >> 4) & 0xf;
	unsigned int len = (bf->field & 0xf) + 1;
	unsigned int mask = GENMASK(pos + len - 1, pos);

	return regmap_update_bits(tfa->regmap, reg, mask, bf->value << pos);
}

static void tfa9873_write_list(struct tfa9873 *tfa, const struct tfa_bf *l,
			       unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n; i++)
		tfa9873_write_bf(tfa, &l[i]);
}

/* Unlock the hidden registers and apply the revision specific settings. */
static void tfa9873_apply_optimal(struct tfa9873 *tfa)
{
	unsigned int val, i;

	if (!tfa->num_opt)
		return;

	regmap_write(tfa->regmap, 0x0f, 0x5a6b);
	regmap_read(tfa->regmap, 0xfb, &val);
	regmap_write(tfa->regmap, 0xa0, val ^ 0x005a);
	/* key2 */
	regmap_write(tfa->regmap, 0x0f, 0x5a6b);
	regmap_write(tfa->regmap, 0xa1, 0x5a);
	regmap_write(tfa->regmap, 0x0f, 0);

	for (i = 0; i < tfa->num_opt; i++)
		regmap_write(tfa->regmap, tfa->opt[i].reg, tfa->opt[i].val);
}

static int tfa9873_power_on(struct tfa9873 *tfa)
{
	unsigned int st[4];
	int ret;

	tfa9873_apply_optimal(tfa);

	/*
	 * (Re)apply the board settings. No I2CR soft reset here: the chip
	 * drops I2C writes for a while after it, losing part of the setup.
	 */
	tfa9873_write_list(tfa, tfa->init, tfa->num_init);
	tfa9873_write_list(tfa, tfa->prof, tfa->num_prof);

	regmap_set_bits(tfa->regmap, TFA9873_SYS_CTRL1, TFA9873_MANSCONF);
	regmap_set_bits(tfa->regmap, TFA9873_SYS_CTRL0, TFA9873_AMPE);
	/* leaves power-down once the I2S clocks run */
	ret = regmap_clear_bits(tfa->regmap, TFA9873_SYS_CTRL0, TFA9873_PWDN);

	regmap_read(tfa->regmap, TFA9873_STATUS0, &st[0]);
	regmap_read(tfa->regmap, TFA9873_STATUS1, &st[1]);
	regmap_read(tfa->regmap, TFA9873_STATUS3, &st[2]);
	regmap_read(tfa->regmap, TFA9873_STATE, &st[3]);
	dev_dbg(tfa->dev, "on: status %04x %04x %04x state %04x\n",
		st[0], st[1], st[2], st[3]);
	return ret;
}

static int tfa9873_spk_event(struct snd_soc_dapm_widget *w,
			     struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *c = snd_soc_dapm_to_component(w->dapm);
	struct tfa9873 *tfa = snd_soc_component_get_drvdata(c);

	dev_dbg(tfa->dev, "amp event %#x\n", event);
	if (SND_SOC_DAPM_EVENT_ON(event))
		return tfa9873_power_on(tfa);

	regmap_clear_bits(tfa->regmap, TFA9873_SYS_CTRL0, TFA9873_AMPE);
	return regmap_set_bits(tfa->regmap, TFA9873_SYS_CTRL0, TFA9873_PWDN);
}

static const struct snd_soc_dapm_widget tfa9873_dapm_widgets[] = {
	SND_SOC_DAPM_SPK("Speaker", NULL),
	SND_SOC_DAPM_OUT_DRV_E("Amp", SND_SOC_NOPM, 0, 0, NULL, 0,
			       tfa9873_spk_event,
			       SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_AIF_IN("AIFINL", "Playback", 0, SND_SOC_NOPM, 0, 0),
};

static const struct snd_soc_dapm_route tfa9873_dapm_routes[] = {
	{ "Amp", NULL, "AIFINL" },
	{ "Speaker", NULL, "Amp" },
};

static int tfa9873_mute(struct snd_soc_dai *dai, int mute, int stream)
{
	struct tfa9873 *tfa = snd_soc_component_get_drvdata(dai->component);
	unsigned int st[4];

	if (mute)
		return 0;

	/* the clocks run now: report where the state machine got */
	msleep(20);
	regmap_read(tfa->regmap, TFA9873_STATUS0, &st[0]);
	regmap_read(tfa->regmap, TFA9873_STATUS1, &st[1]);
	regmap_read(tfa->regmap, TFA9873_STATUS3, &st[2]);
	regmap_read(tfa->regmap, TFA9873_STATE, &st[3]);
	dev_dbg(tfa->dev, "running: status %04x %04x %04x state %04x\n",
		st[0], st[1], st[2], st[3]);
	return 0;
}

static int tfa9873_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	if ((fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) != SND_SOC_DAIFMT_CBC_CFC)
		return -EINVAL;
	return 0;
}

static const struct snd_soc_dai_ops tfa9873_dai_ops = {
	.set_fmt = tfa9873_set_fmt,
	.mute_stream = tfa9873_mute,
	.no_capture_mute = 1,
};

static struct snd_soc_dai_driver tfa9873_dai = {
	.name = "tfa9873-hifi",
	.playback = {
		.stream_name = "Playback",
		.channels_min = 1,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S24_LE |
			   SNDRV_PCM_FMTBIT_S32_LE,
	},
	.ops = &tfa9873_dai_ops,
};

static const struct snd_soc_component_driver tfa9873_component = {
	.dapm_widgets = tfa9873_dapm_widgets,
	.num_dapm_widgets = ARRAY_SIZE(tfa9873_dapm_widgets),
	.dapm_routes = tfa9873_dapm_routes,
	.num_dapm_routes = ARRAY_SIZE(tfa9873_dapm_routes),
	.use_pmdown_time = 1,
	.endianness = 1,
};

static const struct regmap_config tfa9873_regmap = {
	.reg_bits = 8,
	.val_bits = 16,
	.max_register = 0xff,
	.val_format_endian = REGMAP_ENDIAN_BIG,
	.cache_type = REGCACHE_NONE,
};

/* ---- container parsing ---- */

static const void *cnt_ptr(const struct firmware *fw, u32 desc, u32 len)
{
	u32 ofs = desc & 0xffffff;

	if (ofs + len > fw->size)
		return NULL;
	return fw->data + ofs;
}

static const char *cnt_str(const struct firmware *fw, u32 desc)
{
	const char *s = cnt_ptr(fw, desc, 1);

	if (!s || !strnlen(s, fw->size - (desc & 0xffffff)))
		return "";
	return s;
}

/* Collect bitfield items of a list, stopping at a "default" marker. */
static int cnt_collect(struct tfa9873 *tfa, const struct firmware *fw,
		       const __le32 *items, unsigned int n,
		       struct tfa_bf **out, unsigned int *num)
{
	struct tfa_bf *l;
	unsigned int i, k = 0;

	l = devm_kcalloc(tfa->dev, n, sizeof(*l), GFP_KERNEL);
	if (!l)
		return -ENOMEM;

	for (i = 0; i < n; i++) {
		u32 d = le32_to_cpu(items[i]);
		const __le16 *bf;

		if (d >> 24 == DSC_DEFAULT)
			break;
		if (d >> 24 != DSC_BITFIELD)
			continue;
		bf = cnt_ptr(fw, d, 4);
		if (!bf)
			return -EINVAL;
		l[k].value = le16_to_cpu(bf[0]);
		l[k].field = le16_to_cpu(bf[1]);
		k++;
	}
	*out = l;
	*num = k;
	return 0;
}

static int tfa9873_parse_container(struct tfa9873 *tfa,
				   const struct firmware *fw, u8 addr,
				   const char *profile)
{
	const u8 *d = fw->data;
	unsigned int ndev, i, j;

	/* header: id[2] ver[2] sub[2] size rev... ndev @40, index @46 */
	if (fw->size < 46 || memcmp(d, "PM", 2))
		return -EINVAL;
	ndev = get_unaligned_le16(d + 40);

	for (i = 0; i < ndev; i++) {
		u32 desc = get_unaligned_le32(d + 46 + 4 * i);
		const u8 *dev = cnt_ptr(fw, desc, 12);
		const __le32 *items;
		unsigned int n;
		int ret;

		if (!dev || dev[2] != addr)
			continue;
		n = dev[0];
		items = cnt_ptr(fw, desc + 12, 4 * n);
		if (!items)
			return -EINVAL;

		ret = cnt_collect(tfa, fw, items, n, &tfa->init,
				  &tfa->num_init);
		if (ret)
			return ret;

		for (j = 0; j < n; j++) {
			u32 p = le32_to_cpu(items[j]);
			const u8 *pl = cnt_ptr(fw, p, 8);
			unsigned int pn;

			if (p >> 24 != DSC_PROFILE || !pl)
				continue;
			if (strcmp(cnt_str(fw, get_unaligned_le32(pl + 4)),
				   profile))
				continue;
			pn = pl[0] - 1;
			if (!cnt_ptr(fw, p + 8, 4 * pn))
				return -EINVAL;
			return cnt_collect(tfa, fw, (const __le32 *)(pl + 8),
					   pn, &tfa->prof, &tfa->num_prof);
		}
		dev_warn(tfa->dev, "no profile '%s'\n", profile);
		return 0;
	}
	return -ENODEV;
}

static int tfa9873_i2c_probe(struct i2c_client *i2c)
{
	struct device *dev = &i2c->dev;
	const char *fw_name = "tfa98xx.cnt", *profile = "speaker";
	const struct firmware *fw;
	struct tfa9873 *tfa;
	unsigned int rev;
	int ret;

	tfa = devm_kzalloc(dev, sizeof(*tfa), GFP_KERNEL);
	if (!tfa)
		return -ENOMEM;
	tfa->dev = dev;
	i2c_set_clientdata(i2c, tfa);

	ret = devm_regulator_get_enable_optional(dev, "vddd");
	if (ret && ret != -ENODEV)
		return ret;

	tfa->reset = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(tfa->reset))
		return PTR_ERR(tfa->reset);
	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(tfa->reset, 0);
	usleep_range(5000, 6000);

	tfa->regmap = devm_regmap_init_i2c(i2c, &tfa9873_regmap);
	if (IS_ERR(tfa->regmap))
		return PTR_ERR(tfa->regmap);

	ret = regmap_read(tfa->regmap, TFA9873_REVISIONNUMBER, &rev);
	if (ret)
		return dev_err_probe(dev, ret, "no response\n");
	if ((rev & 0xff) != (uintptr_t)of_device_get_match_data(dev))
		return dev_err_probe(dev, -ENODEV, "unknown revision %#x\n", rev);
	tfa->rev = rev;

	switch (rev) {
	case 0x0a74:
		tfa->opt = tfa9874_a0;
		tfa->num_opt = ARRAY_SIZE(tfa9874_a0);
		break;
	case 0x0b74:
		tfa->opt = tfa9874_b0;
		tfa->num_opt = ARRAY_SIZE(tfa9874_b0);
		break;
	case 0x0c74:
		tfa->opt = tfa9874_c0;
		tfa->num_opt = ARRAY_SIZE(tfa9874_c0);
		break;
	}

	of_property_read_string(dev->of_node, "firmware-name", &fw_name);
	ret = request_firmware(&fw, fw_name, dev);
	if (ret)
		return dev_err_probe(dev, ret, "container %s\n", fw_name);
	ret = tfa9873_parse_container(tfa, fw, i2c->addr, profile);
	release_firmware(fw);
	if (ret)
		return dev_err_probe(dev, ret, "no settings for %#x in %s\n",
				     i2c->addr, fw_name);

	dev_dbg(dev, "TFA98%02x rev %#x, %u init + %u '%s' settings\n",
		rev & 0xff, rev,
		tfa->num_init, tfa->num_prof, profile);

	regmap_write(tfa->regmap, TFA9873_SYS_CTRL0, TFA9873_PWDN);

	return devm_snd_soc_register_component(dev, &tfa9873_component,
					       &tfa9873_dai, 1);
}

static const struct of_device_id tfa9873_of_match[] = {
	{ .compatible = "nxp,tfa9873", .data = (void *)TFA9873_REV },
	{ .compatible = "nxp,tfa9874", .data = (void *)TFA9874_REV },
	{ }
};
MODULE_DEVICE_TABLE(of, tfa9873_of_match);

static struct i2c_driver tfa9873_i2c_driver = {
	.driver = {
		.name = "tfa9873",
		.of_match_table = tfa9873_of_match,
	},
	.probe = tfa9873_i2c_probe,
};
module_i2c_driver(tfa9873_i2c_driver);

MODULE_DESCRIPTION("NXP TFA9873 speaker amplifier driver");
MODULE_LICENSE("GPL");
