// SPDX-License-Identifier: GPL-2.0
/*
 * __bug_table entries whose metadata changes without modifying the owning
 * function's .text instructions.
 *
 * When a patch changes WARN_ON_ONCE() to WARN_ON(), or updates a bug_entry
 * format string or condition string carried in struct bug_entry, the trap
 * instruction in .text stays byte-identical and only the __bug_table entry
 * changes.
 *
 * Layout selectors (applied to both original and patched builds):
 *
 *   (default)       16-byte verbose layout with format + file + line + flags
 *                   and ANNOTATE_DATA_SPECIAL
 *   BUG_NONVERBOSE  8-byte !CONFIG_DEBUG_BUGVERBOSE layout (flags + pad only)
 *   BUG_ENTSIZE     12-byte sh_entsize-framed __bug_table without
 *                   ANNOTATE_DATA_SPECIAL
 *   BUG_ABS64       24-byte !CONFIG_GENERIC_BUG_RELATIVE_POINTERS 64-bit
 *                   absolute pointer layout (.quad bug_addr, file)
 *   BUG_UNSORTED    out-of-order ANNOTATE_DATA_SPECIAL annotations plus a
 *                   leading sparse un-relocated .discard.annotate_data entry
 *
 * Patched-only variants (gated on PATCHED):
 *
 *   BUG_FLAGS       changes only the entry's flags field (WARN_ON_ONCE -> WARN_ON)
 *   BUG_FORMAT      changes only the format string referenced by the entry
 *   BUG_SHIFT       adds an entry, string, and alignment in spacer() to shift
 *                   .text, __bug_table, and .rodata.str offsets ahead of other()
 */

static const char __modinfo[]
	__attribute__((section(".modinfo"), used, aligned(1))) = "\0name=vmlinux";

#if defined(PATCHED) && defined(BUG_FLAGS)
#define TARGET_FLAGS "0x0901"
#else
#define TARGET_FLAGS "0x0903"
#endif

#if defined(PATCHED) && defined(BUG_FORMAT)
#define TARGET_FMT "updated warning format string"
#else
#define TARGET_FMT "old warning format"
#endif

#if defined(BUG_NONVERBOSE)
#define ENTRY_ASM(flags)						\
	"1:	nop\n\t"						\
	".pushsection __bug_table, \"aw\"\n\t"				\
	".balign 4\n\t"							\
	"2:\n\t"							\
	".pushsection .discard.annotate_data, \"M\", @progbits, 8\n\t"	\
	".long 2b - ., 1\n\t"						\
	".popsection\n\t"						\
	".long 1b - .\n\t"						\
	".short " flags "\n\t"						\
	".short 0\n\t"							\
	".popsection\n\t"

#define SPACER_ASM	ENTRY_ASM("0x0903")
#define TARGET_ASM	ENTRY_ASM(TARGET_FLAGS)
#define OTHER_ASM	ENTRY_ASM("0x0903")
#elif defined(BUG_ENTSIZE)
#define ENTRY_ASM(file, line, flags)					\
	"1:	nop\n\t"						\
	".pushsection .rodata.str1.1, \"aMS\", @progbits, 1\n\t"	\
	"3:	.asciz \"" file "\"\n\t"				\
	".popsection\n\t"						\
	".pushsection __bug_table, \"aM\", @progbits, 12\n\t"		\
	".balign 4\n\t"							\
	".long 1b - .\n\t"						\
	".long 3b - .\n\t"						\
	".short " line "\n\t"						\
	".short " flags "\n\t"						\
	".popsection\n\t"

#define SPACER_ASM	ENTRY_ASM("spacer_file_padding.c", "10", "0x0903")
#define TARGET_ASM	ENTRY_ASM("test_bug.c", "42", TARGET_FLAGS)
#define OTHER_ASM	ENTRY_ASM("test_bug.c", "99", "0x0903")
#elif defined(BUG_ABS64)
#define ENTRY_ASM(file, line, flags)					\
	"1:	nop\n\t"						\
	".pushsection .rodata.str1.1, \"aMS\", @progbits, 1\n\t"	\
	"3:	.asciz \"" file "\"\n\t"				\
	".popsection\n\t"						\
	".pushsection __bug_table, \"aw\"\n\t"				\
	".balign 8\n\t"							\
	"2:\n\t"							\
	".pushsection .discard.annotate_data, \"M\", @progbits, 8\n\t"	\
	".long 2b - ., 1\n\t"						\
	".popsection\n\t"						\
	".quad 1b\n\t"							\
	".quad 3b\n\t"							\
	".short " line "\n\t"						\
	".short " flags "\n\t"						\
	".long 0\n\t"							\
	".popsection\n\t"

