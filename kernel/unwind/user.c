// SPDX-License-Identifier: GPL-2.0
/*
 * Generic interfaces for unwinding user space.
 */
#include <linux/kernel.h>
#include <linux/limits.h>
#include <linux/overflow.h>
#include <linux/sched.h>
#include <linux/sched/task_stack.h>
#include <linux/unwind_user.h>
#include <linux/uaccess.h>

#define for_each_user_frame(state) \
	for (unwind_user_start(state); !(state)->done; unwind_user_next(state))

/**
 * add_user_off() - Add a signed byte offset to a user address without wrapping
 * @base: Base user virtual address.
 * @off: Signed 32-bit byte offset to add to @base.
 * @ws: User word size in bytes (4 or 8); 4-byte tasks on 64-bit kernels
 *      reject results above U32_MAX.
 * @out: Output validated user virtual address.
 *
 * The 4-byte checks here and in get_user_word() depend on CONFIG_64BIT rather
 * than CONFIG_COMPAT: on x86-64 a 64-bit task can switch to the 32-bit user
 * code segment even with CONFIG_COMPAT=n, in which case
 * unwind_user_word_size() reports 4.
 *
 * Return: true if @base + @off is in range without unsigned overflow/underflow,
 * or false otherwise.
 */
static inline bool add_user_off(unsigned long base, s32 off, unsigned int ws,
				unsigned long *out)
{
	unsigned long res;

	if (off >= 0) {
		if (check_add_overflow(base, (unsigned long)off, &res))
			return false;
	} else {
		unsigned long mag = (unsigned long)(-(s64)off);

		if (base < mag)
			return false;
		res = base - mag;
	}

#ifdef CONFIG_64BIT
	if (ws == sizeof(u32) && res > U32_MAX)
		return false;
#endif

	*out = res;
	return true;
}

/**
 * get_user_word() - Read one native or compat word from user memory
 * @word: Output zero-extended word value.
 * @base: Base user virtual address.
 * @off: Signed byte offset added to @base via add_user_off().
 * @ws: User word size in bytes (4 or 8).
 *
 * Return: 0 on success, or -EFAULT if the address overflows or faults.
 */
static inline int
get_user_word(unsigned long *word, unsigned long base, s32 off, unsigned int ws)
{
	unsigned long addr;

	if (!add_user_off(base, off, ws, &addr))
		return -EFAULT;

#ifdef CONFIG_64BIT
	if (ws == sizeof(u32)) {
		u32 data;
		int ret;

		if (addr > U32_MAX - (sizeof(u32) - 1))
			return -EFAULT;
		ret = get_user(data, (u32 __user *)addr);

		*word = data;
		return ret;
	}
#endif
	return get_user(*word, (unsigned long __user *)addr);
}

/**
 * unwind_user_read_reg() - Load a saved user register according to @rule
 * @state: Current user-space unwind state.
 * @rule: Offset-based recovery rule (%UNWIND_USER_REG_OFFSET,
 *        %UNWIND_USER_REG_FP_OFFSET, or %UNWIND_USER_REG_SP_OFFSET).
 * @cfa: Computed Canonical Frame Address for the current frame.
 * @off: Signed byte offset from the selected base (@cfa, FP, or SP).
 * @val: Output recovered register value.
 *
 * Return: 0 on success, or -EINVAL if @rule is invalid, SP is unavailable, or
 * the user stack read faults.
 */
static int unwind_user_read_reg(const struct unwind_user_state *state, u8 rule,
				unsigned long cfa, s32 off, unsigned long *val)
{
	unsigned long base;

	switch (rule) {
	case UNWIND_USER_REG_OFFSET:
		base = cfa;
		break;
	case UNWIND_USER_REG_FP_OFFSET:
		base = state->fp;
		break;
	case UNWIND_USER_REG_SP_OFFSET:
		if (!state->sp_valid)
			return -EINVAL;
		base = state->sp;
		break;
	default:
		return -EINVAL;
	}

	return get_user_word(val, base, off, state->ws) ? -EINVAL : 0;
}

/**
 * unwind_user_next_common() - Apply a frame rule to step @state to its caller
 * @state: Current user-space unwind state updated in place on success.
 * @frame: Evaluated CFA, SP, FP, and RA recovery rules (from CFI or FP).
 * @signal: True if this frame is a signal trampoline (relaxes SP monotonicity
 *          and alignment checks for alternate signal stacks).
 *
 * Computes the CFA, recovers caller SP, RA (stripping PAC when indicated), and
 * FP, validates stack progress and alignment, and clears single-frame flags
 * such as @state->topmost and @state->ra_valid.
 *
 * Return: 0 on success, -ENOENT if RA is zero or %UNWIND_USER_REG_UNDEFINED
 * (marking @state->done), or -EINVAL if the frame rule or stack read fails.
 */
