// SPDX-License-Identifier: GPL-2.0-only
/*
 * Maxim MAX11936 touchscreen: contacts from the raw frames.
 *
 * The controller does not report touches. It drives all n_tx drive lines at
 * once with a code (step k drives line s with sign BASE[(s + k) % n_tx]) and
 * delivers one row of n_rx sense values per step, plus one reference row.
 * An element is the crossing of one drive and one sense line; its signal is
 * its decoded value. Per frame:
 *  1. baseline of the raw frame (IIR in Q4), frozen while touched, taken
 *     anew after a run of frames with a negative signal
 *  2. difference to the baseline, decoded with the inverse of the code
 *     matrix: S[s][c] = sum_k E[(s + k) % n_tx] * d[k][c] >> 16
 *  3. regions above t_off; palms (too large) and hands gripping an edge are
 *     dropped
 *  4. local maxima (3x3): a new contact needs t_on, one near a current
 *     contact t_off
 *  5. centroid in a window of +-2 drive x +-1 sense lines above a quarter of
 *     the peak, mapped to the screen
 * Integer arithmetic only; everything sized by struct max11936_panel.
 */

#include <linux/errno.h>
#include <linux/minmax.h>
#include <linux/string.h>
#include <linux/types.h>

#include "max11936.h"

#define BASE_SHIFT	6	/* IIR: B += (raw - B) >> BASE_SHIFT */
#define NEG_THR		(-40)	/* negative signal ... */
#define NEG_FRAMES	16	/* ... for this many frames: new baseline */
#define DIFF_CLAMP	8191	/* keeps the decoding sums within s32 */
#define WIN_S		2
#define WIN_C		1
#define FLOOR_SHIFT	2	/* centroid weight: S - peak / 4 */
#define NEAR_PX		64	/* t_off suffices this close to a contact */

/*
 * Tegra Note 7 (P1640, P1988): 40 drive x 24 sense lines, drive code
 * 0xb4bb173888. Its 40 x 40 code matrix is left-circulant, so is the
 * inverse: one row of 40 values in Q16.
 */
static const s32 tegratab_code_inv[40] = {
	1078, -2791, 2001, 1039, -2884, 1187, -2394, -2372, 1596, -2432,
	967, 1108, 1217, -1378, -26, 938, -2477, -2440, -2428, -905,
	-1264, 954, 1588, 669, -2574, -924, 1041, 1123, 1081, -2210,
	-1838, -3500, 127, -2443, -2973, -2258, -398, -2301, -2363, -2910,
};

const struct max11936_panel max11936_tegratab = {
	.n_tx = 40,
	.n_rx = 24,
	.code = 0xb4bb173888ULL,
	.code_inv = tegratab_code_inv,
	.t_on = 60,
	.t_off = 35,
	.palm_area = 30,
	.palm_max = 40,
	.palm_one = 32,
	.grip_row = 5,
	.grip_col = 9,
	/*
	 * Fitted to the positions touch_fusion reported; contacts on the
	 * outermost lines map to up to 4 pixels outside the screen.
	 */
	.x0 = 203520,		/* x = 795.0 - 34.70 c */
	.kx = 8883,
	.y0 = 325069,		/* y = 1269.8 - 32.66 s */
	.ky = 8361,
	.x_max = 799,
	.y_max = 1279,
	.fuzz = 8,
	.release = 3,
	.min_sep = 48,
	.pen_area = 4,
	.pen_v_max = 300,
	.pen_frames = 6,
};

#define SIG(a, s, c)	((a)->sig[(s) * (a)->p->n_rx + (c)])
#define LABEL(a, s, c)	((a)->label[(s) * (a)->p->n_rx + (c)])

/* Return: 0 if the panel data fit the work areas and make sense */
int max11936_panel_check(const struct max11936_panel *p)
{
	if (p->n_tx < 3 || p->n_tx > MAX11936_TX_MAX ||
	    p->n_rx < 3 || p->n_rx > MAX11936_RX_MAX ||
	    p->t_off <= 0 || p->t_on < p->t_off)
		return -EINVAL;

	return 0;
}

/* start afresh: no baseline, no contacts */
void max11936_algo_reset(struct max11936_algo *a, const struct max11936_panel *p)
{
	a->p = p;
	a->base_valid = false;
	a->neg = 0;
}

static void max11936_set_base(struct max11936_algo *a, const s16 *raw)
{
	int n = (a->p->n_tx + 1) * a->p->n_rx;

	for (int k = 0; k < n; k++)
		a->base[k] = raw[k] * 16;
	a->base_valid = true;
}

