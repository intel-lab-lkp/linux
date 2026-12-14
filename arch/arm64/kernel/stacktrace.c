// SPDX-License-Identifier: GPL-2.0-only
/*
 * Stack tracing support
 *
 * Copyright (C) 2012 ARM Ltd.
 */
#include <linux/kernel.h>
#include <linux/efi.h>
#include <linux/export.h>
#include <linux/filter.h>
#include <linux/ftrace.h>
#include <linux/kprobes.h>
#include <linux/sched.h>
#include <linux/sched/debug.h>
#include <linux/sched/task_stack.h>
#include <linux/stacktrace.h>
#include <linux/uaccess.h>
#include <linux/unwind_user.h>

#include <asm/efi.h>
#include <asm/irq.h>
#include <asm/stack_pointer.h>
#include <asm/stacktrace.h>

enum kunwind_source {
	KUNWIND_SOURCE_UNKNOWN,
	KUNWIND_SOURCE_FRAME,
	KUNWIND_SOURCE_CALLER,
	KUNWIND_SOURCE_TASK,
	KUNWIND_SOURCE_REGS_PC,
};

union unwind_flags {
	unsigned long	all;
	struct {
		unsigned long	fgraph : 1,
				kretprobe : 1;
	};
};

/*
 * Kernel unwind state
 *
 * @common:      Common unwind state.
 * @task:        The task being unwound.
 * @graph_idx:   Used by ftrace_graph_ret_addr() for optimized stack unwinding.
 * @kr_cur:      When KRETPROBES is selected, holds the kretprobe instance
 *               associated with the most recently encountered replacement lr
 *               value.
 */
struct kunwind_state {
	struct unwind_state common;
	struct task_struct *task;
	int graph_idx;
#ifdef CONFIG_KRETPROBES
	struct llist_node *kr_cur;
#endif
	enum kunwind_source source;
	union unwind_flags flags;
	struct pt_regs *regs;
};

static __always_inline void
kunwind_init(struct kunwind_state *state,
	     struct task_struct *task)
{
	unwind_init_common(&state->common);
	state->task = task;
	state->source = KUNWIND_SOURCE_UNKNOWN;
	state->flags.all = 0;
	state->regs = NULL;
}

/*
 * Start an unwind from a pt_regs.
 *
 * The unwind will begin at the PC within the regs.
 *
 * The regs must be on a stack currently owned by the calling task.
 */
static __always_inline void
kunwind_init_from_regs(struct kunwind_state *state,
		       struct pt_regs *regs)
{
	kunwind_init(state, current);

	state->regs = regs;
	state->common.fp = regs->regs[29];
	state->common.pc = regs->pc;
	state->source = KUNWIND_SOURCE_REGS_PC;
}

/*
 * Start an unwind from a caller.
 *
 * The unwind will begin at the caller of whichever function this is inlined
 * into.
 *
 * The function which invokes this must be noinline.
 */
static __always_inline void
kunwind_init_from_caller(struct kunwind_state *state)
{
	kunwind_init(state, current);

	state->common.fp = (unsigned long)__builtin_frame_address(1);
	state->common.pc = (unsigned long)__builtin_return_address(0);
	state->source = KUNWIND_SOURCE_CALLER;
}

/*
 * Start an unwind from a blocked task.
 *
 * The unwind will begin at the blocked tasks saved PC (i.e. the caller of
 * cpu_switch_to()).
 *
 * The caller should ensure the task is blocked in cpu_switch_to() for the
 * duration of the unwind, or the unwind will be bogus. It is never valid to
 * call this for the current task.
 */
static __always_inline void
kunwind_init_from_task(struct kunwind_state *state,
		       struct task_struct *task)
{
	kunwind_init(state, task);

	state->common.fp = thread_saved_fp(task);
	state->common.pc = thread_saved_pc(task);
	state->source = KUNWIND_SOURCE_TASK;
}

