// SPDX-License-Identifier: GPL-2.0
/*
 * Patched code which takes the address of a function.  A PATCH_<name> knob
 * makes the patched arm() take the address of one more function.
 */
#define noinline __attribute__((__noinline__))

static const char __modinfo[]
	__attribute__((section(".modinfo"), used, aligned(1))) = "\0name=vmlinux";

#ifdef PATCHED
#define K 2
#else
#define K 1
#endif

int (*ptr)(int x);
int (*ptr2)(int x);
int sink;

/* Changed.  The original arm() takes its address, so ENDBR stays. */
noinline int callback(int x)
{
	return x * 3 + K;
}

/* Changed.  Only called directly, so objtool seals its ENDBR. */
noinline int sealed(int x)
{
	return x * 5 + K;
}

/* Not changed.  Only called directly, so objtool seals its ENDBR. */
noinline int quiet(int x)
{
	return x * 7;
}

/* Not changed.  open_ptr keeps its ENDBR. */
noinline int open_fn(int x)
{
	return x * 11;
}

int (*open_ptr)(int x) = open_fn;

void arm(void)
{
	sink += K;
	ptr = callback;
#if defined(PATCHED) && defined(PATCH_QUIET)
	ptr2 = quiet;
#endif
#if defined(PATCHED) && defined(PATCH_OPEN)
	ptr2 = open_fn;
#endif
}

int caller(int x)
{
	return callback(x) + sealed(x) + quiet(x) + open_fn(x) + K;
}