static void max11936_decode(struct max11936_algo *a, const s16 *raw)
{
	const struct max11936_panel *p = a->p;
	int nt = p->n_tx, nr = p->n_rx;

	if (!a->base_valid)
		max11936_set_base(a, raw);

	for (int k = 0; k < nt * nr; k++)
		a->diff[k] = clamp(raw[k] - (a->base[k] >> 4),
				   -DIFF_CLAMP, DIFF_CLAMP);

	/*
	 * Row by row: every partial sum stays below n_tx * max|code_inv| *
	 * DIFF_CLAMP, for the Tegra Note 7 40 * 3500 * 8191 < 2^31.
	 */
	for (int s = 0; s < nt; s++) {
		s32 acc[MAX11936_RX_MAX] = { };

		for (int k = 0; k < nt; k++) {
			s32 e = p->code_inv[s + k < nt ? s + k : s + k - nt];
			const s32 *d = a->diff + k * nr;

			for (int c = 0; c < nr; c++)
				acc[c] += e * d[c];
		}
		for (int c = 0; c < nr; c++)
			SIG(a, s, c) = (acc[c] + 32768) >> 16;
	}
}

static void max11936_update_base(struct max11936_algo *a, const s16 *raw,
				 bool touched)
{
	int nt = a->p->n_tx, nr = a->p->n_rx;
	bool neg = false;

	if (touched) {
		a->neg = 0;
		return;
	}

	for (int k = 0; k < nt * nr; k++)
		if (a->sig[k] < NEG_THR)
			neg = true;
	a->neg = neg ? a->neg + 1 : 0;
	if (a->neg >= NEG_FRAMES) {
		max11936_set_base(a, raw);
		a->neg = 0;
		return;
	}

	for (int k = 0; k < (nt + 1) * nr; k++)
		a->base[k] += (raw[k] * 16 - a->base[k]) >> BASE_SHIFT;
}

/* regions above t_off (4-neighbourhood); returns their number */
static int max11936_regions(struct max11936_algo *a)
{
	static const s8 ds[4] = { 1, -1, 0, 0 }, dc[4] = { 0, 0, 1, -1 };
	int nt = a->p->n_tx, nr = a->p->n_rx, t_off = a->p->t_off;
	int n = 0;

	memset(a->label, 0, nt * nr * sizeof(*a->label));

	for (int s = 0; s < nt; s++) {
		for (int c = 0; c < nr; c++) {
			int sp = 0, area = 0;

			if (SIG(a, s, c) < t_off || LABEL(a, s, c))
				continue;

			LABEL(a, s, c) = ++n;
			a->stack[sp++] = s * nr + c;
			while (sp) {
				int e = a->stack[--sp], u = e / nr, w = e % nr;

				area++;
				for (int i = 0; i < 4; i++) {
					int uu = u + ds[i], ww = w + dc[i];

					if (uu < 0 || uu >= nt || ww < 0 || ww >= nr ||
					    LABEL(a, uu, ww) || SIG(a, uu, ww) < t_off)
						continue;
					LABEL(a, uu, ww) = n;
					a->stack[sp++] = uu * nr + ww;
				}
			}
			a->area[n] = area;
		}
	}

	return n;
}

/* region lies along an edge like a gripping hand */
static bool max11936_grip(struct max11936_algo *a, int g)
{
	int nt = a->p->n_tx, nr = a->p->n_rx;
	int row0 = 0, row1 = 0, col0 = 0, col1 = 0;

	for (int i = 0; i < nr; i++) {
		row0 += LABEL(a, 0, i) == g;
		row1 += LABEL(a, nt - 1, i) == g;
	}
	for (int i = 0; i < nt; i++) {
		col0 += LABEL(a, i, 0) == g;
		col1 += LABEL(a, i, nr - 1) == g;
	}

	return max(row0, row1) >= a->p->grip_row ||
	       max(col0, col1) >= a->p->grip_col;
}

static bool max11936_is_peak(struct max11936_algo *a, int s, int c)
{
	int nt = a->p->n_tx, nr = a->p->n_rx;
	s32 v = SIG(a, s, c);

	for (int ds = -1; ds <= 1; ds++) {
		for (int dc = -1; dc <= 1; dc++) {
			int u = s + ds, w = c + dc;
			s32 nb;

			if ((!ds && !dc) || u < 0 || u >= nt || w < 0 || w >= nr)
				continue;
			nb = SIG(a, u, w);
			/* on a tie the earlier element wins */
			if (nb > v || (nb == v && (ds < 0 || (!ds && dc < 0))))
				return false;
		}
	}

	return true;
}

