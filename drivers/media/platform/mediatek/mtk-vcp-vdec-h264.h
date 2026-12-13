/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MTK_VCP_VDEC_H264_H
#define MTK_VCP_VDEC_H264_H

#include <linux/array_size.h>
#include <linux/bits.h>
#include <linux/limits.h>
#include <linux/types.h>
#include <linux/videodev2.h>

struct mtk_vcp_h264_sps {
	struct v4l2_rect crop;
	u32 width;
	u32 height;
	u8 primaries;
	u8 transfer;
	u8 matrix;
	bool full_range;
};

struct mtk_vcp_h264 {
	struct mtk_vcp_h264_sps sps[32];
	u8 pps[256]; /* SPS ID plus one, or zero when unavailable. */
};

struct mtk_vcp_h264_rbsp {
	const u8 *next;
	const u8 *end;
	u8 byte;
	u8 remaining;
	u8 zeros;
	bool invalid;
};

static u32 mtk_vcp_h264_bits(struct mtk_vcp_h264_rbsp *rbsp, unsigned int count)
{
	u32 value = 0;

	while (count-- && !rbsp->invalid) {
		if (!rbsp->remaining) {
			if (rbsp->next != rbsp->end && rbsp->zeros == 2 && *rbsp->next == 3) {
				rbsp->next++;
				rbsp->zeros = 0;
			}
			if (rbsp->next == rbsp->end) {
				rbsp->invalid = true;
				break;
			}
			rbsp->byte = *rbsp->next++;
			rbsp->remaining = 8;
			rbsp->zeros = rbsp->byte ? 0 : rbsp->zeros + 1;
		}
		value = (value << 1) | ((rbsp->byte >> --rbsp->remaining) & 1);
	}
	return value;
}

static u32 mtk_vcp_h264_ue(struct mtk_vcp_h264_rbsp *rbsp)
{
	unsigned int zeros = 0;

	while (!mtk_vcp_h264_bits(rbsp, 1)) {
		if (rbsp->invalid || zeros == 31) {
			rbsp->invalid = true;
			return U32_MAX;
		}
		zeros++;
	}
	return BIT(zeros) - 1 + mtk_vcp_h264_bits(rbsp, zeros);
}

static bool mtk_vcp_h264_high_profile(u32 profile)
{
	switch (profile) {
	case 44:
	case 83:
	case 86:
	case 100:
	case 110:
	case 118:
	case 122:
	case 128:
	case 134:
	case 135:
	case 138:
	case 139:
	case 244:
		return true;
	default:
		return false;
	}
}

static void mtk_vcp_h264_scaling_list(struct mtk_vcp_h264_rbsp *rbsp, unsigned int size)
{
	int last = 8, next = 8;

	while (size-- && next && !rbsp->invalid) {
		u32 code = mtk_vcp_h264_ue(rbsp);
		int delta;

		if (code > 256) {
			rbsp->invalid = true;
			return;
		}
		delta = code & 1 ? (int)(code + 1) / 2 : -(int)(code / 2);
		next = (last + delta + 256) & 255;
		if (next)
			last = next;
	}
}

static bool mtk_vcp_h264_crop(struct mtk_vcp_h264_rbsp *rbsp, struct mtk_vcp_h264_sps *sps,
			      u32 chroma, u32 rows_per_map_unit)
{
	u32 unit_x = chroma == 1 || chroma == 2 ? 2 : 1;
	u32 unit_y = rows_per_map_unit * (chroma == 1 ? 2 : 1);
	u32 left, right, top, bottom;

	sps->crop.width = sps->width;
	sps->crop.height = sps->height;
	if (!mtk_vcp_h264_bits(rbsp, 1))
		return !rbsp->invalid;

	left = mtk_vcp_h264_ue(rbsp);
	right = mtk_vcp_h264_ue(rbsp);
	top = mtk_vcp_h264_ue(rbsp);
	bottom = mtk_vcp_h264_ue(rbsp);
	if (rbsp->invalid || left >= sps->width / unit_x ||
	    right >= sps->width / unit_x - left || top >= sps->height / unit_y ||
	    bottom >= sps->height / unit_y - top)
		return false;

	sps->crop.left = left * unit_x;
	sps->crop.top = top * unit_y;
	sps->crop.width -= (left + right) * unit_x;
	sps->crop.height -= (top + bottom) * unit_y;
	return true;
}

static void mtk_vcp_h264_vui(struct mtk_vcp_h264_rbsp *rbsp, struct mtk_vcp_h264_sps *sps)
{
	if (!mtk_vcp_h264_bits(rbsp, 1))
		return;

	/* Skip the aspect ratio and overscan fields before the colour description. */
	if (mtk_vcp_h264_bits(rbsp, 1) && mtk_vcp_h264_bits(rbsp, 8) == 255)
		mtk_vcp_h264_bits(rbsp, 32);
	if (mtk_vcp_h264_bits(rbsp, 1))
		mtk_vcp_h264_bits(rbsp, 1);
	if (!mtk_vcp_h264_bits(rbsp, 1))
		return;

	mtk_vcp_h264_bits(rbsp, 3);
	sps->full_range = mtk_vcp_h264_bits(rbsp, 1);
	if (mtk_vcp_h264_bits(rbsp, 1)) {
		sps->primaries = mtk_vcp_h264_bits(rbsp, 8);
		sps->transfer = mtk_vcp_h264_bits(rbsp, 8);
		sps->matrix = mtk_vcp_h264_bits(rbsp, 8);
	}
}

