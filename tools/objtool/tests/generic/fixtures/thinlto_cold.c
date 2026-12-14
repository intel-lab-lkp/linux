// SPDX-License-Identifier: GPL-2.0
/*
 * Two translation units (TU_B selects the second) linked with ThinLTO.
 * Importing bump() promotes the file-local helper(), renaming it
 * helper.llvm.<hash>.  The test splits helper() so its slow path lands in
 * helper.llvm.<hash>.cold.  The hash is content derived, so changing target()
 * alone changes it for both.
 */

#ifdef TU_B

extern int bump(int x);

int other_entry(int x)
{
	return bump(x) + bump(x + 1);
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
	if (__builtin_expect(x < 0, 0)) {
		slow_path(x);
		counter += 3;
	}
	return counter + x;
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