/* centroid around a peak, mapped to the screen */
static void max11936_centroid(struct max11936_algo *a, int s, int c,
			      struct max11936_peak *pk)
{
	const struct max11936_panel *p = a->p;
	s32 floor = SIG(a, s, c) >> FLOOR_SHIFT;
	s32 sw = 0, ss = 0, sc = 0, sq, cq;

	for (int ds = -WIN_S; ds <= WIN_S; ds++) {
		for (int dc = -WIN_C; dc <= WIN_C; dc++) {
			int u = s + ds, w = c + dc;
			s32 q;

			if (u < 0 || u >= p->n_tx || w < 0 || w >= p->n_rx ||
			    SIG(a, u, w) <= floor)
				continue;
			q = SIG(a, u, w) - floor;
			sw += q;
			ss += q * u;
			sc += q * w;
		}
	}

	/*
	 * The peak itself is above floor (t_off > 0), so sw > 0. |S| stays
	 * below n_tx * max|code_inv| * DIFF_CLAMP >> 16, for the Tegra Note 7
	 * 8523, which keeps ss * 256 and sc * 256 below 1.3 * 10^9.
	 */
	sq = (ss * 256 + sw / 2) / sw;
	cq = (sc * 256 + sw / 2) / sw;
	pk->x = (p->x0 - ((p->kx * cq) >> 8)) >> 8;
	pk->y = (p->y0 - ((p->ky * sq) >> 8)) >> 8;
}

static bool max11936_near(const struct max11936_peak *pk,
			  const struct max11936_slot *slots, int nslots)
{
	for (int i = 0; i < nslots; i++) {
		s32 dx = pk->x - slots[i].x, dy = pk->y - slots[i].y;

		if (slots[i].active && dx * dx + dy * dy <= NEAR_PX * NEAR_PX)
			return true;
	}

	return false;
}

/*
 * A finger lying flat, or cut off by the edge of the panel, can show two
 * maxima two lines apart. Their centroid windows overlap, so the two
 * centroids end up a few pixels apart; keep the stronger one. @c is sorted
 * strongest first.
 */
static int max11936_merge(const struct max11936_panel *p,
			  struct max11936_contact *c, int n)
{
	s32 d2 = p->min_sep * p->min_sep;
	int k = 0;

	for (int i = 0; i < n; i++) {
		int j;

		for (j = 0; j < k; j++) {
			s32 dx = c[i].x - c[j].x, dy = c[i].y - c[j].y;

			if (dx * dx + dy * dy < d2)
				break;
		}
		if (j == k)
			c[k++] = c[i];
	}

	return k;
}

/**
 * max11936_algo_frame() - contacts of one frame
 * @a: state
 * @raw: (n_tx + 1) x n_rx words as read from the chip
 * @slots: current contacts, for the hysteresis
 * @nslots: number of @slots
 * @out: up to MAX11936_MAX_CONTACTS contacts, strongest first
 *
 * Return: number of contacts in @out
 */
int max11936_algo_frame(struct max11936_algo *a, const s16 *raw,
			const struct max11936_slot *slots, int nslots,
			struct max11936_contact *out)
{
	const struct max11936_panel *p = a->p;
	int nt = p->n_tx, nr = p->n_rx;
	int npk = 0, n = 0, regions;
	bool touched = false;

	max11936_decode(a, raw);
	regions = max11936_regions(a);
	memset(a->npeaks, 0, (regions + 1) * sizeof(*a->npeaks));

	for (int s = 0; s < nt; s++) {
		for (int c = 0; c < nr; c++) {
			struct max11936_peak *pk = &a->peaks[npk];

			if (SIG(a, s, c) < p->t_off)
				continue;
			touched = true;
			if (npk >= MAX11936_MAX_PEAKS || !max11936_is_peak(a, s, c))
				continue;

			pk->v = SIG(a, s, c);
			pk->region = LABEL(a, s, c);
			pk->edge = !s || s == nt - 1 || !c || c == nr - 1;
			max11936_centroid(a, s, c, pk);
			a->npeaks[pk->region]++;
			npk++;
		}
	}