static int unwind_user_next_common(struct unwind_user_state *state,
				   const struct unwind_user_frame *frame,
				   bool signal)
{
	unsigned long cfa, sp, fp, ra;

	if (signal && state->nr_signals >= UNWIND_USER_MAX_SIGNALS)
		return -EINVAL;

	/* Get the Canonical Frame Address (CFA) */
	switch (frame->cfa_rule) {
	case UNWIND_USER_CFA_SP:
		if (!state->sp_valid ||
		    !add_user_off(state->sp, frame->cfa_off, state->ws, &cfa))
			return -EINVAL;
		break;
	case UNWIND_USER_CFA_FP:
		if ((!signal && state->fp < state->sp) ||
		    !add_user_off(state->fp, frame->cfa_off, state->ws, &cfa))
			return -EINVAL;
		break;
	case UNWIND_USER_CFA_SP_INDIRECT:
		if (!state->sp_valid ||
		    get_user_word(&cfa, state->sp, frame->cfa_off, state->ws) ||
		    !add_user_off(cfa, frame->cfa_deref_off, state->ws, &cfa))
			return -EINVAL;
		break;
	case UNWIND_USER_CFA_FP_INDIRECT:
		if ((!signal && state->fp < state->sp) ||
		    get_user_word(&cfa, state->fp, frame->cfa_off, state->ws) ||
		    !add_user_off(cfa, frame->cfa_deref_off, state->ws, &cfa))
			return -EINVAL;
		break;
	case UNWIND_USER_CFA_REGISTER: {
		unsigned long reg;

		if (!state->regs_valid ||
		    unwind_user_get_reg(state, &reg, frame->cfa_reg) ||
		    !add_user_off(reg, frame->cfa_off, state->ws, &cfa))
			return -EINVAL;
		break;
	}
	default:
		return -EINVAL;
	}

	/* Make sure that the CFA is word aligned */
	if (!signal && (cfa & (state->ws - 1)))
		return -EINVAL;

	/* Get the caller Stack Pointer (SP) */
	switch (frame->sp_rule) {
	case UNWIND_USER_REG_SAME:
		sp = cfa;
		break;
	case UNWIND_USER_REG_VAL_OFFSET:
		if (!add_user_off(cfa, frame->sp_off, state->ws, &sp))
			return -EINVAL;
		break;
	case UNWIND_USER_REG_REGISTER:
		if (!state->regs_valid ||
		    unwind_user_get_reg(state, &sp, frame->sp_reg))
			return -EINVAL;
		break;
	default:
		if (unwind_user_read_reg(state, frame->sp_rule, cfa,
					 frame->sp_off, &sp))
			return -EINVAL;
		break;
	}

	/*
	 * Make sure that stack is not going in wrong direction. The SP may be
	 * unchanged if the frame has not allocated its stack frame yet (or has
	 * already deallocated it), i.e. in the prologue or epilogue of the
	 * topmost frame or of a frame interrupted by a signal, where ra_valid
	 * is set.
	 */
	if (!signal && (state->ra_valid ? sp < state->sp : sp <= state->sp))
		return -EINVAL;

	/* Make sure that the stack pointer is word aligned */
	if (!signal && (sp & (state->ws - 1)))
		return -EINVAL;

	/* Get the Return Address (RA) */
	switch (frame->ra_rule) {
	case UNWIND_USER_REG_SAME:
		if (!state->ra_valid)
			return -EINVAL;
		ra = state->ra;
		break;
	case UNWIND_USER_REG_REGISTER:
		if (!state->regs_valid ||
		    unwind_user_get_reg(state, &ra, frame->ra_reg))
			return -EINVAL;
		break;
	case UNWIND_USER_REG_UNDEFINED:
		state->done = true;
		return -ENOENT;
	default:
		if (unwind_user_read_reg(state, frame->ra_rule, cfa,
					 frame->ra_off, &ra))
			return -EINVAL;
		break;
	}

	ra = unwind_user_strip_pac(ra, frame->ra_signed);
	if (!ra) {
		state->done = true;
		return -ENOENT;
	}

	/* Get the Frame Pointer (FP) */
	switch (frame->fp_rule) {
	case UNWIND_USER_REG_SAME:
		fp = state->fp;
		break;
	case UNWIND_USER_REG_REGISTER:
		if (!state->regs_valid ||
		    unwind_user_get_reg(state, &fp, frame->fp_reg))
			fp = 0;
		break;
	case UNWIND_USER_REG_UNDEFINED:
		fp = 0;
		break;
	default:
		if (unwind_user_read_reg(state, frame->fp_rule, cfa,
					 frame->fp_off, &fp))
			return -EINVAL;
		break;
	}

	state->ip = ra;
	state->sp = sp;
	state->fp = fp;
	if (signal)
		state->nr_signals++;
	state->signal = signal;
	state->ra_valid = false;
	state->regs_valid = false;
	state->topmost = false;
	return 0;
}