static __always_inline int
kunwind_recover_return_address(struct kunwind_state *state)
{
#ifdef CONFIG_FUNCTION_GRAPH_TRACER
	if (state->task->ret_stack &&
	    (state->common.pc == (unsigned long)return_to_handler)) {
		unsigned long orig_pc;
		orig_pc = ftrace_graph_ret_addr(state->task, &state->graph_idx,
						state->common.pc,
						(void *)state->common.fp);
		if (state->common.pc == orig_pc) {
			WARN_ON_ONCE(state->task == current);
			return -EINVAL;
		}
		state->common.pc = orig_pc;
		state->flags.fgraph = 1;
	}
#endif /* CONFIG_FUNCTION_GRAPH_TRACER */

#ifdef CONFIG_KRETPROBES
	if (is_kretprobe_trampoline(state->common.pc)) {
		unsigned long orig_pc;
		orig_pc = kretprobe_find_ret_addr(state->task,
						  (void *)state->common.fp,
						  &state->kr_cur);
		if (!orig_pc)
			return -EINVAL;
		state->common.pc = orig_pc;
		state->flags.kretprobe = 1;
	}
#endif /* CONFIG_KRETPROBES */

	return 0;
}

static __always_inline
int kunwind_next_regs_pc(struct kunwind_state *state)
{
	struct stack_info *info;
	unsigned long fp = state->common.fp;
	struct pt_regs *regs;

	regs = container_of((u64 *)fp, struct pt_regs, stackframe.record.fp);

	info = unwind_find_stack(&state->common, (unsigned long)regs, sizeof(*regs));
	if (!info)
		return -EINVAL;

	unwind_consume_stack(&state->common, info, (unsigned long)regs,
			     sizeof(*regs));

	state->regs = regs;
	state->common.pc = regs->pc;
	state->common.fp = regs->regs[29];
	state->regs = NULL;
	state->source = KUNWIND_SOURCE_REGS_PC;
	return 0;
}

static __always_inline int
kunwind_next_frame_record_meta(struct kunwind_state *state)
{
	struct task_struct *tsk = state->task;
	unsigned long fp = state->common.fp;
	struct frame_record_meta *meta;
	struct stack_info *info;

	info = unwind_find_stack(&state->common, fp, sizeof(*meta));
	if (!info)
		return -EINVAL;

	meta = (struct frame_record_meta *)fp;
	switch (READ_ONCE(meta->type)) {
	case FRAME_META_TYPE_FINAL:
		if (meta == &task_pt_regs(tsk)->stackframe)
			return -ENOENT;
		WARN_ON_ONCE(tsk == current);
		return -EINVAL;
	case FRAME_META_TYPE_PT_REGS:
		return kunwind_next_regs_pc(state);
	default:
		WARN_ON_ONCE(tsk == current);
		return -EINVAL;
	}
}

static __always_inline int
kunwind_next_frame_record(struct kunwind_state *state)
{
	unsigned long fp = state->common.fp;
	struct frame_record *record;
	struct stack_info *info;
	unsigned long new_fp, new_pc;

	if (fp & 0x7)
		return -EINVAL;

	info = unwind_find_stack(&state->common, fp, sizeof(*record));
	if (!info)
		return -EINVAL;

	record = (struct frame_record *)fp;
	new_fp = READ_ONCE(record->fp);
	new_pc = READ_ONCE(record->lr);

	if (!new_fp && !new_pc)
		return kunwind_next_frame_record_meta(state);

	unwind_consume_stack(&state->common, info, fp, sizeof(*record));

	state->common.fp = new_fp;
	state->common.pc = new_pc;
	state->source = KUNWIND_SOURCE_FRAME;

	return 0;
}

/*
 * Unwind from one frame record (A) to the next frame record (B).
 *
 * We terminate early if the location of B indicates a malformed chain of frame
 * records (e.g. a cycle), determined based on the location and fp value of A
 * and the location (but not the fp value) of B.
 */
static __always_inline int
kunwind_next(struct kunwind_state *state)
{
	int err;

	state->flags.all = 0;

	switch (state->source) {
	case KUNWIND_SOURCE_FRAME:
	case KUNWIND_SOURCE_CALLER:
	case KUNWIND_SOURCE_TASK:
	case KUNWIND_SOURCE_REGS_PC:
		err = kunwind_next_frame_record(state);
		break;
	default:
		err = -EINVAL;
	}

	if (err)
		return err;

	state->common.pc = ptrauth_strip_kernel_insn_pac(state->common.pc);

	return kunwind_recover_return_address(state);
}

typedef bool (*kunwind_consume_fn)(const struct kunwind_state *state, void *cookie);

static __always_inline int
do_kunwind(struct kunwind_state *state, kunwind_consume_fn consume_state,
	   void *cookie)
{
	int ret;

	ret = kunwind_recover_return_address(state);
	if (ret)
		return ret;

	while (1) {
		if (!consume_state(state, cookie))
			return -EINVAL;
		ret = kunwind_next(state);
		if (ret == -ENOENT)
			return 0;
		if (ret < 0)
			return ret;
	}
}

