// SPDX-License-Identifier: GPL-2.0
/*
 * A computed-goto interpreter in the shape of ___bpf_prog_run(): a static
 * table of label addresses, filled with a default and then set per opcode,
 * and dispatched by "goto *jumptable[op]".
 *
 * Every entry is the address of a label inside interp() itself, so the table
 * describes this build of the function rather than holding state the running
 * kernel has accumulated.
 *
 * The patch changes interp() in one of two ways:
 *
 *   - by default it changes the op_div handler, which moves the labels laid
 *     out after it, so the table's contents change too;
 *   - with SAME_SIZE it changes only the value default_label returns, in the
 *     last block, so no label moves and the table is identical in both builds.
 *
 * ANNOTATE puts the tables where the kernel's __annotate_jump_table does with
 * CONFIG_OBJTOOL.  Without it they land in ordinary read-only data, as they
 * do on a kernel built without objtool.
 *
 * runs is an ordinary static local of the same function, which must go on
 * being the running kernel's copy.  other() has a table of its own and the
 * patch does not touch it.
 */

#ifndef MODNAME
#define MODNAME "vmlinux"
#endif

/* klp diff takes the object's module name from .modinfo */
static const char __modinfo[]
	__attribute__((section(".modinfo"), used, aligned(1))) = "\0name=" MODNAME;

#ifdef ANNOTATE
#define __jump_table_sec __attribute__((section(".data.rel.ro.c_jump_table")))
#else
#define __jump_table_sec
#endif

struct insn {
	unsigned char code;
	int imm;
};

enum { OP_ADD = 1, OP_SUB, OP_DIV, OP_EXIT };

long interp(const struct insn *insn, long acc)
{
	static unsigned long runs;
	/*
	 * Filled with a default first, as BPF_INSN_MAP() does, so that every
	 * entry carries a relocation to a label of this function.
	 */
	static const void * const jumptable[256] __jump_table_sec = {
		[0 ... 255] = &&default_label,
		[OP_ADD]  = &&op_add,
		[OP_SUB]  = &&op_sub,
		[OP_DIV]  = &&op_div,
		[OP_EXIT] = &&op_exit,
	};

	runs++;

select_insn:
	goto *jumptable[insn->code];

op_add:
	acc += insn->imm;
	insn++;
	goto select_insn;
op_sub:
	acc -= insn->imm;
	insn++;
	goto select_insn;
op_div:
#if defined(PATCHED) && !defined(SAME_SIZE)
	acc = insn->imm ? acc / insn->imm : 0;
#else
	acc = acc / insn->imm;
#endif
	insn++;
	goto select_insn;
op_exit:
	return acc + runs;
default_label:
	/*
	 * The SAME_SIZE change has to be here, in the last block: an edit to
	 * an earlier handler that looks the same size can still move the labels
	 * after it (Clang laid out "+ 1" and "+ 2" in op_add differently).
	 */
#if defined(PATCHED) && defined(SAME_SIZE)
	return -2;
#else
	return -1;
#endif
}

long other(const unsigned char *op, long acc)
{
	static const void * const table[4] __jump_table_sec = {
		&&o_end, &&o_inc, &&o_dec, &&o_end,
	};

next:
	goto *table[*op++ & 3];
o_inc:
	acc++;
	goto next;
o_dec:
	acc--;
	goto next;
o_end:
	return acc;
}
