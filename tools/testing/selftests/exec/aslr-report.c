// SPDX-License-Identifier: GPL-2.0-only
/*
 * Helper for aslr: print where this exec placed the executable, ld.so, the
 * heap and argv[0].
 */
#include <stdio.h>
#include <sys/auxv.h>
#include <unistd.h>

/* End of .bss, set by the linker. */
extern char end[];

int main(int argc, char **argv)
{
	/*
	 * The heap starts a fixed distance past .bss unless the loader
	 * randomized it, so report that distance: the executable's own
	 * placement must not count. Read it before anything can call brk().
	 */
	char *brk = sbrk(0);

	if (argc < 1)
		return 1;
	printf("%lx %lx %lx %lx\n", getauxval(AT_ENTRY), getauxval(AT_BASE),
	       (unsigned long)(brk - end), (unsigned long)argv[0]);
	return 0;
}