/*
 * Per-cpu stacks are only accessible when unwinding the current task in a
 * non-preemptible context.
 */
#define STACKINFO_CPU(name)					\
	({							\
		((task == current) && !preemptible())		\
			? stackinfo_get_##name()		\
			: stackinfo_get_unknown();		\
	})

/*
 * SDEI stacks are only accessible when unwinding the current task in an NMI
 * context.
 */
#define STACKINFO_SDEI(name)					\
	({							\
		((task == current) && in_nmi())			\
			? stackinfo_get_sdei_##name()		\
			: stackinfo_get_unknown();		\
	})

#define STACKINFO_EFI						\
	({							\
		((task == current) && current_in_efi())		\
			? stackinfo_get_efi()			\
			: stackinfo_get_unknown();		\
	})

static __always_inline int
kunwind_stack_walk(kunwind_consume_fn consume_state,
		   void *cookie, struct task_struct *task,
		   struct pt_regs *regs)
{
	struct stack_info stacks[] = {
		stackinfo_get_task(task),
		STACKINFO_CPU(irq),
		STACKINFO_CPU(overflow),
#if defined(CONFIG_ARM_SDE_INTERFACE)
		STACKINFO_SDEI(normal),
		STACKINFO_SDEI(critical),
#endif
#ifdef CONFIG_EFI
		STACKINFO_EFI,
#endif
	};
	struct kunwind_state state = {
		.common = {
			.stacks = stacks,
			.nr_stacks = ARRAY_SIZE(stacks),
		},
	};

	if (regs) {
		if (task != current)
			return -EINVAL;
		kunwind_init_from_regs(&state, regs);
	} else if (task == current) {
		kunwind_init_from_caller(&state);
	} else {
		kunwind_init_from_task(&state, task);
	}

	return do_kunwind(&state, consume_state, cookie);
}

struct kunwind_consume_entry_data {
	stack_trace_consume_fn consume_entry;
	void *cookie;
};

static __always_inline bool
arch_kunwind_consume_entry(const struct kunwind_state *state, void *cookie)
{
	struct kunwind_consume_entry_data *data = cookie;
	return data->consume_entry(data->cookie, state->common.pc);
}

noinline noinstr void arch_stack_walk(stack_trace_consume_fn consume_entry,
			      void *cookie, struct task_struct *task,
			      struct pt_regs *regs)
{
	struct kunwind_consume_entry_data data = {
		.consume_entry = consume_entry,
		.cookie = cookie,
	};

	kunwind_stack_walk(arch_kunwind_consume_entry, &data, task, regs);
}

static __always_inline bool
arch_reliable_kunwind_consume_entry(const struct kunwind_state *state, void *cookie)
{
	/*
	 * At an exception boundary we can reliably consume the saved PC. We do
	 * not know whether the LR was live when the exception was taken, and
	 * so we cannot perform the next unwind step reliably.
	 *
	 * All that matters is whether the *entire* unwind is reliable, so give
	 * up as soon as we hit an exception boundary.
	 */
	if (state->source == KUNWIND_SOURCE_REGS_PC)
		return false;

	return arch_kunwind_consume_entry(state, cookie);
}

noinline noinstr int arch_stack_walk_reliable(stack_trace_consume_fn consume_entry,
					      void *cookie,
					      struct task_struct *task)
{
	struct kunwind_consume_entry_data data = {
		.consume_entry = consume_entry,
		.cookie = cookie,
	};

	return kunwind_stack_walk(arch_reliable_kunwind_consume_entry, &data,
				  task, NULL);
}

struct bpf_unwind_consume_entry_data {
	bool (*consume_entry)(void *cookie, u64 ip, u64 sp, u64 fp);
	void *cookie;
};

static bool
arch_bpf_unwind_consume_entry(const struct kunwind_state *state, void *cookie)
{
	struct bpf_unwind_consume_entry_data *data = cookie;

	return data->consume_entry(data->cookie, state->common.pc, 0,
				   state->common.fp);
}

noinline noinstr void arch_bpf_stack_walk(bool (*consume_entry)(void *cookie, u64 ip, u64 sp,
								u64 fp), void *cookie)
{
	struct bpf_unwind_consume_entry_data data = {
		.consume_entry = consume_entry,
		.cookie = cookie,
	};

	kunwind_stack_walk(arch_bpf_unwind_consume_entry, &data, current, NULL);
}