	for (int i = 0; i < npk; i++) {
		const struct max11936_peak *pk = &a->peaks[i];
		s32 area = a->area[pk->region], peaks = a->npeaks[pk->region];
		int j;

		/* palm, grip */
		if (area > p->palm_max || area > p->palm_area * peaks ||
		    (peaks == 1 && area > p->palm_one) ||
		    max11936_grip(a, pk->region))
			continue;
		/* hysteresis */
		if (pk->v < p->t_on && !max11936_near(pk, slots, nslots))
			continue;

		/* strongest first, stable for equal peaks; the weakest drop out */
		if (n == MAX11936_MAX_CONTACTS && out[n - 1].v >= pk->v)
			continue;
		for (j = min(n, MAX11936_MAX_CONTACTS - 1); j > 0 && out[j - 1].v < pk->v; j--)
			out[j] = out[j - 1];
		out[j].x = pk->x;
		out[j].y = pk->y;
		out[j].v = pk->v;
		/*
		 * A pen tip covers few elements and stays weak. So does a finger
		 * cut off by the edge of the panel.
		 */
		out[j].pen = area <= p->pen_area && pk->v < p->pen_v_max &&
			     !pk->edge;
		n = min(n + 1, MAX11936_MAX_CONTACTS);
	}

	n = max11936_merge(p, out, n);
	max11936_update_base(a, raw, touched);
	return n;
}

/**
 * max11936_slots_match() - keep undecided contacts in their slots
 * @slots: slot state
 * @nslots: number of @slots
 * @c: contacts of the frame
 * @slot: slot of each contact from input_mt_assign_slots(), updated
 * @n: number of contacts
 * @dmax: largest move per frame
 *
 * A contact whose tool is not decided yet has not been reported, so
 * input_mt_assign_slots() treats its slot as free and may match the contact
 * to another free slot. Move such contacts back to the nearest undecided slot.
 */
void max11936_slots_match(const struct max11936_slot *slots, int nslots,
			  const struct max11936_contact *c, int *slot, int n,
			  s32 dmax)
{
	bool taken[MAX11936_MAX_CONTACTS] = { };

	for (int i = 0; i < n; i++)
		if (slot[i] >= 0 && slot[i] < nslots && slots[slot[i]].reported)
			taken[slot[i]] = true;

	for (int i = 0; i < n; i++) {
		s32 best = dmax * dmax + 1;
		int u = -1;

		if (slot[i] < 0 || slot[i] >= nslots || slots[slot[i]].reported)
			continue;
		for (int k = 0; k < nslots; k++) {
			s32 dx = c[i].x - slots[k].x, dy = c[i].y - slots[k].y;

			if (!slots[k].active || slots[k].reported || taken[k] ||
			    dx * dx + dy * dy >= best)
				continue;
			best = dx * dx + dy * dy;
			u = k;
		}
		if (u < 0)
			continue;
		/* swap with a contact that got slot u */
		for (int j = 0; j < n; j++)
			if (slot[j] == u)
				slot[j] = slot[i];
		slot[i] = u;
		taken[u] = true;
	}
}

/**
 * max11936_slots_update() - apply the contacts of a frame to the slots
 * @p: panel data
 * @slots: slot state
 * @nslots: number of @slots
 * @c: contacts of the frame
 * @slot: slot of each contact (input_mt_assign_slots(), max11936_slots_match())
 * @n: number of contacts
 *
 * A contact is a finger as soon as one frame shows a finger; one that looks
 * like a pen in its first @p->pen_frames frames is a pen. Until then it is
 * not reported, and it is dropped if it vanishes before: pen taps shorter
 * than that are lost (the shortest one recorded lasted 11 frames). The tool
 * stays for the life of the contact. A reported contact that vanishes stays
 * for @p->release frames at its last position, which bridges the flicker of
 * a finger whose signal crosses t_off while it is lifted.
 */
void max11936_slots_update(const struct max11936_panel *p,
			   struct max11936_slot *slots, int nslots,
			   const struct max11936_contact *c, const int *slot,
			   int n)
{
	bool seen[MAX11936_MAX_CONTACTS] = { };

	for (int i = 0; i < n; i++) {
		struct max11936_slot *s;

		if (slot[i] < 0 || slot[i] >= nslots || seen[slot[i]])
			continue;
		s = &slots[slot[i]];
		seen[slot[i]] = true;
		s->missed = 0;
		s->x = c[i].x;
		s->y = c[i].y;

		if (!s->active) {
			s->active = true;
			s->reported = false;
			s->frames = 0;
		}
		if (!s->reported) {
			s->frames++;
			if (!c[i].pen || s->frames >= p->pen_frames) {
				s->pen = c[i].pen;
				s->reported = true;
			}
		}
	}

	for (int i = 0; i < nslots; i++) {
		struct max11936_slot *s = &slots[i];

		if (!s->active || seen[i])
			continue;
		/* gone before the tool was decided: a blip or a lift-off tail */
		if (!s->reported || ++s->missed > p->release)
			*s = (struct max11936_slot){ };
	}
}
