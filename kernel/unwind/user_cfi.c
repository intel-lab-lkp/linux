// SPDX-License-Identifier: GPL-2.0-only
/*
 * User-space Minimal DWARF CFI unwinding via ELF PT_GNU_EH_FRAME.
 */

#include <linux/elf.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/mmap_lock.h>
#include <linux/overflow.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/uaccess.h>
#include <linux/unwind_deferred_types.h>
#include <linux/unwind_dwarf_cfi.h>
#include <linux/unwind_user.h>

#define USER_CFI_MAX_PHDRS	64U
#define USER_CFI_PHDR_BATCH	8U
#define USER_CFI_MAX_VMA_STEPS	8U

/*
 * Speculative RCU VMA field read validated by mmap_lock_speculate_retry()
 * before any result is consumed; writers hold mmap_write_lock and update
 * mm->mm_lock_seq around all VMA mutations.
 */
#define vma_spec_read(field)	data_race(READ_ONCE(field))

/*
 * Read the ELF header and up to USER_CFI_MAX_PHDRS program headers in batches
 * of USER_CFI_PHDR_BATCH, stopping once both the executable PT_LOAD covering
 * (@vma_start, @vma_off) and PT_GNU_EH_FRAME are found. Computing the load
 * bias from the executable PT_LOAD handles linkers such as ld.lld (and 64 KiB
 * MAXPAGESIZE ELFs) where both the RO and RX PT_LOAD segments have
 * vm_pgoff == 0. Must be called without holding mmap_lock.
 */