static const char *state_source_string(const struct kunwind_state *state)
{
	switch (state->source) {
	case KUNWIND_SOURCE_FRAME:	return NULL;
	case KUNWIND_SOURCE_CALLER:	return "C";
	case KUNWIND_SOURCE_TASK:	return "T";
	case KUNWIND_SOURCE_REGS_PC:	return "P";
	default:			return "U";
	}
}

static bool dump_backtrace_entry(const struct kunwind_state *state, void *arg)
{
	const char *source = state_source_string(state);
	union unwind_flags flags = state->flags;
	bool has_info = source || flags.all;
	char *loglvl = arg;

	printk("%s %pSb%s%s%s%s%s\n", loglvl,
		(void *)state->common.pc,
		has_info ? " (" : "",
		source ? source : "",
		flags.fgraph ? "F" : "",
		flags.kretprobe ? "K" : "",
		has_info ? ")" : "");

	return true;
}

void dump_backtrace(struct pt_regs *regs, struct task_struct *tsk,
		    const char *loglvl)
{
	pr_debug("%s(regs = %p tsk = %p)\n", __func__, regs, tsk);

	if (regs && user_mode(regs))
		return;

	if (!tsk)
		tsk = current;

	if (!try_get_task_stack(tsk))
		return;

	printk("%sCall trace:\n", loglvl);
	kunwind_stack_walk(dump_backtrace_entry, (void *)loglvl, tsk, regs);

	put_task_stack(tsk);
}

void show_stack(struct task_struct *tsk, unsigned long *sp, const char *loglvl)
{
	dump_backtrace(NULL, tsk, loglvl);
	barrier();
}

/*
 * The struct defined for userspace stack frame in AARCH64 mode.
 */
struct frame_tail {
	struct frame_tail	__user *fp;
	unsigned long		lr;
} __attribute__((packed));

/*
 * Get the return address for a single stackframe and return a pointer to the
 * next frame tail.
 */
static struct frame_tail __user *
unwind_user_frame(struct frame_tail __user *tail, void *cookie,
	       stack_trace_consume_fn consume_entry)
{
	struct frame_tail buftail;
	unsigned long err;
	unsigned long lr;

	/* Also check accessibility of one struct frame_tail beyond */
	if (!access_ok(tail, sizeof(buftail)))
		return NULL;

	pagefault_disable();
	err = __copy_from_user_inatomic(&buftail, tail, sizeof(buftail));
	pagefault_enable();

	if (err)
		return NULL;

	lr = ptrauth_strip_user_insn_pac(buftail.lr);

	if (!consume_entry(cookie, lr))
		return NULL;

	/*
	 * Frame pointers should strictly progress back up the stack
	 * (towards higher addresses).
	 */
	if (tail >= buftail.fp)
		return NULL;

	return buftail.fp;
}

#ifdef CONFIG_COMPAT
/*
 * The registers we're interested in are at the end of the variable
 * length saved register structure. The fp points at the end of this
 * structure so the address of this struct is:
 * (struct compat_frame_tail *)(xxx->fp)-1
 *
 * This code has been adapted from the ARM OProfile support.
 */
struct compat_frame_tail {
	compat_uptr_t	fp; /* a (struct compat_frame_tail *) in compat mode */
	u32		sp;
	u32		lr;
} __attribute__((packed));

static struct compat_frame_tail __user *
unwind_compat_user_frame(struct compat_frame_tail __user *tail, void *cookie,
				stack_trace_consume_fn consume_entry)
{
	struct compat_frame_tail buftail;
	unsigned long err;

	/* Also check accessibility of one struct frame_tail beyond */
	if (!access_ok(tail, sizeof(buftail)))
		return NULL;

	pagefault_disable();
	err = __copy_from_user_inatomic(&buftail, tail, sizeof(buftail));
	pagefault_enable();

	if (err)
		return NULL;

	if (!consume_entry(cookie, buftail.lr))
		return NULL;

	/*
	 * Frame pointers should strictly progress back up the stack
	 * (towards higher addresses).
	 */
	if (tail + 1 >= (struct compat_frame_tail __user *)
			compat_ptr(buftail.fp))
		return NULL;

	return (struct compat_frame_tail __user *)compat_ptr(buftail.fp) - 1;
}
#endif /* CONFIG_COMPAT */