static int unwind_user_next_fp(struct unwind_user_state *state)
{
	struct pt_regs *regs = task_pt_regs(current);
	int ret;

	if (state->topmost && unwind_user_at_function_start(regs)) {
		const struct unwind_user_frame fp_entry_frame = {
			ARCH_INIT_USER_FP_ENTRY_FRAME(state->ws)
		};

		ret = unwind_user_next_common(state, &fp_entry_frame,
					      /*signal=*/false);
		if (!ret)
			state->sp_valid = true;
		return ret;
	}

	const struct unwind_user_frame fp_frame = {
		ARCH_INIT_USER_FP_FRAME(state->ws)
	};

	ret = unwind_user_next_common(state, &fp_frame, /*signal=*/false);
	if (!ret)
		state->sp_valid = unwind_user_fp_sets_sp();
	return ret;
}

static int unwind_user_next(struct unwind_user_state *state)
{
	unsigned long iter_mask = state->available_types;
	unsigned int bit;

	if (state->done)
		return -EINVAL;

	if (state->nr_signals < UNWIND_USER_MAX_SIGNALS &&
	    unwind_user_sigreturn(state)) {
		state->sp_valid = true;
		state->nr_signals++;
		return 0;
	}
	if (state->done) {
		state->current_type = UNWIND_USER_TYPE_NONE;
		return -EINVAL;
	}

	for_each_set_bit(bit, &iter_mask, NR_UNWIND_USER_TYPE_BITS) {
		enum unwind_user_type type = BIT(bit);

		state->current_type = type;
		switch (type) {
		case UNWIND_USER_TYPE_CFI: {
			struct unwind_user_frame frame;
			bool signal = false;

			if (!unwind_user_next_cfi(state, &frame, &signal) &&
			    !unwind_user_next_common(state, &frame, signal)) {
				state->sp_valid = true;
				return 0;
			}
			if (state->done)
				break;
			continue;
		}
		case UNWIND_USER_TYPE_FP:
			if (!unwind_user_next_fp(state))
				return 0;
			continue;
		default:
			WARN_ONCE(1, "Undefined unwind bit %d", bit);
			break;
		}
		break;
	}

	/* No successful unwind method. */
	state->current_type = UNWIND_USER_TYPE_NONE;
	state->done = true;
	return -EINVAL;
}

static int unwind_user_start(struct unwind_user_state *state)
{
	struct pt_regs *regs = task_pt_regs(current);

	memset(state, 0, sizeof(*state));

	if ((current->flags & PF_KTHREAD) || !user_mode(regs)) {
		state->done = true;
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_HAVE_UNWIND_USER_CFI))
		state->available_types |= UNWIND_USER_TYPE_CFI;
	if (IS_ENABLED(CONFIG_HAVE_UNWIND_USER_FP))
		state->available_types |= UNWIND_USER_TYPE_FP;

	state->ip = instruction_pointer(regs);
	state->ws = unwind_user_word_size(regs);
	if (!state->ws) {
		state->done = true;
		return -EINVAL;
	}
	unwind_user_init_regs(state, regs);
	state->topmost = true;

	return 0;
}

/**
 * unwind_user() - Capture a user-space stack trace for the current task
 * @trace: Output stack trace descriptor with caller-allocated @trace->entries.
 * @max_entries: Maximum number of instruction pointers to store in @trace.
 *
 * Must be called in sleepable task context (e.g. syscall return / task_work
 * deferred unwinding) because user stack and ELF .eh_frame_hdr reads may fault.
 *
 * Return: 0 on success (including 0 entries for kernel threads), or -EINVAL if
 * @max_entries is 0.
 */
int unwind_user(struct unwind_stacktrace *trace, unsigned int max_entries)
{
	struct unwind_user_state state;

	trace->nr = 0;

	if (!max_entries)
		return -EINVAL;

	if (current->flags & PF_KTHREAD)
		return 0;

	for_each_user_frame(&state) {
		trace->entries[trace->nr++] = state.ip;
		if (trace->nr >= max_entries)
			break;
	}

	return 0;
}
