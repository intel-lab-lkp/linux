/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Maxim MAX11936 touchscreen: evaluation of the raw frames
 * (max11936-algo.c), shared with max11936-core.c.
 */
#ifndef _MAX11936_H
#define _MAX11936_H

#include <linux/types.h>

/* Largest panel the work areas are sized for */
#define MAX11936_TX_MAX		40
#define MAX11936_RX_MAX		24
#define MAX11936_MAX_CONTACTS	10
#define MAX11936_MAX_PEAKS	(MAX11936_TX_MAX * MAX11936_RX_MAX / 4)

/**
 * struct max11936_panel - panel and tuning data of one device
 * @n_tx: drive lines (coded steps), a frame has n_tx + 1 rows
 * @n_rx: sense lines
 * @code: drive code, n_tx bits; step k drives line s with symbol
 *	(s + k) % n_tx, symbol i is bit n_tx - 1 - i (1: +, 0: -)
 * @code_inv: inverse of the drive code matrix in Q16, one row of n_tx
 *	values: D[s][k] = code_inv[(s + k) % n_tx]
 * @t_on: signal (decoded value of an element) for a new contact
 * @t_off: decoded signal for a contact to stay, and region boundary
 * @palm_area: a region with more elements per peak than this is a palm
 * @palm_max: ... or with more elements than this in total
 * @palm_one: ... or with more than this and a single peak
 * @grip_row: a region with this many elements on the first/last drive line
 *	is a hand gripping the edge
 * @grip_col: ... alike on the first/last sense line
 * @x0: x = (x0 - (kx * c >> 8)) >> 8, c = sense position in 1/256 lines
 * @kx: see @x0
 * @y0: y = (y0 - (ky * s >> 8)) >> 8, s = drive position in 1/256 lines
 * @ky: see @y0
 * @x_max: largest x of the screen
 * @y_max: largest y of the screen
 * @fuzz: input fuzz of the position, against jitter
 * @release: frames a contact is kept after it vanished (lift-off flicker)
 * @min_sep: contacts closer than this many pixels are one (the weaker goes)
 * @pen_area: a contact whose region has at most this many elements ...
 * @pen_v_max: ... and whose peak stays below this looks like a pen
 * @pen_frames: a contact that looks like a pen in this many frames is one
 */
struct max11936_panel {
	u8 n_tx, n_rx;
	u64 code;
	const s32 *code_inv;
	s32 t_on, t_off;
	s32 palm_area, palm_max, palm_one;
	s32 grip_row, grip_col;
	s32 x0, kx, y0, ky;
	s32 x_max, y_max;
	s32 fuzz;
	u8 release;
	s32 min_sep;
	s32 pen_area, pen_v_max;
	u8 pen_frames;
};

/**
 * struct max11936_contact - a contact found in one frame
 * @x: screen position
 * @y: screen position
 * @v: peak of the decoded signal
 * @pen: looks like a pen
 */
struct max11936_contact {
	s32 x, y, v;
	bool pen;
};

/**
 * struct max11936_slot - state of one MT slot
 * @active: slot holds a contact
 * @reported: tool decided, contact is reported
 * @pen: tool, fixed when decided
 * @frames: frames seen while undecided
 * @missed: frames the contact has not been seen
 * @x: last position (before touchscreen transformation)
 * @y: last position
 */
struct max11936_slot {
	bool active;
	bool reported;
	bool pen;
	u8 frames;
	u8 missed;
	s32 x, y;
};

struct max11936_peak {
	s32 v, x, y, region;
	bool edge;
};

/**
 * struct max11936_algo - evaluation state and work areas
 * @p: panel data
 * @base: baseline of the raw frame, Q4
 * @base_valid: @base holds a frame
 * @neg: frames in a row with a negative signal
 * @diff: raw frame minus baseline
 * @sig: decoded signal, n_tx x n_rx
 * @label: region of each element, 0 = none
 * @stack: work area of the region search
 * @area: elements per region
 * @npeaks: peaks per region
 * @peaks: all local maxima
 */
struct max11936_algo {
	const struct max11936_panel *p;
	s32 base[(MAX11936_TX_MAX + 1) * MAX11936_RX_MAX];
	bool base_valid;
	int neg;
	s32 diff[MAX11936_TX_MAX * MAX11936_RX_MAX];
	s32 sig[MAX11936_TX_MAX * MAX11936_RX_MAX];
	s16 label[MAX11936_TX_MAX * MAX11936_RX_MAX];
	s16 stack[MAX11936_TX_MAX * MAX11936_RX_MAX];
	s32 area[MAX11936_TX_MAX * MAX11936_RX_MAX + 1];
	s32 npeaks[MAX11936_TX_MAX * MAX11936_RX_MAX + 1];
	struct max11936_peak peaks[MAX11936_MAX_PEAKS];
};

int max11936_panel_check(const struct max11936_panel *p);
void max11936_algo_reset(struct max11936_algo *a, const struct max11936_panel *p);
int max11936_algo_frame(struct max11936_algo *a, const s16 *raw,
			const struct max11936_slot *slots, int nslots,
			struct max11936_contact *out);
void max11936_slots_match(const struct max11936_slot *slots, int nslots,
			  const struct max11936_contact *c, int *slot, int n,
			  s32 dmax);
void max11936_slots_update(const struct max11936_panel *p,
			   struct max11936_slot *slots, int nslots,
			   const struct max11936_contact *c, const int *slot,
			   int n);

extern const struct max11936_panel max11936_tegratab;

#endif