static const struct mtk_vcp_h264_sps *
mtk_vcp_h264_parse_sps(struct mtk_vcp_h264 *h264, const u8 *start, const u8 *end)
{
	struct mtk_vcp_h264_rbsp rbsp = { .next = start, .end = end };
	struct mtk_vcp_h264_sps sps = {};
	u32 chroma = 1, separate_colour_plane = 0;
	u32 profile, id, poc, columns, rows, rows_per_map_unit;
	unsigned int i;

	profile = mtk_vcp_h264_bits(&rbsp, 8);
	mtk_vcp_h264_bits(&rbsp, 16); /* Constraints and level. */
	id = mtk_vcp_h264_ue(&rbsp);
	if (rbsp.invalid || id >= ARRAY_SIZE(h264->sps))
		return NULL;
	h264->sps[id].width = 0;

	if (mtk_vcp_h264_high_profile(profile)) {
		chroma = mtk_vcp_h264_ue(&rbsp);
		if (chroma > 3)
			return NULL;
		if (chroma == 3)
			separate_colour_plane = mtk_vcp_h264_bits(&rbsp, 1);
		mtk_vcp_h264_ue(&rbsp); /* Luma bit depth. */
		mtk_vcp_h264_ue(&rbsp); /* Chroma bit depth. */
		mtk_vcp_h264_bits(&rbsp, 1); /* Transform bypass. */
		if (mtk_vcp_h264_bits(&rbsp, 1)) {
			for (i = 0; i < (chroma == 3 ? 12 : 8); i++)
				if (mtk_vcp_h264_bits(&rbsp, 1))
					mtk_vcp_h264_scaling_list(&rbsp, i < 6 ? 16 : 64);
		}
	}

	mtk_vcp_h264_ue(&rbsp); /* Frame number size. */
	poc = mtk_vcp_h264_ue(&rbsp);
	if (poc == 0) {
		mtk_vcp_h264_ue(&rbsp);
	} else if (poc == 1) {
		u32 cycle;

		mtk_vcp_h264_bits(&rbsp, 1);
		mtk_vcp_h264_ue(&rbsp);
		mtk_vcp_h264_ue(&rbsp);
		cycle = mtk_vcp_h264_ue(&rbsp);
		if (cycle > 255)
			return NULL;
		for (i = 0; i < cycle; i++)
			mtk_vcp_h264_ue(&rbsp);
	} else if (poc != 2) {
		return NULL;
	}

	mtk_vcp_h264_ue(&rbsp); /* Reference count. */
	mtk_vcp_h264_bits(&rbsp, 1); /* Gaps in frame number. */
	columns = mtk_vcp_h264_ue(&rbsp);
	rows = mtk_vcp_h264_ue(&rbsp);
	rows_per_map_unit = mtk_vcp_h264_bits(&rbsp, 1) ? 1 : 2;
	if (rows_per_map_unit == 2)
		mtk_vcp_h264_bits(&rbsp, 1); /* MBAFF. */
	mtk_vcp_h264_bits(&rbsp, 1); /* Direct 8x8 inference. */
	if (columns >= U16_MAX / 16 || rows >= U16_MAX / (16 * rows_per_map_unit))
		return NULL;

	sps.width = 16 * (columns + 1);
	sps.height = 16 * rows_per_map_unit * (rows + 1);
	if (!mtk_vcp_h264_crop(&rbsp, &sps, separate_colour_plane ? 0 : chroma, rows_per_map_unit))
		return NULL;
	mtk_vcp_h264_vui(&rbsp, &sps);
	if (rbsp.invalid)
		return NULL;

	h264->sps[id] = sps;
	return &h264->sps[id];
}

static const struct mtk_vcp_h264_sps *
mtk_vcp_h264_parameter_set(struct mtk_vcp_h264 *h264, const u8 *nal, const u8 *end)
{
	struct mtk_vcp_h264_rbsp rbsp = { .next = nal + 1, .end = end };
	u32 pps, sps;

	switch (*nal & 0x1f) {
	case 7:
		return mtk_vcp_h264_parse_sps(h264, nal + 1, end);
	case 8:
		pps = mtk_vcp_h264_ue(&rbsp);
		sps = mtk_vcp_h264_ue(&rbsp);
		if (pps >= ARRAY_SIZE(h264->pps))
			return NULL;
		if (rbsp.invalid || sps >= ARRAY_SIZE(h264->sps)) {
			h264->pps[pps] = 0;
			return NULL;
		}
		h264->pps[pps] = sps + 1;
		return h264->sps[sps].width ? &h264->sps[sps] : NULL;
	default:
		return NULL;
	}
}

static const struct mtk_vcp_h264_sps *
mtk_vcp_h264_slice_sps(struct mtk_vcp_h264 *h264, const u8 *start, const u8 *end)
{
	struct mtk_vcp_h264_rbsp rbsp = { .next = start, .end = end };
	u32 pps, sps;

	mtk_vcp_h264_ue(&rbsp); /* First macroblock. */
	mtk_vcp_h264_ue(&rbsp); /* Slice type. */
	pps = mtk_vcp_h264_ue(&rbsp);
	if (rbsp.invalid || pps >= ARRAY_SIZE(h264->pps) || !h264->pps[pps])
		return NULL;

	sps = h264->pps[pps] - 1;
	return h264->sps[sps].width ? &h264->sps[sps] : NULL;
}

#endif /* MTK_VCP_VDEC_H264_H */