void arch_stack_walk_user(stack_trace_consume_fn consume_entry, void *cookie,
					const struct pt_regs *regs)
{
	if (!consume_entry(cookie, regs->pc))
		return;

	if (!compat_user_mode(regs)) {
		/* AARCH64 mode */
		struct frame_tail __user *tail;

		tail = (struct frame_tail __user *)regs->regs[29];
		while (tail && !((unsigned long)tail & 0x7))
			tail = unwind_user_frame(tail, cookie, consume_entry);
	} else {
#ifdef CONFIG_COMPAT
		/* AARCH32 compat mode */
		struct compat_frame_tail __user *tail;

		tail = (struct compat_frame_tail __user *)regs->compat_fp - 1;
		while (tail && !((unsigned long)tail & 0x3))
			tail = unwind_compat_user_frame(tail, cookie, consume_entry);
#endif
	}
}

#if defined(CONFIG_UNWIND_USER) && defined(CONFIG_HAVE_UNWIND_USER_CFI)
#define A64_INSN_BTI_C		0xd503245fU
#define A64_INSN_AUTIA1716	0xd503219fU
#define A64_INSN_STP_X16_X30	0xa9bf7bf0U
#define A64_INSN_BR_X17		0xd61f0220U

static int arm64_plt_frame_64(struct unwind_user_state *state,
			      unsigned long vma_start, unsigned long vma_end,
			      struct unwind_user_frame *out_frame)
{
	unsigned long before = min_t(unsigned long, (state->ip - vma_start) / 4, 5);
	unsigned long after = min_t(unsigned long, (vma_end - state->ip) / 4, 7);
	unsigned int n = before + after, ip_idx = before, i, k;
	__le32 raw[12];
	u32 insns[12];

	if (!after || n < 4)
		return -ENOENT;

	if (copy_from_user(raw, (const void __user *)(state->ip - before * 4),
			   n * sizeof(raw[0])))
		return -ENOENT;

	for (i = 0; i < n; i++)
		insns[i] = le32_to_cpu(raw[i]);

	for (k = 0; k + 3 < n; k++) {
		unsigned int start, end;
		bool is_plt0;

		/* adrp x16, #page; ldr x17, [x16, #off]; add x16, x16, #off */
		if ((insns[k] & 0x9f00001fU) != 0x90000010U ||
		    (insns[k + 1] & 0xffc003ffU) != 0xf9400211U ||
		    (insns[k + 2] & 0xffc003ffU) != 0x91000210U)
			continue;
		if ((((insns[k + 1] >> 10) & 0xfffU) << 3) !=
		    ((insns[k + 2] >> 10) & 0xfffU))
			continue;

		if (insns[k + 3] == A64_INSN_BR_X17)
			end = k + 3;
		else if (k + 4 < n && insns[k + 3] == A64_INSN_AUTIA1716 &&
			 insns[k + 4] == A64_INSN_BR_X17)
			end = k + 4;
		else
			continue;

		is_plt0 = k > 0 && insns[k - 1] == A64_INSN_STP_X16_X30;
		if (is_plt0)
			start = (k >= 2 && insns[k - 2] == A64_INSN_BTI_C) ?
				k - 2 : k - 1;
		else
			start = (k > 0 && insns[k - 1] == A64_INSN_BTI_C) ?
				k - 1 : k;

		if (ip_idx < start || ip_idx > end)
			continue;

		if (is_plt0 && ip_idx >= k) {
			*out_frame = (struct unwind_user_frame){
				.cfa_rule	= UNWIND_USER_CFA_SP,
				.cfa_off	= 16,
				.sp_rule	= UNWIND_USER_REG_SAME,
				.ra_rule	= UNWIND_USER_REG_OFFSET,
				.ra_off		= -8,
				.fp_rule	= UNWIND_USER_REG_SAME,
			};
		} else {
			*out_frame = (struct unwind_user_frame){
				.cfa_rule	= UNWIND_USER_CFA_SP,
				.cfa_off	= 0,
				.sp_rule	= UNWIND_USER_REG_SAME,
				.ra_rule	= UNWIND_USER_REG_SAME,
				.fp_rule	= UNWIND_USER_REG_SAME,
			};
		}
		return 0;
	}

	return -ENOENT;
}

#ifdef CONFIG_COMPAT
static int arm64_plt_frame_32(struct unwind_user_state *state,
			      unsigned long vma_start, unsigned long vma_end,
			      struct unwind_user_frame *out_frame)
{
	unsigned long before, after;
	unsigned int n, ip_idx, i, k;
	__le32 raw[7];
	u32 insns[7];

