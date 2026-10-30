// SPDX-License-Identifier: GPL-2.0-only
/* Copyright Altera Corporation (C) 2026. All rights reserved.
 */

#include <linux/export.h>
#include <linux/string.h>
#include <linux/types.h>

/*
 * Software 32-bit multiply for cores built without the hardware multiplier.
 */
s32 __mulsi3(s32 a, s32 b);
s32 __divsi3(s32 a, s32 b);
s32 __udivsi3(s32 a, s32 b);
s32 __modsi3(s32 a, s32 b);
s32 __umodsi3(s32 a, s32 b);
int __gcc_bcmp(const void *s1, const void *s2, size_t len);

static u32 udivmodsi4(u32 num, u32 den, int modwanted)
{
	u32 bit = 1;
	u32 res = 0;

	while (den < num && bit && !(den & (1U << 31))) {
		den <<= 1;
		bit <<= 1;
	}

	while (bit) {
		if (num >= den) {
			num -= den;
			res |= bit;
		}
		bit >>= 1;
		den >>= 1;
	}

	return modwanted ? num : res;
}

s32 __mulsi3(s32 a, s32 b)
{
	s32 res = 0;
	u32 cnt = a;

	while (cnt) {
		if (cnt & 1)
			res += b;

		b <<= 1;
		cnt >>= 1;
	}

	return res;
}
EXPORT_SYMBOL(__mulsi3);

s32 __divsi3(s32 a, s32 b)
{
	int neg = 0;
	s32 res;

	if (a < 0) {
		a = -a;
		neg = !neg;
	}

	if (b < 0) {
		b = -b;
		neg = !neg;
	}

	res = udivmodsi4(a, b, 0);
	if (neg)
		res = -res;

	return res;
}
EXPORT_SYMBOL(__divsi3);

s32 __udivsi3(s32 a, s32 b)
{
	return udivmodsi4(a, b, 0);
}
EXPORT_SYMBOL(__udivsi3);

s32 __modsi3(s32 a, s32 b)
{
	int neg = 0;
	s32 res;

	if (a < 0) {
		a = -a;
		neg = 1;
	}

	if (b < 0)
		b = -b;

	res = udivmodsi4(a, b, 1);
	if (neg)
		res = -res;

	return res;
}
EXPORT_SYMBOL(__modsi3);

s32 __umodsi3(s32 a, s32 b)
{
	return udivmodsi4(a, b, 1);
}
EXPORT_SYMBOL(__umodsi3);

int __gcc_bcmp(const void *s1, const void *s2, size_t len)
{
	return memcmp(s1, s2, len);
}
EXPORT_SYMBOL(__gcc_bcmp);