#define SPACER_ASM	ENTRY_ASM("spacer_file_padding.c", "10", "0x0903")
#define TARGET_ASM	ENTRY_ASM("test_bug.c", "42", TARGET_FLAGS)
#define OTHER_ASM	ENTRY_ASM("test_bug.c", "99", "0x0903")
#else
#define ENTRY_ASM(fmt, file, line, flags)				\
	"1:	nop\n\t"						\
	".pushsection .rodata.str1.1, \"aMS\", @progbits, 1\n\t"	\
	"3:	.asciz \"" fmt "\"\n\t"					\
	"4:	.asciz \"" file "\"\n\t"				\
	".popsection\n\t"						\
	".pushsection __bug_table, \"aw\"\n\t"				\
	".balign 4\n\t"							\
	"2:\n\t"							\
	".pushsection .discard.annotate_data, \"M\", @progbits, 8\n\t"	\
	".long 2b - ., 1\n\t"						\
	".popsection\n\t"						\
	".long 1b - .\n\t"						\
	".long 3b - .\n\t"						\
	".long 4b - .\n\t"						\
	".short " line "\n\t"						\
	".short " flags "\n\t"						\
	".popsection\n\t"

#define SPACER_ASM \
	ENTRY_ASM("spacer format padding string", "spacer_file_padding.c", "10", "0x0903")
#define TARGET_ASM \
	ENTRY_ASM(TARGET_FMT, "test_bug.c", "42", TARGET_FLAGS)
#define OTHER_ASM \
	ENTRY_ASM("other warning format", "test_bug.c", "99", "0x0903")
#endif

#if defined(PATCHED) && defined(BUG_SHIFT)
#define SHIFT_ALIGN	__attribute__((aligned(64)))
__attribute__((noinline)) SHIFT_ALIGN int spacer(int x)
{
	asm volatile(SPACER_ASM);
	return x + 17;
}
#else
#define SHIFT_ALIGN
__attribute__((noinline)) int spacer(int x)
{
	return x + 1;
}
#endif

#ifdef BUG_UNSORTED
__attribute__((noinline)) int target(int x)
{
	/*
	 * Emit an un-owned dummy __bug_table entry (20:, no bug_addr reloc)
	 * followed by target()'s real entry carrying TARGET_FLAGS (21:), with
	 * .discard.annotate_data emitting a leading un-relocated 8-byte record
	 * (type 99, so r_offset != reloc_idx * 8) then 21b before 20b.  If
	 * either r_offset-based type lookup or offset sorting breaks, 21: is
	 * dropped and absorbed into un-owned 20:, leaving target()'s checksum
	 * unchanged.
	 */
	asm volatile("11:	nop\n\t"
		     ".pushsection .rodata.str1.1, \"aMS\", @progbits, 1\n\t"
		     "31:	.asciz \"second entry\"\n\t"
		     "32:	.asciz \"test_bug.c\"\n\t"
		     ".popsection\n\t"
		     ".pushsection __bug_table, \"aw\"\n\t"
		     ".balign 4\n\t"
		     "20:\n\t"
		     ".long 0, 0, 0\n\t"
		     ".short 0, 0\n\t"
		     "21:\n\t"
		     ".long 11b - .\n\t"
		     ".long 31b - .\n\t"
		     ".long 32b - .\n\t"
		     ".short 43\n\t"
		     ".short " TARGET_FLAGS "\n\t"
		     ".popsection\n\t"
		     ".pushsection .discard.annotate_data, \"M\", @progbits, 8\n\t"
		     ".long 0, 99\n\t"
		     ".long 21b - ., 1\n\t"
		     ".long 20b - ., 1\n\t"
		     ".popsection\n\t");
	return x + 2;
}
#else
__attribute__((noinline)) SHIFT_ALIGN int target(int x)
{
	asm volatile(TARGET_ASM);
	return x + 2;
}
#endif

__attribute__((noinline)) SHIFT_ALIGN int other(int x)
{
	asm volatile(OTHER_ASM);
	return x + 3;
}
