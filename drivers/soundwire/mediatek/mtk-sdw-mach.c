// SPDX-License-Identifier: GPL-2.0
/*
 * MediaTek SoundWire audio machine selection (codec-combination tables).
 *
 * Copyright (c) 2026 MediaTek Inc.
 * Author: Trevor Wu <trevor.wu@mediatek.com>
 */
#include <linux/acpi.h>
#include <linux/cleanup.h>
#include <linux/slab.h>
#include <linux/soundwire/sdw.h>
#include <sound/soc-acpi.h>
#include "mtk-sdw-mach.h"

static const struct snd_soc_acpi_endpoint rt1320_endpoints[] = {
	{
		.num = 0,
		.aggregated = 1,
		.group_position = 0,
		.group_id = 1,
	},
	{
		.num = 0,
		.aggregated = 1,
		.group_position = 1,
		.group_id = 1,
	},
};

static const struct snd_soc_acpi_endpoint rt712_endpoints[] = {
	{
		.num = 0,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
	{
		.num = 2,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
};

/*
 * Config 0: SDW0 = RT1320 (amp), SDW1 = RT712 (jack codec).
 */
static const struct snd_soc_acpi_adr_device rt1320_l0_adr[] = {
	{
		.adr = 0x000030025D132001ull,
		.num_endpoints = 1,
		.endpoints = &rt1320_endpoints[0],
		.name_prefix = "rt1320-1",
	},
	{
		.adr = 0x000032025D132001ull,
		.num_endpoints = 1,
		.endpoints = &rt1320_endpoints[1],
		.name_prefix = "rt1320-2",
	},
};

static const struct snd_soc_acpi_adr_device rt712_l1_adr[] = {
	{
		.adr = 0x000130025D071201ull,
		.num_endpoints = ARRAY_SIZE(rt712_endpoints),
		.endpoints = rt712_endpoints,
		.name_prefix = "rt712",
	},
};

/*
 * Variant of the RT1320 pair with the second amp at unique ID 0x31
 * (the reference layout has it at 0x32).
 */
static const struct snd_soc_acpi_adr_device rt1320x2_l0_adr[] = {
	{
		.adr = 0x000030025D132001ull,
		.num_endpoints = 1,
		.endpoints = &rt1320_endpoints[0],
		.name_prefix = "rt1320-1",
	},
	{
		.adr = 0x000031025D132001ull,
		.num_endpoints = 1,
		.endpoints = &rt1320_endpoints[1],
		.name_prefix = "rt1320-2",
	},
};

static const struct snd_soc_acpi_link_adr mtk_sdw_rt1320x2_l0_rt712_l1[] = {
	{
		.mask = BIT(0),
		.num_adr = ARRAY_SIZE(rt1320x2_l0_adr),
		.adr_d = rt1320x2_l0_adr,
	},
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(rt712_l1_adr),
		.adr_d = rt712_l1_adr,
	},
	{}
};

static const struct snd_soc_acpi_link_adr mtk_sdw_rt1320_l0_rt712_l1[] = {
	{
		.mask = BIT(0),
		.num_adr = ARRAY_SIZE(rt1320_l0_adr),
		.adr_d = rt1320_l0_adr,
	},
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(rt712_l1_adr),
		.adr_d = rt712_l1_adr,
	},
	{}
};

/*
 * Config 1: SDW0 = 4x CS35L56 (amps, aggregated), SDW1 = CS42L43 (jack codec).
 * Topology: uids 0x30-0x33 on link0, 0x30 on link1.
 */
static const struct snd_soc_acpi_endpoint cs35l56_endpoints[] = {
	{
		.num = 0,
		.aggregated = 1,
		.group_position = 0,
		.group_id = 1,
	},
	{
		.num = 0,
		.aggregated = 1,
		.group_position = 1,
		.group_id = 1,
	},
	{
		.num = 0,
		.aggregated = 1,
		.group_position = 2,
		.group_id = 1,
	},
	{
		.num = 0,
		.aggregated = 1,
		.group_position = 3,
		.group_id = 1,
	},
};

