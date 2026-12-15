// SPDX-License-Identifier: GPL-2.0
/*
 * Two translation units (TU_B selects the second) linked with ThinLTO.
 * Importing bump() promotes the file-local helper(), renaming it
 * helper.llvm.<hash>.  The test splits helper() so its slow path lands in
 * helper.llvm.<hash>.cold.  The hash is content derived, so changing target()
 * alone changes it for both.
 *
 * Variants, each changing helper() in the patched build:
 *
 *   UNSPLIT        the slow path goes away, so helper() is no longer split
 *   LATE_PROMOTE   only the patched TU_B imports bump(), so only the patched
 *                  helper() is promoted
 *   CHANGE_HELPER  the fast path changes, so helper() stays split
 */

#ifdef TU_B

extern int bump(int x);

int other_entry(int x)
{
#if !defined(PATCHED) && defined(LATE_PROMOTE)
	return x;
#else
	return bump(x) + bump(x + 1);
#endif
}

#else

static const char __modinfo[]
	__attribute__((section(".modinfo"), used, aligned(1))) = "\0name=vmlinux";

static int counter;

static void __attribute__((cold, noinline)) slow_path(int x)
{
	__asm__ volatile("" :: "r"(x));
}

static int __attribute__((noinline)) helper(int x)
{
#if defined(PATCHED) && defined(UNSPLIT)
	return counter + x + 1;
#else
	if (__builtin_expect(x < 0, 0)) {
		slow_path(x);
		counter += 3;
	}
#if defined(PATCHED) && defined(CHANGE_HELPER)
	return counter + x + 5;
#else
	return counter + x;
#endif
#endif
}

int bump(int x)
{
	return helper(x);
}

int target(int x)
{
#ifdef PATCHED
	return helper(x) + 2;
#else
	return helper(x) + 1;
#endif
}

#endif
