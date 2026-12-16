/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Support for gpio amplifier
 *   Copyright 2026 CS GROUP France
 *   Author: Herve Codina <herve.codina@bootlin.com>
 */

#ifndef __SND_SOC_CODECS_GAIN_RANGES_H
#define __SND_SOC_CODECS_GAIN_RANGES_H

#include <linux/bug.h>
#include <linux/errno.h>
#include <linux/math.h>
#include <linux/minmax.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/types.h>
#include <sound/tlv.h>

struct snd_soc_gain_point {
	int io_val;
	int gain_db;
};

struct snd_soc_gain_range {
	unsigned int nb_points;
	struct snd_soc_gain_point min;
	struct snd_soc_gain_point max;
};

struct snd_soc_gain_ranges {
	unsigned int nb_ranges;
	struct snd_soc_gain_range *tab_ranges;
};

static inline void snd_soc_gain_range_order(struct snd_soc_gain_range *range)
{
	if (range->min.gain_db > range->max.gain_db)
		swap(range->min, range->max);
}

static inline int snd_soc_gain_range_cmp(const void *a, const void *b)
{
	const struct snd_soc_gain_range *ra = a, *rb = b;

	/* Ranges a and b don't overlap. This has been already checked */
	return ra->min.gain_db - rb->max.gain_db;
}

static inline int snd_soc_gain_check_new_range(const struct snd_soc_gain_range *new_range,
					       const struct snd_soc_gain_range *tab_ranges,
					       unsigned int nb_ranges)
{
	unsigned int i;

	for (i = 0; i < nb_ranges; i++) {
		/* Check for range overlaps */
		if (new_range->min.gain_db >= tab_ranges[i].min.gain_db &&
		    new_range->min.gain_db <= tab_ranges[i].max.gain_db)
			return -EINVAL;

		if (new_range->max.gain_db >= tab_ranges[i].min.gain_db &&
		    new_range->max.gain_db <= tab_ranges[i].max.gain_db)
			return -EINVAL;

		if (new_range->min.gain_db <= tab_ranges[i].min.gain_db &&
		    new_range->max.gain_db >= tab_ranges[i].max.gain_db)
			return -EINVAL;
	}
	return 0;
}

static inline int snd_soc_gain_ranges_parse(struct device *dev,
					    struct snd_soc_gain_ranges *ranges,
					    const char *ranges_property,
					    int min_io_val, int max_io_val,
					    unsigned int *kctrl_max,
					    unsigned int *kctrl_val)
{
	struct device_node *np = dev->of_node;
	struct snd_soc_gain_point first_point;
	struct snd_soc_gain_range *range;
	unsigned int i;
	int ret;
	s32 s;

	ret = of_property_count_u32_elems(np, ranges_property);
	if (ret < 0)
		return ret;

	/* The ranges array cannot be empty */
	if (ret == 0)
		return -EINVAL;
	/* One range is composed of two (I/O value, gain) points. */
	if (ret % 4)
		return -EINVAL;

	ranges->nb_ranges = ret / 4;
	/* The worst case is one range per possible I/O value */
	if (ranges->nb_ranges > (s64)max_io_val - min_io_val + 1)
		return -EINVAL;

	ranges->tab_ranges = devm_kzalloc_objs(dev, *ranges->tab_ranges,
					       ranges->nb_ranges);
	if (!ranges->tab_ranges)
		return -ENOMEM;

	*kctrl_max = 0;
	for (i = 0; i < ranges->nb_ranges; i++) {
		range = &ranges->tab_ranges[i];

		ret = of_property_read_s32_index(np, ranges_property, i * 4, &s);
		if (ret)
			return ret;
		if (s < min_io_val || s > max_io_val)
			return -EINVAL;
		range->min.io_val = s;

		ret = of_property_read_s32_index(np, ranges_property, i * 4 + 1, &s);
		if (ret)
			return ret;
		range->min.gain_db = s;

		ret = of_property_read_s32_index(np, ranges_property, i * 4 + 2, &s);
		if (ret)
			return ret;
		if (s < min_io_val || s > max_io_val)
			return -EINVAL;
		range->max.io_val = s;

		ret = of_property_read_s32_index(np, ranges_property, i * 4 + 3, &s);
		if (ret)
			return ret;
		range->max.gain_db = s;

		if (i == 0)
			first_point = range->min;

		snd_soc_gain_range_order(range);

		ret = snd_soc_gain_check_new_range(range, ranges->tab_ranges, i);
		if (ret)
			return ret;

		range->nb_points = abs_diff(range->min.io_val, range->max.io_val) + 1;
		*kctrl_max += range->nb_points;
	}
	*kctrl_max -= 1;

	sort(ranges->tab_ranges, ranges->nb_ranges, sizeof(*ranges->tab_ranges),
	     snd_soc_gain_range_cmp, NULL);

	/* Keep the first point in the property as the initial gain. */
	*kctrl_val = 0;
	for (i = 0; i < ranges->nb_ranges; i++) {
		range = &ranges->tab_ranges[i];

		if (range->min.io_val == first_point.io_val &&
		    range->min.gain_db == first_point.gain_db)
			break;

		*kctrl_val += range->nb_points;

		if (range->max.io_val == first_point.io_val &&
		    range->max.gain_db == first_point.gain_db) {
			(*kctrl_val)--;
			break;
		}
	}

	return 0;
}

static inline int snd_soc_gain_ranges_to_value(const struct snd_soc_gain_ranges *ranges,
					       unsigned int kctrl_val)
{
	unsigned int index = kctrl_val;
	unsigned int i;

	for (i = 0; i < ranges->nb_ranges; i++) {
		const struct snd_soc_gain_range *range = &ranges->tab_ranges[i];

		if (index < range->nb_points)
			return range->min.io_val <= range->max.io_val ?
			       (s64)range->min.io_val + index :
			       (s64)range->min.io_val - index;
		index -= range->nb_points;
	}

	WARN(1, "kctrl_val %u out of ranges\n", kctrl_val);
	return ranges->tab_ranges[ranges->nb_ranges - 1].max.io_val;
}

static inline unsigned int *
snd_soc_gain_ranges_alloc_tlv(const struct snd_soc_gain_ranges *ranges)
{
	unsigned int index = 0;
	unsigned int *tlv;
	unsigned int *t;
	unsigned int i;

	tlv = kzalloc_objs(*tlv, 2 + ranges->nb_ranges * 6);
	if (!tlv)
		return NULL;

	t = tlv;
	*t++ = SNDRV_CTL_TLVT_DB_RANGE;
	*t++ = ranges->nb_ranges * 6 * sizeof(*tlv);
	for (i = 0; i < ranges->nb_ranges; i++) {
		const struct snd_soc_gain_range *range = &ranges->tab_ranges[i];

		*t++ = index;
		index += range->nb_points;
		*t++ = index - 1;
		*t++ = SNDRV_CTL_TLVT_DB_MINMAX;
		*t++ = 2 * sizeof(*tlv);
		*t++ = range->min.gain_db;
		*t++ = range->max.gain_db;
	}

	return tlv;
}

#endif /* __SND_SOC_CODECS_GAIN_RANGES_H */
