/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __CLK_REALTEK_FREQ_TABLE_H
#define __CLK_REALTEK_FREQ_TABLE_H

#include <linux/limits.h>
#include <linux/math.h>
#include <linux/types.h>

struct rtk_freq_table {
	u32 val;
	unsigned long rate;
};

#define FREQ_TABLE_END    \
	{                 \
		.rate = 0 \
	}

#define ftbl_find_closest_by_rate(_tbl, _rate, _min, _max) ({		\
	typeof(_tbl) __tbl = (_tbl);					\
	typeof(&(__tbl)[0]) __best = NULL, __e;				\
	unsigned long __r = (_rate), __lo = (_min), __hi = (_max);	\
	unsigned long __best_delta = ULONG_MAX;				\
									\
	for (__e = (__tbl); __e->rate; __e++) {				\
		unsigned long __d;					\
									\
		if (__e->rate < __lo || __e->rate > __hi)		\
			continue;					\
									\
		__d = abs_diff(__e->rate, __r);				\
		if (__d < __best_delta) {				\
			__best_delta = __d;				\
			__best = __e;					\
		}							\
	}								\
	__best;								\
})

const struct rtk_freq_table *ftbl_find_by_rate(const struct rtk_freq_table *ftbl,
					       unsigned long rate);
const struct rtk_freq_table *
ftbl_find_by_val_with_mask(const struct rtk_freq_table *ftbl, u32 mask, u32 value);

#endif /* __CLK_REALTEK_FREQ_TABLE_H */
