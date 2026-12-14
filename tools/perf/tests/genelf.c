// SPDX-License-Identifier: GPL-2.0-only
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <linux/compiler.h>
#include <linux/kernel.h>
#include <linux/unaligned.h>

#include "debug.h"
#include "tests.h"

#ifdef HAVE_JITDUMP
#include <libelf.h>
#include "../util/genelf.h"
#include "../util/jitdump.h"
#include "../util/llvm.h"
#endif

#define TEMPL "/tmp/perf-test-XXXXXX"

static int test__jit_write_elf(struct test_suite *test __maybe_unused,
			       int subtest __maybe_unused)
{
#ifdef HAVE_JITDUMP
	static unsigned char x86_code[] = {
		0xBB, 0x2A, 0x00, 0x00, 0x00, /* movl $42, %ebx */
		0xB8, 0x01, 0x00, 0x00, 0x00, /* movl $1, %eax */
		0xCD, 0x80            /* int $0x80 */
	};
	char path[PATH_MAX];
	int fd, ret;

	strcpy(path, TEMPL);

	fd = mkstemp(path);
	if (fd < 0) {
		perror("mkstemp failed");
		return TEST_FAIL;
	}

	pr_info("Writing jit code to: %s\n", path);

	ret = jit_write_elf(fd, 0, "main", x86_code, sizeof(x86_code),
			NULL, 0, NULL, 0, 0);
	close(fd);

	unlink(path);

	return ret ? TEST_FAIL : 0;
#else
	return TEST_SKIP;
#endif
}

static int test__jit_write_elf_dwarf(struct test_suite *test __maybe_unused,
				     int subtest __maybe_unused)
{
#if defined(HAVE_JITDUMP) && defined(HAVE_LIBDW_SUPPORT) && defined(HAVE_LIBLLVM_SUPPORT)
	const uint64_t load_addr = 0x12340000;
	static const char filename[] = "jit.c";
	unsigned char code[16] = { 0 };
	unsigned char debug[2 * (sizeof(struct debug_entry) + sizeof(filename))];
	struct debug_entry *entry = (struct debug_entry *)debug;
	char path[] = TEMPL;
	char *file = NULL;
	unsigned int line = 0;
	int fd, ret = TEST_FAIL;

	/* The second row terminates the first row's source-line range. */
	for (int i = 0; i < 2; i++) {
		put_unaligned(load_addr + i * 8, &entry->addr);
		put_unaligned(42 + i, &entry->lineno);
		put_unaligned(0, &entry->discrim);
		memcpy(entry + 1, filename, sizeof(filename));
		entry = debug_entry_next(entry);
	}

	fd = mkstemp(path);
	if (fd < 0) {
		perror("mkstemp failed");
		return TEST_FAIL;
	}

	if (jit_write_elf(fd, load_addr, "main", code, sizeof(code),
			  debug, 2, NULL, 0, 0))
		goto out;

	/* LLVM must find the CU from the ELF address before reading its lines. */
	if (llvm__addr2line(path, GEN_ELF_TEXT_OFFSET + 4, &file, &line,
			    NULL, false, NULL, NULL) <= 0) {
		pr_debug("LLVM could not resolve the JIT source line\n");
		goto out;
	}
	if (!file || strcmp(file, filename) || line != 42) {
		pr_debug("Unexpected JIT source line: %s:%u\n", file ?: "??", line);
		goto out;
	}
	ret = TEST_OK;
out:
	free(file);
	close(fd);
	unlink(path);
	return ret;
#else
	return TEST_SKIP;
#endif
}

static struct test_case tests__jit_write_elf[] = {
	TEST_CASE("Write JIT ELF", jit_write_elf),
	TEST_CASE_REASON("Resolve JIT ELF source line with LLVM", jit_write_elf_dwarf,
			 "requires JIT dump, libdw and LLVM support"),
	{ .name = NULL, }
};

struct test_suite suite__jit_write_elf = {
	.desc = "Test jit_write_elf",
	.test_cases = tests__jit_write_elf,
};