#define DEFINE_PARSE_USER_ELF_EH_HDR(bits)				\
static noinline int							\
parse_user_elf##bits##_eh_hdr(unsigned long elf_base,			\
			      unsigned long vma_start,			\
			      u64 vma_off,				\
			      unsigned long *hdr_uaddr,			\
			      size_t *hdr_size)				\
{									\
	struct elf##bits##_hdr ehdr;					\
	struct elf##bits##_phdr phdrs[USER_CFI_PHDR_BATCH];		\
	unsigned long phoff_uaddr;					\
	u##bits load_bias = 0, eh_vaddr = 0, eh_memsz = 0;		\
	u##bits off;							\
	bool have_load = false, have_eh = false;			\
	unsigned int i = 0;						\
									\
	if ((u64)(u##bits)vma_off != vma_off)				\
		return -ENOENT;						\
	off = vma_off;							\
									\
	if (copy_from_user(&ehdr, (const void __user *)elf_base,	\
			   sizeof(ehdr)))				\
		return -EFAULT;						\
									\
	if (memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 ||		\
	    ehdr.e_ident[EI_CLASS] != ELFCLASS##bits ||			\
	    ehdr.e_phentsize != sizeof(phdrs[0]) ||			\
	    !ehdr.e_phnum || ehdr.e_phnum > USER_CFI_MAX_PHDRS)		\
		return -EINVAL;						\
									\
	if (check_add_overflow(elf_base, (unsigned long)ehdr.e_phoff,	\
			       &phoff_uaddr))				\
		return -EINVAL;						\
									\
	while (i < ehdr.e_phnum && !(have_load && have_eh)) {		\
		unsigned int batch = min_t(unsigned int,		\
					   ehdr.e_phnum - i,		\
					   USER_CFI_PHDR_BATCH);	\
		unsigned long p_addr;					\
		unsigned int j;						\
									\
		if (check_add_overflow(phoff_uaddr,			\
				       (unsigned long)i * sizeof(phdrs[0]), \
				       &p_addr))			\
			return -EINVAL;					\
									\
		if (copy_from_user(phdrs, (const void __user *)p_addr,	\
				   (size_t)batch * sizeof(phdrs[0])))	\
			return -EFAULT;					\
									\
		for (j = 0; j < batch; j++) {				\
			if (phdrs[j].p_type == PT_LOAD && !have_load &&	\
			    (phdrs[j].p_flags & PF_X) &&		\
			    phdrs[j].p_filesz) {			\
				u##bits p_off_pg = ALIGN_DOWN(		\
					phdrs[j].p_offset,		\
					(u##bits)PAGE_SIZE);		\
				u##bits p_va_pg = ALIGN_DOWN(		\
					phdrs[j].p_vaddr,		\
					(u##bits)PAGE_SIZE);		\
				u##bits p_off_end, seg_va;		\
									\
				if (off >= p_off_pg &&			\
				    !check_add_overflow(		\
					phdrs[j].p_offset,		\
					phdrs[j].p_filesz,		\
					&p_off_end) &&			\
				    off < p_off_end &&			\
				    !check_add_overflow(		\
					p_va_pg, off - p_off_pg,	\
					&seg_va)) {			\
					load_bias =			\
						(u##bits)vma_start -	\
						seg_va;			\
					have_load = true;		\
				}					\
			} else if (phdrs[j].p_type == PT_GNU_EH_FRAME) { \
				eh_vaddr = phdrs[j].p_vaddr;		\
				eh_memsz = phdrs[j].p_memsz;		\
				have_eh = true;				\
			}						\
			if (have_load && have_eh)			\
				break;					\
		}							\
		i += batch;						\
	}								\
									\
	if (!have_load || !have_eh || !eh_memsz)			\
		return -ENOENT;						\
									\
	*hdr_uaddr = (u##bits)(load_bias + eh_vaddr);			\
	*hdr_size = (size_t)eh_memsz;					\
	return 0;							\
}

#ifdef CONFIG_64BIT
DEFINE_PARSE_USER_ELF_EH_HDR(64)
#else
static inline int parse_user_elf64_eh_hdr(unsigned long elf_base,
					  unsigned long vma_start,
					  u64 vma_off,
					  unsigned long *hdr_uaddr,
					  size_t *hdr_size)
{
	return -EINVAL;
}
#endif
DEFINE_PARSE_USER_ELF_EH_HDR(32)

/**
 * lookup_vma_elf_base() - Find the executable VMA and ELF base mapping for @ip
 * @mm: Target task's memory descriptor.
 * @ip: User instruction pointer to look up.
 * @vma_start: Output start address of the executable VMA containing @ip.
 * @vma_end: Output end address (exclusive) of the executable VMA containing @ip.
 * @vma_off: Output byte file offset of @vma_start within its backing file.
 * @elf_base: Output user virtual address of the vm_pgoff == 0 ELF header
 *            mapping (walking up to %USER_CFI_MAX_VMA_STEPS preceding same-file
 *            VMAs for -z separate-code binaries, or @vma_start for [vdso]).
 *
 * Performs a single maple-tree walk using vma_spec_read(). Anonymous
 * PROT_NONE VMAs between the ELF header mapping and @ip's VMA are skipped:
 * dynamic linkers such as Android's Bionic reserve the whole image with an
 * anonymous PROT_NONE mapping before mapping each PT_LOAD over it, leaving
 * such guard gaps between segments of 64 KiB MAXPAGESIZE binaries. Caller
 * must hold mmap_read_lock(@mm) or an RCU read lock validated via
 * mmap_lock_speculate_try_begin() / mmap_lock_speculate_retry().
 *
 * Return: true if both the executable VMA and its ELF base mapping were found,
 * or false otherwise (note: @vma_start and @vma_end may still be populated for
 * anonymous RX JIT mappings so callers can negatively cache the VMA).
 */
static bool lookup_vma_elf_base(struct mm_struct *mm, unsigned long ip,
				unsigned long *vma_start,
				unsigned long *vma_end,
				u64 *vma_off,
				unsigned long *elf_base)
{
	VMA_ITERATOR(vmi, mm, ip);
	struct vm_area_struct *vma, *prev;
	const struct vm_operations_struct *ops;
	struct file *target_file;
	unsigned long start, end, pgoff, base = 0;
	vm_flags_t flags;
	unsigned int steps = 0;
	bool found = false;

	vma = mas_walk(&vmi.mas);
	if (!vma)
		return false;

	flags = vma_spec_read(vma->vm_flags);
	if (!(flags & VM_EXEC))
		return false;

	start = vma_spec_read(vma->vm_start);
	end = vma_spec_read(vma->vm_end);
	if (ip < start || ip >= end)
		return false;

	*vma_start = start;
	*vma_end = end;

	ops = vma_spec_read(vma->vm_ops);
	if (!ops)
		return false;

	target_file = vma_spec_read(vma->vm_file);
	pgoff = vma_spec_read(vma->vm_pgoff);
	*vma_off = (u64)pgoff << PAGE_SHIFT;
	if (!target_file) {
		if (pgoff == 0) {
			/* Special mappings such as [vdso] */
			*elf_base = start;
			return true;
		}
		return false;
	}

	if (pgoff == 0 && (flags & VM_READ)) {
		base = start;
		found = true;
	}

	while (steps++ < USER_CFI_MAX_VMA_STEPS &&
	       (prev = vma_prev(&vmi)) != NULL) {
		struct file *prev_file = vma_spec_read(prev->vm_file);
		vm_flags_t prev_flags = vma_spec_read(prev->vm_flags);

		/* Skip anonymous PROT_NONE reservation gaps (see above). */
		if (!prev_file &&
		    !(prev_flags & (VM_READ | VM_WRITE | VM_EXEC)))
			continue;
		if (!vma_spec_read(prev->vm_ops) || prev_file != target_file)
			break;
		if (vma_spec_read(prev->vm_pgoff) == 0 &&
		    (prev_flags & VM_READ)) {
			*elf_base = vma_spec_read(prev->vm_start);
			return true;
		}
	}

	if (found) {
		*elf_base = base;
		return true;
	}

	return false;
}

/**
 * lookup_vma_elf_base_speculative() - Locklessly resolve VMA and ELF base
 * @mm: Target task's memory descriptor.
 * @ip: User instruction pointer to look up.
 * @vma_start: Output start address of the executable VMA containing @ip.
 * @vma_end: Output end address (exclusive) of the executable VMA containing @ip.
 * @vma_off: Output byte file offset of @vma_start.
 * @elf_base: Output user virtual address of the ELF header mapping.
 * @found_base: Output flag indicating whether @elf_base was located.
 * @out_seq: Output mm_lock_seq snapshot validated across the lookup.
 *
 * Wraps lookup_vma_elf_base() in an RCU read-side critical section guarded by
 * mmap_lock_speculate_try_begin() / mmap_lock_speculate_retry(), avoiding
 * mmap_read_lock() contention in the common uncontended case.
 *
 * Return: 0 if the speculative lookup was consistent, or -EAGAIN if a
 * concurrent mmap writer modified @mm and the caller should take mmap_lock.
 */
static int lookup_vma_elf_base_speculative(struct mm_struct *mm,
					   unsigned long ip,
					   unsigned long *vma_start,
					   unsigned long *vma_end,
					   u64 *vma_off,
					   unsigned long *elf_base,
					   bool *found_base,
					   unsigned int *out_seq)
{
	unsigned long start = 0, end = 0, base = 0;
	u64 off = 0;
	unsigned int seq;
	bool found;

	guard(rcu)();

	if (!mmap_lock_speculate_try_begin(mm, &seq))
		return -EAGAIN;

	found = lookup_vma_elf_base(mm, ip, &start, &end, &off, &base);
	if (mmap_lock_speculate_retry(mm, seq))
		return -EAGAIN;

	*vma_start = start;
	*vma_end = end;
	*vma_off = off;
	*elf_base = base;
	*found_base = found;
	*out_seq = seq;
	return 0;
}

/**
 * cfi_cache_reset() - Invalidate and rebind a task's per-VMA CFI header cache
 * @cache: Per-task CFI header cache table to clear.
 * @mm: Memory descriptor the cleared cache is bound to (or NULL if invalid).
 * @exec_id: Task self_exec_id to detect execve() address-space replacements.
 * @seq: mm_lock_seq snapshot at which the cache epoch begins.
 * @ws: User word size in bytes (4 or 8) matching @state->ws.
 */
static void cfi_cache_reset(struct unwind_user_cfi_table *cache,
			    struct mm_struct *mm, u64 exec_id,
			    unsigned int seq, u8 ws)
{
	memset(cache->entries, 0, sizeof(cache->entries));
	cache->mm = mm;
	cache->exec_id = exec_id;
	cache->mm_seq = seq;
	cache->next = 0;
	cache->referenced = 0;
	cache->ws = ws;
}

/**
 * cfi_cache_victim() - Choose a cache slot to replace using second chance
 * @cache: Per-task CFI header cache table.
 *
 * Advances the @cache->next clock hand, clearing and skipping slots whose
 * @cache->referenced bit was set by a hit since the hand last passed, so hot
 * mappings (the main binary, libc, [vdso]) survive tasks that unwind through
 * more than %UNWIND_USER_CFI_CACHE_SIZE executable VMAs. Unused slots never
 * have their bit set, so while the cache fills slots are used in order and
 * the lookup loop in find_user_eh_frame_hdr() may stop at the first unused
 * slot. Terminates within %UNWIND_USER_CFI_CACHE_SIZE + 1 steps.
 *
 * Return: Index of the slot to overwrite.
 */
static unsigned int cfi_cache_victim(struct unwind_user_cfi_table *cache)
{
	BUILD_BUG_ON(UNWIND_USER_CFI_CACHE_SIZE >
		     BITS_PER_TYPE(cache->referenced));

	for (;;) {
		unsigned int slot = cache->next++ % UNWIND_USER_CFI_CACHE_SIZE;

		if (!(cache->referenced & BIT(slot)))
			return slot;
		cache->referenced &= ~BIT(slot);
	}
}

/**
 * find_user_eh_frame_hdr() - Resolve and cache the .eh_frame_hdr table for @ip
 * @state: Current user-space unwind state (provides word size @state->ws).
 * @ip: User instruction pointer whose containing ELF mapping is queried.
 * @out_hdr: Output validated &struct dwarf_cfi_user_hdr search descriptor.
 * @out_vma_start: Output start address of the executable VMA containing @ip.
 * @out_vma_end: Output end address (exclusive) of the executable VMA.
 *
 * Checks the per-task mm_lock_seq-validated CFI cache first (supporting both
 * positive ELF hits and negative hits for anonymous RX JIT VMAs), falls back
 * to lockless speculative RCU VMA lookup, and takes mmap_read_lock_killable()
 * only under concurrent mmap writers. Parses ELF program headers and the
 * .eh_frame_hdr prefix outside mmap_lock because user reads may fault.
 *
 * The cache is validated as a whole against mm->mm_lock_seq, so any VMA
 * change in the address space (including unrelated brk(), anonymous
 * mmap()/munmap() or mprotect()) empties it. This is a deliberate trade-off:
 * it needs no extra state in &struct mm_struct and no per-entry revalidation
 * (a cached range could otherwise be silently remapped to another file at
 * the same address), at the cost of re-parsing the ELF and .eh_frame_hdr
 * headers of the mappings a task unwinds through after such changes.
 *
 * Return: 0 on success, -ENOENT if @ip has no valid PT_GNU_EH_FRAME, -EINTR
 * if killed while waiting for mmap_lock, -EFAULT on fault, or -EINVAL.
 */
static int find_user_eh_frame_hdr(struct unwind_user_state *state,
				  unsigned long ip,
				  struct dwarf_cfi_user_hdr *out_hdr,
				  unsigned long *out_vma_start,
				  unsigned long *out_vma_end)
{
	struct mm_struct *mm = current->mm;
	struct unwind_user_cfi_table *cache =
		current->unwind_info.cache ?
		&current->unwind_info.cache->cfi_cache : NULL;
	u64 exec_id = current->self_exec_id, vma_off = 0;
	unsigned long vma_start = 0, vma_end = 0, elf_base = 0;
	unsigned long hdr_uaddr = 0;
	size_t hdr_size = 0;
	struct dwarf_cfi_user_hdr parsed_hdr = {};
	unsigned int i, seq = 0;
	bool found_base = false, seq_valid;
	int err;

	if (!mm)
		return -EINVAL;

	seq_valid = mmap_lock_speculate_try_begin(mm, &seq);
	if (cache) {
		if (!seq_valid) {
			cfi_cache_reset(cache, /*mm=*/NULL, 0, 0, 0);
		} else if (cache->mm != mm || cache->exec_id != exec_id ||
			   cache->mm_seq != seq || cache->ws != state->ws) {
			cfi_cache_reset(cache, mm, exec_id, seq, state->ws);
		} else {
			for (i = 0; i < ARRAY_SIZE(cache->entries); i++) {
				const struct unwind_user_cfi_cache *c =
					&cache->entries[i];

				if (!c->vma_end)
					break;
				if (ip >= c->vma_start && ip < c->vma_end) {
					cache->referenced |= BIT(i);
					if (!c->hdr.hdr_uaddr)
						return -ENOENT;
					*out_hdr = c->hdr;
					*out_vma_start = c->vma_start;
					*out_vma_end = c->vma_end;
					return 0;
				}
			}
		}
	}

	err = lookup_vma_elf_base_speculative(mm, ip, &vma_start, &vma_end,
					      &vma_off, &elf_base, &found_base,
					      &seq);
	if (err) {
		if (mmap_read_lock_killable(mm))
			return -EINTR;

		seq_valid = mmap_lock_speculate_try_begin(mm, &seq);
		found_base = lookup_vma_elf_base(mm, ip, &vma_start, &vma_end,
						 &vma_off, &elf_base);
		mmap_read_unlock(mm);
	} else {
		seq_valid = true;
	}

	if (!vma_end)
		return -ENOENT;

	if (!found_base) {
		err = -ENOENT;
		goto update_cache;
	}

	if (IS_ENABLED(CONFIG_64BIT) && state->ws == 8)
		err = parse_user_elf64_eh_hdr(elf_base, vma_start, vma_off,
					      &hdr_uaddr, &hdr_size);
	else if (state->ws == 4)
		err = parse_user_elf32_eh_hdr(elf_base, vma_start, vma_off,
					      &hdr_uaddr, &hdr_size);
	else
		return -EINVAL;

	if (!err)
		err = dwarf_cfi_parse_user_eh_frame_hdr(hdr_uaddr, hdr_size,
							state->ws, &parsed_hdr);
	if (err == -EFAULT)
		return err;

update_cache:
	if (cache && seq_valid && !mmap_lock_speculate_retry(mm, seq)) {
		unsigned int slot;

		if (cache->mm != mm || cache->exec_id != exec_id ||
		    cache->mm_seq != seq || cache->ws != state->ws)
			cfi_cache_reset(cache, mm, exec_id, seq, state->ws);

		slot = cfi_cache_victim(cache);
		cache->entries[slot] = (struct unwind_user_cfi_cache){
			.vma_start	= vma_start,
			.vma_end	= vma_end,
			.hdr		= err ? (struct dwarf_cfi_user_hdr){} : parsed_hdr,
		};
	}

	if (err)
		return err;

	*out_hdr = parsed_hdr;
	*out_vma_start = vma_start;
	*out_vma_end = vma_end;
	return 0;
}

/**
 * cfi_to_user_cfa_rule() - Translate a DWARF CFI CFA mode to unwind_user enum
 * @cfa_rule: Value from &enum dwarf_cfi_cfa_rule.
 *
 * Return: Matching &enum unwind_user_cfa_rule value, or
 * %UNWIND_USER_CFA_UNDEFINED for unknown modes.
 */
static enum unwind_user_cfa_rule cfi_to_user_cfa_rule(u8 cfa_rule)
{
	switch (cfa_rule) {
	case DWARF_CFI_CFA_SP:
		return UNWIND_USER_CFA_SP;
	case DWARF_CFI_CFA_FP:
		return UNWIND_USER_CFA_FP;
	case DWARF_CFI_CFA_FP_INDIRECT:
		return UNWIND_USER_CFA_FP_INDIRECT;
	case DWARF_CFI_CFA_SP_INDIRECT:
		return UNWIND_USER_CFA_SP_INDIRECT;
	case DWARF_CFI_CFA_REGISTER:
		return UNWIND_USER_CFA_REGISTER;
	default:
		return UNWIND_USER_CFA_UNDEFINED;
	}
}

/**
 * cfi_to_user_reg_rule() - Translate a DWARF CFI register rule to unwind_user
 * @reg_rule: Value from &enum dwarf_cfi_rule.
 *
 * Return: Matching &enum unwind_user_reg_rule value, or
 * %UNWIND_USER_REG_UNDEFINED for unknown rules.
 */
static enum unwind_user_reg_rule cfi_to_user_reg_rule(u8 reg_rule)
{
	switch (reg_rule) {
	case DWARF_CFI_RULE_SAME:
		return UNWIND_USER_REG_SAME;
	case DWARF_CFI_RULE_OFFSET:
		return UNWIND_USER_REG_OFFSET;
	case DWARF_CFI_RULE_FP_OFFSET:
		return UNWIND_USER_REG_FP_OFFSET;
	case DWARF_CFI_RULE_SP_OFFSET:
		return UNWIND_USER_REG_SP_OFFSET;
	case DWARF_CFI_RULE_VAL_OFFSET:
		return UNWIND_USER_REG_VAL_OFFSET;
	case DWARF_CFI_RULE_REGISTER:
		return UNWIND_USER_REG_REGISTER;
	default:
		return UNWIND_USER_REG_UNDEFINED;
	}
}

/**
 * unwind_user_next_cfi() - Compute the Minimal DWARF CFI frame rule for @state
 * @state: Current user-space unwind state (may set @state->done on bottom).
 * @out_frame: Output frame recovery rule for unwind_user_next_common().
 * @out_signal: Set to true if the evaluated FDE represents a signal frame.
 *
 * Looks up the user binary's parsed PT_GNU_EH_FRAME search table, evaluates
 * the Minimal DWARF CFI bytecode at @state->ip (or @state->ip - 1 for normal
 * call return addresses, preferring a signal trampoline FDE starting exactly
 * at @state->ip, including one in a different VMA when @state->ip starts a
 * page), and translates the resulting
 * &struct dwarf_cfi_row into a &struct unwind_user_frame.
 *
 * Return: 0 on success, -ENOENT if no FDE covers @state->ip or if
 * DW_CFA_undefined marks the bottom of the stack (setting @state->done), or a
 * negative errno (-EINVAL, -EFAULT, -EOVERFLOW, -EINTR) on failure.
 */
int unwind_user_next_cfi(struct unwind_user_state *state,
			 struct unwind_user_frame *out_frame, bool *out_signal)
{
	struct dwarf_cfi_arch arch;
	struct dwarf_cfi_user_hdr hdr;
	struct dwarf_cfi_row row;
	unsigned long lookup_ip, signal_pc, vma_start = 0, vma_end = 0;
	int err;

	if (!unwind_user_cfi_arch(state->ws, &arch))
		return -EINVAL;

	lookup_ip = (state->topmost || state->signal || !state->ip) ?
		    state->ip : state->ip - 1;
	signal_pc = (lookup_ip != state->ip &&
		     state->nr_signals < UNWIND_USER_MAX_SIGNALS) ?
		    state->ip : 0;

	if (signal_pc && ((lookup_ip ^ state->ip) & PAGE_MASK)) {
		/*
		 * state->ip starts a page, so state->ip - 1 may lie in an
		 * unmapped gap or in a different (preceding) VMA whose table
		 * cannot contain a signal trampoline FDE starting at
		 * state->ip. Mirror the preference in
		 * dwarf_cfi_unwind_user_table(): first look up state->ip in its
		 * own VMA and accept the row only if it is an 'S' signal frame,
		 * otherwise fall back to the FDE covering state->ip - 1.
		 */
		err = find_user_eh_frame_hdr(state, state->ip, &hdr,
					     &vma_start, &vma_end);
		if (!err) {
			err = dwarf_cfi_unwind_user_table(&hdr, state->ip,
							  /*signal_pc=*/0,
							  &arch, &row);
			if (!err && row.signal)
				goto have_row;
		}
		if (err == -EINTR)
			return err;
	}

	err = find_user_eh_frame_hdr(state, lookup_ip, &hdr,
				     &vma_start, &vma_end);
	if (!err) {
		err = dwarf_cfi_unwind_user_table(&hdr, lookup_ip, signal_pc,
						  &arch, &row);
		if (err == -ENOENT && (state->topmost || state->signal) &&
		    state->ip >= vma_start && state->ip < vma_end &&
		    !unwind_user_cfi_plt_frame(state, vma_start, vma_end,
					       out_frame)) {
			*out_signal = false;
			return 0;
		}
	}
	if (err)
		return err;

have_row:
	/* Explicit DW_CFA_undefined on RA marks bottom of stack (_start/clone) */
	if (row.ra_rule == DWARF_CFI_RULE_UNDEFINED) {
		state->done = true;
		return -ENOENT;
	}

	/*
	 * Reject unsupported CFA, SP, and RA rules so callers may fall back to
	 * FP. Register-based CFA and SP/FP/RA register rules are forwarded to
	 * unwind_user_next_common(), which resolves them via
	 * unwind_user_get_reg() when state->regs_valid is set (and degrades
	 * unresolvable FP register rules to fp = 0).
	 */
	if (row.cfa_rule == DWARF_CFI_CFA_UNDEFINED ||
	    row.sp_rule == DWARF_CFI_RULE_UNDEFINED ||
	    row.ra_rule == DWARF_CFI_RULE_VAL_OFFSET)
		return -EINVAL;

	*out_frame = (struct unwind_user_frame){
		.cfa_off	= row.cfa_off,
		.cfa_deref_off	= row.cfa_deref_off,
		.sp_off		= row.sp_off,
		.fp_off		= row.fp_off,
		.ra_off		= row.ra_off,
		.cfa_rule	= cfi_to_user_cfa_rule(row.cfa_rule),
		.cfa_reg	= row.cfa_reg,
		.sp_rule	= cfi_to_user_reg_rule(row.sp_rule),
		.sp_reg		= row.sp_reg,
		.fp_rule	= cfi_to_user_reg_rule(row.fp_rule),
		.fp_reg		= row.fp_reg,
		.ra_rule	= cfi_to_user_reg_rule(row.ra_rule),
		.ra_reg		= row.ra_reg,
		.ra_signed	= row.ra_signed,
	};
	*out_signal = row.signal;
	return 0;
}