static const struct snd_soc_acpi_endpoint cs42l43_endpoints[] = {
	{ /* Jack Playback Endpoint */
		.num = 0,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
	{ /* DMIC Capture Endpoint */
		.num = 1,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
	{ /* Jack Capture Endpoint */
		.num = 2,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
};

static const struct snd_soc_acpi_adr_device cs35l56x4_l0_adr[] = {
	{
		.adr = 0x00003001FA355601ull,
		.num_endpoints = 1,
		.endpoints = &cs35l56_endpoints[0],
		.name_prefix = "AMP1",
	},
	{
		.adr = 0x00003101FA355601ull,
		.num_endpoints = 1,
		.endpoints = &cs35l56_endpoints[1],
		.name_prefix = "AMP2",
	},
	{
		.adr = 0x00003201FA355601ull,
		.num_endpoints = 1,
		.endpoints = &cs35l56_endpoints[2],
		.name_prefix = "AMP3",
	},
	{
		.adr = 0x00003301FA355601ull,
		.num_endpoints = 1,
		.endpoints = &cs35l56_endpoints[3],
		.name_prefix = "AMP4",
	},
};

static const struct snd_soc_acpi_adr_device cs42l43_l1_adr[] = {
	{
		.adr = 0x00013001FA424301ull,
		/*
		 * The cs42l43 Speaker Playback endpoint (num 3, the sidecar-amp
		 * path) is intentionally not in cs42l43_endpoints: on these
		 * boards the speaker amps are separate SoundWire peripherals.
		 */
		.num_endpoints = ARRAY_SIZE(cs42l43_endpoints),
		.endpoints = cs42l43_endpoints,
		.name_prefix = "cs42l43",
	},
};

static const struct snd_soc_acpi_link_adr mtk_sdw_cs35l56_l0_cs42l43_l1[] = {
	{
		.mask = BIT(0),
		.num_adr = ARRAY_SIZE(cs35l56x4_l0_adr),
		.adr_d = cs35l56x4_l0_adr,
	},
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(cs42l43_l1_adr),
		.adr_d = cs42l43_l1_adr,
	},
	{}
};

/*
 * Config 2: SDW0 = 2x RT1321 (amps, aggregated), SDW1 = RT713 (jack codec).
 * Topology: uids 0x30/0x31 on link0, 0x30 on link1.
 */
static const struct snd_soc_acpi_adr_device rt1321_l0_adr[] = {
	{
		.adr = 0x000030025D132101ull,
		.num_endpoints = 1,
		.endpoints = &rt1320_endpoints[0],
		.name_prefix = "rt1320-1",
	},
	{
		.adr = 0x000031025D132101ull,
		.num_endpoints = 1,
		.endpoints = &rt1320_endpoints[1],
		.name_prefix = "rt1320-2",
	},
};

static const struct snd_soc_acpi_endpoint rt713_endpoints[] = {
	{
		.num = 0,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
	{
		.num = 1,
		.aggregated = 0,
		.group_position = 0,
		.group_id = 0,
	},
};

static const struct snd_soc_acpi_adr_device rt713_l1_adr[] = {
	{
		.adr = 0x000130025D071301ull,
		.num_endpoints = ARRAY_SIZE(rt713_endpoints),
		.endpoints = rt713_endpoints,
		.name_prefix = "rt713",
	},
};

static const struct snd_soc_acpi_link_adr mtk_sdw_rt1321_l0_rt713_l1[] = {
	{
		.mask = BIT(0),
		.num_adr = ARRAY_SIZE(rt1321_l0_adr),
		.adr_d = rt1321_l0_adr,
	},
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(rt713_l1_adr),
		.adr_d = rt713_l1_adr,
	},
	{}
};

/*
 * Config 3: SDW1 = CS42L43 (jack codec) + 2x CS35L56 (amps, aggregated),
 * link0 unused. Topology: all three devices
 * on link1, CS42L43 at uid 0x30, amps at uids 0x30/0x31 (peripherals of
 * different part numbers may share unique IDs on one link).
 */
static const struct snd_soc_acpi_adr_device cs35l56x2_cs42l43_l1_adr[] = {
	{
		.adr = 0x00013001FA424301ull,
		/*
		 * Speaker Playback endpoint (num 3) excluded as in the single
		 * link cs42l43 entry above: the amps are SoundWire peripherals,
		 * not the cs42l43 sidecar path.
		 */
		.num_endpoints = ARRAY_SIZE(cs42l43_endpoints),
		.endpoints = cs42l43_endpoints,
		.name_prefix = "cs42l43",
	},
	{
		.adr = 0x00013001FA355601ull,
		.num_endpoints = 1,
		.endpoints = &cs35l56_endpoints[0],
		.name_prefix = "AMP1",
	},
	{
		.adr = 0x00013101FA355601ull,
		.num_endpoints = 1,
		.endpoints = &cs35l56_endpoints[1],
		.name_prefix = "AMP2",
	},
};

static const struct snd_soc_acpi_link_adr mtk_sdw_cs42l43_cs35l56x2_l1[] = {
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(cs35l56x2_cs42l43_l1_adr),
		.adr_d = cs35l56x2_cs42l43_l1_adr,
	},
	{}
};

/*
 * Config 4: SDW1 = CS42L43 (jack codec) + 4x CS35L56 (amps, aggregated),
 * link0 unused. All five devices on link1: CS42L43 at uid 0x30, amps at
 * uids 0x30/0x31/0x34/0x35 (peripherals of different part numbers may
 * share unique IDs on one link).
 */
static const struct snd_soc_acpi_adr_device cs35l56x4_cs42l43_l1_adr[] = {
	{
		.adr = 0x00013001FA424301ull,
		/* Speaker Playback endpoint (num 3) excluded as on the other
		 * Cirrus entries: the amps are SoundWire peripherals, not the
		 * cs42l43 sidecar path.
		 */
		.num_endpoints = ARRAY_SIZE(cs42l43_endpoints),
		.endpoints = cs42l43_endpoints,
		.name_prefix = "cs42l43",
	},
	{
		.adr = 0x00013001FA355601ull,
		.num_endpoints = 1,
		.endpoints = &cs35l56_endpoints[0],
		.name_prefix = "AMP1",
	},
	{
		.adr = 0x00013101FA355601ull,
		.num_endpoints = 1,
		.endpoints = &cs35l56_endpoints[1],
		.name_prefix = "AMP2",
	},
	{
		.adr = 0x00013401FA355601ull,
		.num_endpoints = 1,
		.endpoints = &cs35l56_endpoints[2],
		.name_prefix = "AMP3",
	},
	{
		.adr = 0x00013501FA355601ull,
		.num_endpoints = 1,
		.endpoints = &cs35l56_endpoints[3],
		.name_prefix = "AMP4",
	},
};

static const struct snd_soc_acpi_link_adr mtk_sdw_cs42l43_cs35l56x4_l1[] = {
	{
		.mask = BIT(1),
		.num_adr = ARRAY_SIZE(cs35l56x4_cs42l43_l1_adr),
		.adr_d = cs35l56x4_cs42l43_l1_adr,
	},
	{}
};

static struct snd_soc_acpi_mach mtk_sdw_machines[] = {
	{
		.link_mask = BIT(0) | BIT(1),
		.links     = mtk_sdw_rt1320_l0_rt712_l1,
		.drv_name  = "mtk_sdw_mc",
	},
	{
		.link_mask = BIT(0) | BIT(1),
		.links     = mtk_sdw_rt1321_l0_rt713_l1,
		.drv_name  = "mtk_sdw_mc",
	},
	{
		.link_mask = BIT(0) | BIT(1),
		.links     = mtk_sdw_rt1320x2_l0_rt712_l1,
		.drv_name  = "mtk_sdw_mc",
	},
	{
		.link_mask = BIT(0) | BIT(1),
		.links     = mtk_sdw_cs35l56_l0_cs42l43_l1,
		.drv_name  = "mtk_sdw_mc",
	},
	/*
	 * The four-amp single-link entry must precede the two-amp one:
	 * matching is first-fit and tolerates extra enumerated peripherals,
	 * so on a four-amp board the two-amp entry would otherwise win and
	 * register a card with only half the speakers.
	 */
	{
		.link_mask = BIT(1),
		.links     = mtk_sdw_cs42l43_cs35l56x4_l1,
		.drv_name  = "mtk_sdw_mc",
	},
	{
		.link_mask = BIT(1),
		.links     = mtk_sdw_cs42l43_cs35l56x2_l1,
		.drv_name  = "mtk_sdw_mc",
	},
	{}
};

static void mtk_sdw_log_peripheral(struct device *dev,
				   struct sdw_slave *slave)
{
	dev_info(dev,
		 "[%d] class=0x%02x mfg=0x%04x part=0x%04x uniq=0x%x ver=0x%x\n",
		 slave->bus->link_id, slave->id.class_id, slave->id.mfg_id,
		 slave->id.part_id, slave->id.unique_id, slave->id.sdw_version);
}

static struct sdw_peripherals *mtk_sdw_get_peripherals(struct mtk_sdw *mst)
{
	struct sdw_peripherals *peripherals;
	struct sdw_slave *slave;
	struct sdw_bus *bus;
	int max_peripherals_num;
	int i, idx = 0;

	max_peripherals_num = mst->num_links * SDW_MAX_DEVICES;

	peripherals = kmalloc_flex(*peripherals, array, max_peripherals_num,
				   GFP_KERNEL);
	if (!peripherals)
		return NULL;

	for (i = 0; i < mst->num_links; i++) {
		if (!mtk_sdw_link_enabled(mst, i))
			continue;

		bus = &mst->links[i].core.bus;
		mutex_lock(&bus->bus_lock);
		list_for_each_entry(slave, &bus->slaves, node) {
			if (idx >= max_peripherals_num) {
				dev_warn(mst->dev, "slave count exceeds capacity, truncating");
				break;
			}
			peripherals->array[idx++] = slave;
			mtk_sdw_log_peripheral(mst->dev, slave);
		}
		mutex_unlock(&bus->bus_lock);
	}
	peripherals->num_peripherals = idx;

	return peripherals;
}

/*
 * The platform firmware publishes the OEM subsystem ID as ACPI _SUB, either
 * on the SoundWire manager node or on the AFE node, as eight hexadecimal
 * digits in SUBSYS order: the device first and the vendor last. Pass it to
 * the machine driver the way the PCI based platforms do, so that the codec
 * drivers can build their firmware names from it.
 */
static void mtk_sdw_set_subsystem_id(struct mtk_sdw *mst,
				     struct snd_soc_acpi_mach *mach)
{
	struct device *devs[] = { mst->dev, mst->afe_dev };
	int i;

	for (i = 0; i < ARRAY_SIZE(devs); i++) {
		const char *sub __free(kfree) = NULL;
		u32 val;

		if (!ACPI_HANDLE(devs[i]))
			continue;

		sub = acpi_get_subsystem_id(ACPI_HANDLE(devs[i]));
		if (IS_ERR(sub)) {
			sub = NULL;
			continue;
		}

		if (strlen(sub) != 8 || kstrtou32(sub, 16, &val)) {
			dev_warn(mst->dev, "unexpected ACPI _SUB '%s'\n", sub);
			continue;
		}

		mach->mach_params.subsystem_vendor = val & 0xffff;
		mach->mach_params.subsystem_device = val >> 16;
		mach->mach_params.subsystem_id_set = true;
		dev_dbg(mst->dev, "SSID %04x%04x from ACPI _SUB of %s\n",
			mach->mach_params.subsystem_vendor,
			mach->mach_params.subsystem_device,
			dev_name(devs[i]));
		return;
	}
}

struct snd_soc_acpi_mach *mtk_sdw_machine_select(struct mtk_sdw *mst)
{
	struct sdw_peripherals *peripherals;
	struct snd_soc_acpi_mach *mach;
	const struct snd_soc_acpi_link_adr *link;

	peripherals = mtk_sdw_get_peripherals(mst);
	if (!peripherals)
		return NULL;

	if (!peripherals->num_peripherals) {
		dev_dbg(mst->dev, "no SoundWire peripherals enumerated\n");
		kfree(peripherals);
		return NULL;
	}

	for (mach = mtk_sdw_machines; mach->link_mask; mach++) {
		for (link = mach->links; link && link->num_adr; link++) {
			if (!snd_soc_acpi_sdw_link_slaves_found(mst->dev, link,
								peripherals))
				break;
		}
		if (link && !link->num_adr) {
			mach->mach_params.links     = mach->links;
			mach->mach_params.link_mask = mach->link_mask;
			mach->mach_params.platform  = dev_name(mst->afe_dev);
			mtk_sdw_set_subsystem_id(mst, mach);
			kfree(peripherals);
			return mach;
		}
	}
	dev_dbg(mst->dev, "no SoundWire machine matched\n");
	kfree(peripherals);
	return NULL;
}
