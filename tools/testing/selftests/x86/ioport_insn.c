// SPDX-License-Identifier: GPL-2.0
/*
 * ioport_insn.c - Test the port I/O instructions from user space
 *
 * Check the architectural behavior of the string I/O instructions with and
 * without a REP prefix, and of the partial register write done by IN.
 *
 * The behavior is the same on bare metal and in a guest. Some guests emulate
 * these instructions in the kernel, and the emulation must give the same
 * result.
 */

#define _GNU_SOURCE
#include <err.h>
#include <stdio.h>
#include <signal.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <stdbool.h>
#include <sys/io.h>
#include <sys/mman.h>

#include "helpers.h"

/* The POST code port. A read or a write has no side effect. */
#define PORT		0x80
#define NR_PORTS	4

#define BUF_SIZE	8192
#define FILL		0x5a

/* Large enough that an emulator can have to do the instruction in parts. */
#define REP_COUNT_LARGE	5000

static int nerrs;

static jmp_buf jmpbuf;

static unsigned char *buf;

static void sigsegv(int sig, siginfo_t *si, void *ctx_void)
{
	siglongjmp(jmpbuf, 1);
}

static bool do_outs(bool rep, unsigned long *si, unsigned long *cx)
{
	sethandler(SIGSEGV, sigsegv, SA_RESETHAND);
	if (sigsetjmp(jmpbuf, 1) != 0)
		return false;

	if (rep)
		asm volatile ("rep outsb"
			      : "+S" (*si), "+c" (*cx) : "d" (PORT) : "memory");
	else
		asm volatile ("outsb"
			      : "+S" (*si), "+c" (*cx) : "d" (PORT) : "memory");

	clearhandler(SIGSEGV);
	return true;
}

static bool do_ins(bool rep, unsigned long *di, unsigned long *cx)
{
	sethandler(SIGSEGV, sigsegv, SA_RESETHAND);
	if (sigsetjmp(jmpbuf, 1) != 0)
		return false;

	if (rep)
		asm volatile ("rep insb"
			      : "+D" (*di), "+c" (*cx) : "d" (PORT) : "memory");
	else
		asm volatile ("insb"
			      : "+D" (*di), "+c" (*cx) : "d" (PORT) : "memory");

	clearhandler(SIGSEGV);
	return true;
}

/*
 * Without a REP prefix the instruction transfers one element and ignores
 * RCX. With a REP prefix it transfers RCX elements and leaves RCX at zero.
 */
static void test_string(bool in, bool rep, unsigned long count)
{
	unsigned long exp_adv = rep ? count : 1;
	unsigned long exp_cx = rep ? 0 : count;
	unsigned long ptr = (unsigned long)buf;
	const char *insn = in ? "INSB" : "OUTSB";
	const char *prefix = rep ? "REP " : "";
	unsigned long cx = count;
	unsigned long adv, i;
	bool ok;

	printf("[RUN]\t%s%s with RCX = %lu\n", prefix, insn, count);

	memset(buf, FILL, BUF_SIZE);

	ok = in ? do_ins(rep, &ptr, &cx) : do_outs(rep, &ptr, &cx);
	if (!ok) {
		printf("[FAIL]\t%s%s faulted\n", prefix, insn);
		nerrs++;
		return;
	}

	adv = ptr - (unsigned long)buf;
	if (adv != exp_adv || cx != exp_cx) {
		printf("[FAIL]\t%s%s: pointer advanced by %lu (expected %lu)",
		       prefix, insn, adv, exp_adv);
		printf(", RCX = %lu (expected %lu)\n", cx, exp_cx);
		nerrs++;
		return;
	}

	/* INS must not write more than the elements it transferred. */
	for (i = exp_adv; in && i < BUF_SIZE; i++) {
		if (buf[i] != FILL) {
			printf("[FAIL]\t%s%s wrote to offset %lu\n",
			       prefix, insn, i);
			nerrs++;
			return;
		}
	}

	printf("[OK]\t%s%s: pointer advanced by %lu, RCX = %lu\n",
	       prefix, insn, adv, cx);
}

/*
 * An 8-bit or 16-bit IN keeps the upper bits of RAX. A 32-bit IN zero-extends
 * the result into the full register.
 */
static void test_in(int size)
{
	const unsigned long init = (unsigned long)0x1122334455667788ULL;
	unsigned long ax = init;
	unsigned long keep;

	printf("[RUN]\t%d-bit IN\n", size * 8);

	switch (size) {
	case 1:
		asm volatile ("inb %%dx, %%al" : "+a" (ax) : "d" (PORT));
		keep = ~0xffUL;
		break;
	case 2:
		asm volatile ("inw %%dx, %%ax" : "+a" (ax) : "d" (PORT));
		keep = ~0xffffUL;
		break;
	default:
		asm volatile ("inl %%dx, %%eax" : "+a" (ax) : "d" (PORT));
		keep = 0;
		break;
	}

	if (keep && (ax & keep) != (init & keep)) {
		printf("[FAIL]\t%d-bit IN changed the upper bits: RAX = 0x%lx (was 0x%lx)\n",
		       size * 8, ax, init);
		nerrs++;
		return;
	}

	if (!keep && (ax & ~0xffffffffUL)) {
		printf("[FAIL]\t32-bit IN did not zero-extend: RAX = 0x%lx\n", ax);
		nerrs++;
		return;
	}

	printf("[OK]\t%d-bit IN: RAX = 0x%lx\n", size * 8, ax);
}

int main(void)
{
	long page_size = sysconf(_SC_PAGESIZE);

	if (ioperm(PORT, NR_PORTS, 1) != 0) {
		printf("[SKIP]\tioperm(0x%x, %d, 1) failed (%d) -- try running as root\n",
		       PORT, NR_PORTS, errno);
		return KSFT_SKIP;
	}

	/*
	 * Put an inaccessible page after the buffer. A string instruction
	 * that does not stop then takes a fault and does not damage other
	 * memory.
	 */
	buf = mmap(NULL, BUF_SIZE + page_size, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (buf == MAP_FAILED)
		err(1, "mmap");
	if (mprotect(buf + BUF_SIZE, page_size, PROT_NONE) != 0)
		err(1, "mprotect");

	test_string(false, false, 5);
	test_string(true, false, 5);

	test_string(false, true, 5);
	test_string(true, true, 5);
	test_string(false, true, REP_COUNT_LARGE);
	test_string(true, true, REP_COUNT_LARGE);

	test_in(1);
	test_in(2);
	test_in(4);

	return nerrs ? 1 : 0;
}