	if (state->topmost && compat_thumb_mode(task_pt_regs(current)))
		return -ENOENT;

	before = min_t(unsigned long, (state->ip - vma_start) / 4, 3);
	after = min_t(unsigned long, (vma_end - state->ip) / 4, 4);
	n = before + after;
	ip_idx = before;
	if (!after || n < 3)
		return -ENOENT;

	if (copy_from_user(raw, (const void __user *)(state->ip - before * 4),
			   n * sizeof(raw[0])))
		return -ENOENT;

	for (i = 0; i < n; i++)
		insns[i] = le32_to_cpu(raw[i]);

	/* .plt0: str lr, [sp, #-4]!; add lr, pc, #; add lr, lr, #; ldr pc, [lr, #]! */
	for (k = 0; k + 3 < n; k++) {
		if (ip_idx < k || ip_idx > k + 3)
			continue;
		if (insns[k] != 0xe52de004U ||
		    (insns[k + 1] & 0xfffff000U) != 0xe28fe000U ||
		    (insns[k + 2] & 0xfffff000U) != 0xe28ee000U ||
		    (insns[k + 3] & 0xfffff000U) != 0xe5bef000U)
			continue;

		*out_frame = (struct unwind_user_frame){
			.cfa_rule	= UNWIND_USER_CFA_SP,
			.cfa_off	= ip_idx > k ? 4 : 0,
			.sp_rule	= UNWIND_USER_REG_SAME,
			.ra_rule	= ip_idx > k ? UNWIND_USER_REG_OFFSET :
						       UNWIND_USER_REG_SAME,
			.ra_off		= ip_idx > k ? -4 : 0,
			.fp_rule	= UNWIND_USER_REG_SAME,
		};
		return 0;
	}

	/* .plt: add r12, pc, #; add r12, r12, #; ldr pc, [r12, #]! */
	for (k = 0; k + 2 < n; k++) {
		if (ip_idx < k || ip_idx > k + 2)
			continue;
		if ((insns[k] & 0xfffff000U) != 0xe28fc000U ||
		    (insns[k + 1] & 0xfffff000U) != 0xe28cc000U ||
		    (insns[k + 2] & 0xfffff000U) != 0xe5bcf000U)
			continue;

		*out_frame = (struct unwind_user_frame){
			.cfa_rule	= UNWIND_USER_CFA_SP,
			.cfa_off	= 0,
			.sp_rule	= UNWIND_USER_REG_SAME,
			.ra_rule	= UNWIND_USER_REG_SAME,
			.fp_rule	= UNWIND_USER_REG_SAME,
		};
		return 0;
	}

	return -ENOENT;
}
#else
static int arm64_plt_frame_32(struct unwind_user_state *state,
			      unsigned long vma_start, unsigned long vma_end,
			      struct unwind_user_frame *out_frame)
{
	return -ENOENT;
}
#endif

/**
 * unwind_user_cfi_plt_frame() - Match AArch64/AArch32 PLT stubs lacking CFI
 * @state: Current user unwind state (topmost or signal-interrupted).
 * @vma_start: Start address of the executable ELF VMA containing @state->ip.
 * @vma_end: End address (exclusive) of the executable ELF VMA.
 * @out_frame: Output frame recovery rule for unwind_user_next_common().
 *
 * Recognizes canonical AArch64 .plt0 / .plt stubs (including BTI and PAC-PLT
 * variants) and AArch32 compat ARM .plt0 / .plt stubs emitted without
 * .eh_frame FDEs by linkers such as ld.lld.
 *
 * Return: 0 on match, or -ENOENT if @state->ip is not a recognized PLT stub.
 */
int unwind_user_cfi_plt_frame(struct unwind_user_state *state,
			      unsigned long vma_start, unsigned long vma_end,
			      struct unwind_user_frame *out_frame)
{
	if (!state->sp_valid || state->ip < vma_start ||
	    state->ip >= vma_end || (state->ip & 3))
		return -ENOENT;

	if (state->ws == 8)
		return arm64_plt_frame_64(state, vma_start, vma_end, out_frame);
	if (state->ws == 4)
		return arm64_plt_frame_32(state, vma_start, vma_end, out_frame);

	return -ENOENT;
}
#endif /* CONFIG_UNWIND_USER && CONFIG_HAVE_UNWIND_USER_CFI */
