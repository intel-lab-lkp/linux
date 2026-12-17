// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Minimal DWARF Call Frame Information (CFI) bytecode interpreter.
 *
 * Implements a strictly bounded, non-Turing-complete subset of .eh_frame /
 * .eh_frame_hdr matching SFrame's expressiveness: PC advancement,
 * SP/FP/scratch-reg CFA offsets, and SP/FP/RA stack save offsets and register
 * moves. Callee-saved GPR spills are decoded and ignored. Expression rules are
 * deliberately capped at a fixed non-looping affine grammar with no DWARF
 * expression stack and at most one memory dereference: *(FP|SP + off1) [+ off2]
 * for CFA expressions and FP|SP + off1 for register save locations. General
 * DWARF expressions and DW_EH_PE_indirect FDE/table pointer encodings are
 * rejected (skipping CIE personality and LSDA fields without dereferencing).
 */

#define DISABLE_BRANCH_PROFILING

#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/kmsan-checks.h>
#include <linux/limits.h>
#include <linux/nospec.h>
#include <linux/overflow.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/unwind_dwarf_cfi.h>

/*
 * Always-inlined native-endian unaligned loads so noinstr kmem paths never
 * emit out-of-line calls to <linux/unaligned.h> helpers under KMSAN/sanitizers
 * and big-endian targets (e.g. s390) decode native-endian .eh_frame fields.
 */
#ifndef cfi_get_u16
static __always_inline u16 cfi_get_u16(const u8 *p)
{
	u16 val;

	__builtin_memcpy(&val, p, sizeof(val));
	return val;
}
#endif

#ifndef cfi_get_u32
static __always_inline u32 cfi_get_u32(const u8 *p)
{
	u32 val;

	__builtin_memcpy(&val, p, sizeof(val));
	return val;
}
#endif

#ifndef cfi_get_u64
static __always_inline u64 cfi_get_u64(const u8 *p)
{
	u64 val;

	__builtin_memcpy(&val, p, sizeof(val));
	return val;
}
#endif

/* DWARF Call Frame Instruction opcodes */
#define DW_CFA_nop				0x00
#define DW_CFA_set_loc				0x01
#define DW_CFA_advance_loc1			0x02
#define DW_CFA_advance_loc2			0x03
#define DW_CFA_advance_loc4			0x04
#define DW_CFA_offset_extended			0x05
#define DW_CFA_restore_extended			0x06
#define DW_CFA_undefined			0x07
#define DW_CFA_same_value			0x08
#define DW_CFA_register				0x09
#define DW_CFA_remember_state			0x0a
#define DW_CFA_restore_state			0x0b
#define DW_CFA_def_cfa				0x0c
#define DW_CFA_def_cfa_register			0x0d
#define DW_CFA_def_cfa_offset			0x0e
#define DW_CFA_def_cfa_expression		0x0f
#define DW_CFA_expression			0x10
#define DW_CFA_offset_extended_sf		0x11
#define DW_CFA_def_cfa_sf			0x12
#define DW_CFA_def_cfa_offset_sf		0x13
#define DW_CFA_val_offset			0x14
#define DW_CFA_val_offset_sf			0x15
#define DW_CFA_val_expression			0x16
#define DW_CFA_AARCH64_negate_ra_state		0x2d
#define DW_CFA_GNU_args_size			0x2e
#define DW_CFA_GNU_negative_offset_extended	0x2f

/* Fixed DWARF expression opcodes for DRAP, sigframe, and realigned frames */
#define DW_OP_deref				0x06
#define DW_OP_plus_uconst			0x23
#define DW_OP_breg0				0x70

/* Exception Header Pointer Encoding formats */
#define DW_EH_PE_omit		0xff
#define DW_EH_PE_FORM		0x0f
#define DW_EH_PE_SIGNED		0x08
#define DW_EH_PE_absptr		0x00
#define DW_EH_PE_uleb128	0x01
#define DW_EH_PE_udata2		0x02
#define DW_EH_PE_udata4		0x03
#define DW_EH_PE_udata8		0x04
#define DW_EH_PE_sleb128	0x09
#define DW_EH_PE_sdata2		0x0a
#define DW_EH_PE_sdata4		0x0b
#define DW_EH_PE_sdata8		0x0c

#define DW_EH_PE_ADJUST		0x70
#define DW_EH_PE_abs		0x00
#define DW_EH_PE_pcrel		0x10
#define DW_EH_PE_datarel	0x30
#define DW_EH_PE_indirect	0x80

#define DWARF_CFI_WIN_SIZE	128U

/**
 * struct dwarf_cfi_cie - Parsed Common Information Entry (CIE) attributes
 * @code_align: Multiplier applied to DW_CFA_advance_loc* deltas.
 * @data_align: Signed multiplier applied to factored register/CFA offsets.
 * @ra_reg: DWARF register column holding the return address for this CIE.
 * @fde_enc: DW_EH_PE_* pointer encoding for FDE initial_location and range.
 * @has_z: True if the CIE augmentation string starts with 'z' (length-prefixed
 *         augmentation data present in both CIE and FDEs).
 * @signal: True if the CIE augmentation string includes 'S' (signal/interrupt
 *          frame where PC is not decremented before FDE lookup).
 */
struct dwarf_cfi_cie {
	u32 code_align;
	s32 data_align;
	u8 ra_reg;
	u8 fde_enc;
	bool has_z;
	bool signal;
};

/**
 * struct dwarf_cfi_stream - Bounded byte reader over kernel or user memory
 * @buf: Active byte buffer (direct kernel pointer or @scratch window).
 * @pos: Current byte offset within @buf.
 * @win_len: Number of valid bytes currently available in @buf.
 * @rem_after_win: Remaining bytes in user memory after the current window.
 * @next_uaddr: Next user virtual address to copy when refilling @scratch.
 * @cur_base_addr: Virtual address corresponding to @buf[0] (used for
 *                 DW_EH_PE_pcrel pointer decoding).
 * @scratch: Caller-supplied %DWARF_CFI_WIN_SIZE stack buffer for user streams.
 */
struct dwarf_cfi_stream {
	const u8 *buf;
	size_t pos;
	size_t win_len;
	size_t rem_after_win;
	unsigned long next_uaddr;
	unsigned long cur_base_addr;
	u8 *scratch;
};

/**
 * cfi_stream_init_kmem() - Initialize a CFI byte stream over kernel memory
 * @s: Stream state to initialize.
 * @ptr: Start of the validated in-kernel CIE or FDE byte range.
 * @len: Exact byte length of [@ptr, @ptr + @len).
 *
 * Sets up a zero-copy direct reader safe in atomic, NMI, and noinstr contexts.
 */
static __always_inline void cfi_stream_init_kmem(struct dwarf_cfi_stream *s,
						 const u8 *ptr, size_t len)
{
	s->buf = ptr;
	s->pos = 0;
	s->win_len = len;
	s->rem_after_win = 0;
	s->next_uaddr = 0;
	s->cur_base_addr = (unsigned long)ptr;
	s->scratch = NULL;
}

/**
 * cfi_stream_init_user() - Initialize a windowed CFI stream over user memory
 * @s: Stream state to initialize.
 * @uaddr: Starting user virtual address of the CIE or FDE payload.
 * @len: Total payload length in bytes (pre-validated against hard bounds).
 * @scratch: Caller-allocated %DWARF_CFI_WIN_SIZE stack buffer used as the
 *           sliding copy window.
 *
 * Copies the initial window (up to %DWARF_CFI_WIN_SIZE bytes) via
 * copy_from_user() and zero-pads any short tail so speculative reads past
 * @s->win_len stay bounded within initialized stack memory.
 *
 * Return: 0 on success, or -EFAULT if user memory cannot be read.
 */
static int cfi_stream_init_user(struct dwarf_cfi_stream *s, unsigned long uaddr,
				size_t len, u8 *scratch)
{
	size_t chunk = min_t(size_t, len, DWARF_CFI_WIN_SIZE);

	if (chunk && copy_from_user(scratch, (const void __user *)uaddr, chunk))
		return -EFAULT;
	if (chunk < DWARF_CFI_WIN_SIZE)
		memset(scratch + chunk, 0, DWARF_CFI_WIN_SIZE - chunk);

	s->buf = scratch;
	s->pos = 0;
	s->win_len = chunk;
	s->rem_after_win = len - chunk;
	s->next_uaddr = uaddr + chunk;
	s->cur_base_addr = uaddr;
	s->scratch = scratch;
	return 0;
}

/**
 * cfi_stream_empty() - Test whether a CFI stream has reached its end
 * @s: Stream state to inspect.
 * @is_user: Compile-time constant selecting user-window vs. direct kmem mode.
 *
 * Return: true when no bytes remain in either the active window or user tail.
 */
static __always_inline bool cfi_stream_empty(const struct dwarf_cfi_stream *s,
					     bool is_user)
{
	return s->pos >= s->win_len && (!is_user || s->rem_after_win == 0);
}

/**
 * cfi_stream_addr() - Return the virtual address of the next unread byte
 * @s: Active CFI stream.
 *
 * Used to resolve DW_EH_PE_pcrel pointers relative to the exact address of the
 * encoded field in either kernel or user memory.
 *
 * Return: Virtual address corresponding to @s->buf[@s->pos].
 */
static __always_inline unsigned long
cfi_stream_addr(const struct dwarf_cfi_stream *s)
{
	return s->cur_base_addr + s->pos;
}

/**
 * cfi_stream_refill() - Load the next %DWARF_CFI_WIN_SIZE user-memory window
 * @s: User-mode CFI stream whose current window has been exhausted.
 *
 * Kept out-of-line (noinline) so the hot in-window byte-reading fast paths stay
 * compact and noinstr kmem callers never reference copy_from_user().
 *
 * Return: 0 on success, -EINVAL if no bytes remain, or -EFAULT on fault.
 */
static noinline int cfi_stream_refill(struct dwarf_cfi_stream *s)
{
	size_t chunk;

	if (!s->rem_after_win || !s->scratch)
		return -EINVAL;

	chunk = min_t(size_t, s->rem_after_win, DWARF_CFI_WIN_SIZE);
	if (copy_from_user(s->scratch, (const void __user *)s->next_uaddr, chunk))
		return -EFAULT;
	if (chunk < DWARF_CFI_WIN_SIZE)
		memset(s->scratch + chunk, 0, DWARF_CFI_WIN_SIZE - chunk);

	s->cur_base_addr = s->next_uaddr;
	s->next_uaddr += chunk;
	s->rem_after_win -= chunk;
	s->pos = 0;
	s->win_len = chunk;
	return 0;
}

/**
 * cfi_read_u8() - Read one byte from a CFI stream
 * @s: Active CFI stream.
 * @val: Output byte.
 * @is_user: Compile-time constant selecting user-window vs. direct kmem mode.
 *
 * Refills the sliding window on demand when @is_user is true and clamps the
 * window index with array_index_nospec() against Spectre v1 misprediction.
 *
 * Return: 0 on success, -EINVAL on unexpected EOF, or -EFAULT on user fault.
 */
static __always_inline int cfi_read_u8(struct dwarf_cfi_stream *s, u8 *val,
				       bool is_user)
{
	size_t idx;

	if (unlikely(s->pos >= s->win_len)) {
		int err;

		if (!is_user)
			return -EINVAL;
		err = cfi_stream_refill(s);
		if (err)
			return err;
	}
	/*
	 * Prevent Spectre v1 OOB reads past the 128-byte user stack window if
	 * a preceding bounds check in cfi_skip_bytes() or here mispredicts.
	 */
	idx = is_user ? array_index_nospec(s->pos, DWARF_CFI_WIN_SIZE) : s->pos;
	s->pos = idx + 1;
	*val = s->buf[idx];
	return 0;
}

/**
 * cfi_read_bytes() - Read @n contiguous bytes from a CFI stream
 * @s: Active CFI stream.
 * @dst: Destination buffer of at least @n bytes.
 * @n: Number of bytes to read.
 * @is_user: Compile-time constant selecting user-window vs. direct kmem mode.
 *
 * Uses a bounded byte loop on the in-window fast path with a compiler barrier
 * preventing loop-idiom transformation into an out-of-line memcpy() call in
 * noinstr contexts, falling back to cfi_read_u8() across user window edges.
 *
 * Return: 0 on success, -EINVAL on truncation, or -EFAULT on user fault.
 */
static __always_inline int cfi_read_bytes(struct dwarf_cfi_stream *s,
					  void *dst, size_t n, bool is_user)
{
	u8 *out = dst;
	size_t i;

	if (likely(n <= s->win_len && s->pos <= s->win_len - n)) {
		size_t idx = is_user ?
			array_index_nospec(s->pos, DWARF_CFI_WIN_SIZE - n + 1) :
			s->pos;

		for (i = 0; i < n; i++) {
			out[i] = s->buf[idx + i];
			/* Prevent loop-idiom pass from emitting memcpy() in noinstr */
			asm volatile("" : "+r"(i));
		}
		s->pos = idx + n;
		return 0;
	}

	if (!is_user)
		return -EINVAL;

	while (n--) {
		int err = cfi_read_u8(s, out++, /*is_user=*/true);

		if (err)
			return err;
	}
	return 0;
}

/**
 * cfi_skip_bytes() - Advance a CFI stream forward by @n bytes
 * @s: Active CFI stream.
 * @n: Number of bytes to skip (e.g. CIE personality/LSDA or ignored expressions).
 * @is_user: Compile-time constant selecting user-window vs. direct kmem mode.
 *
 * Validates @n against remaining stream length up front. For user streams a
 * skip past the current window just moves the window to the first byte after
 * the skipped range and leaves it empty, so the next read refills it; the
 * skipped bytes are never copied from user memory.
 *
 * Return: 0 on success, or -EINVAL if @n exceeds the remaining bytes.
 */
static __always_inline int cfi_skip_bytes(struct dwarf_cfi_stream *s, size_t n,
					  bool is_user)
{
	size_t avail;

	if (!is_user) {
		if (n > s->win_len - s->pos)
			return -EINVAL;
		s->pos += n;
		return 0;
	}

	avail = (s->win_len - s->pos) + s->rem_after_win;
	if (n > avail)
		return -EINVAL;

	if (n <= s->win_len - s->pos) {
		barrier_nospec();
		s->pos += n;
		return 0;
	}

	/* Bytes beyond the window: n - (win_len - pos) <= rem_after_win. */
	n -= s->win_len - s->pos;
	s->next_uaddr += n;
	s->rem_after_win -= n;
	s->cur_base_addr = s->next_uaddr;
	s->pos = 0;
	s->win_len = 0;
	return 0;
}

/**
 * cfi_read_uleb128_u32_tail() - Finish decoding a multi-byte ULEB128 integer
 * @s: Active CFI stream positioned after the first byte.
 * @val: Low 7 bits decoded from the first byte.
 * @out: Output 32-bit unsigned integer.
 * @is_user: Compile-time constant selecting user-window vs. direct kmem mode.
 *
 * Invoked only by the out-of-line slow-path wrappers (kmem vs. user) when a
 * ULEB128 operand exceeds 7 bits, rejecting encodings wider than 32 bits.
 *
 * Return: 0 on success, -EOVERFLOW if > 32 bits, -EINVAL on EOF, or -EFAULT.
 */
static __always_inline int cfi_read_uleb128_u32_tail(struct dwarf_cfi_stream *s,
						     u32 val, u32 *out,
						     bool is_user)
{
	unsigned int shift = 7;

	for (;;) {
		u8 b;
		int err = cfi_read_u8(s, &b, is_user);

		if (err)
			return err;

		if (shift == 28 && ((b & 0x7f) > 0x0f || (b & 0x80)))
			return -EOVERFLOW;

		val |= (u32)(b & 0x7f) << shift;
		if (!(b & 0x80)) {
			*out = val;
			return 0;
		}
		shift += 7;
	}
}

static noinline noinstr int
cfi_read_uleb128_u32_slow_kmem(struct dwarf_cfi_stream *s, u32 val, u32 *out)
{
	return cfi_read_uleb128_u32_tail(s, val, out, /*is_user=*/false);
}

static noinline int
cfi_read_uleb128_u32_slow_user(struct dwarf_cfi_stream *s, u32 val, u32 *out)
{
	return cfi_read_uleb128_u32_tail(s, val, out, /*is_user=*/true);
}

/**
 * cfi_read_uleb128_u32() - Decode an unsigned LEB128 operand into a u32
 * @s: Active CFI stream.
 * @out: Output 32-bit unsigned value.
 * @is_user: Compile-time constant selecting user-window vs. direct kmem mode.
 *
 * Inlines the common 1-byte (< 128) fast path and dispatches multi-byte values
 * to separate noinline kmem (noinstr) and user slow-path helpers.
 *
 * Return: 0 on success, -EOVERFLOW if value exceeds u32, -EINVAL, or -EFAULT.
 */
static __always_inline int cfi_read_uleb128_u32(struct dwarf_cfi_stream *s,
						u32 *out, bool is_user)
{
	u8 b;
	int err = cfi_read_u8(s, &b, is_user);

	if (unlikely(err))
		return err;
	if (likely(!(b & 0x80))) {
		*out = b;
		return 0;
	}
	return is_user ? cfi_read_uleb128_u32_slow_user(s, b & 0x7f, out) :
			 cfi_read_uleb128_u32_slow_kmem(s, b & 0x7f, out);
}

/**
 * cfi_read_sleb128_s32_tail() - Finish decoding a multi-byte SLEB128 integer
 * @s: Active CFI stream positioned after the first byte.
 * @val: Low 7 bits decoded from the first byte.
 * @out: Output sign-extended 32-bit signed integer.
 * @is_user: Compile-time constant selecting user-window vs. direct kmem mode.
 *
 * Validates that the 5th byte's upper sign-extension bits match bit 31 so
 * values outside [S32_MIN, S32_MAX] are rejected with -EOVERFLOW.
 *
 * Return: 0 on success, -EOVERFLOW if out of s32 range, -EINVAL, or -EFAULT.
 */
static __always_inline int cfi_read_sleb128_s32_tail(struct dwarf_cfi_stream *s,
						     u32 val, s32 *out,
						     bool is_user)
{
	unsigned int shift = 7;

	for (;;) {
		u8 b;
		int err = cfi_read_u8(s, &b, is_user);

		if (err)
			return err;

		if (shift == 28) {
			u8 top = b & 0x78;

			if ((b & 0x80) || (top != 0x00 && top != 0x78))
				return -EOVERFLOW;
		}

		val |= (u32)(b & 0x7f) << shift;
		shift += 7;
		if (!(b & 0x80)) {
			if (shift < 32 && (b & 0x40))
				val |= ~0U << shift;
			*out = (s32)val;
			return 0;
		}
	}
}

static noinline noinstr int
cfi_read_sleb128_s32_slow_kmem(struct dwarf_cfi_stream *s, u32 val, s32 *out)
{
	return cfi_read_sleb128_s32_tail(s, val, out, /*is_user=*/false);
}

static noinline int
cfi_read_sleb128_s32_slow_user(struct dwarf_cfi_stream *s, u32 val, s32 *out)
{
	return cfi_read_sleb128_s32_tail(s, val, out, /*is_user=*/true);
}

/**
 * cfi_read_sleb128_s32() - Decode a signed LEB128 operand into an s32
 * @s: Active CFI stream.
 * @out: Output sign-extended 32-bit signed value.
 * @is_user: Compile-time constant selecting user-window vs. direct kmem mode.
 *
 * Inlines the common 1-byte ([-64, 63]) fast path and dispatches multi-byte
 * encodings to separate noinline kmem (noinstr) and user slow-path helpers.
 *
 * Return: 0 on success, -EOVERFLOW if out of s32 range, -EINVAL, or -EFAULT.
 */
static __always_inline int cfi_read_sleb128_s32(struct dwarf_cfi_stream *s,
						s32 *out, bool is_user)
{
	u8 b;
	int err = cfi_read_u8(s, &b, is_user);

	if (unlikely(err))
		return err;
	if (likely(!(b & 0x80))) {
		*out = (b & 0x40) ? (s32)((u32)b | ~0x7fU) : (s32)b;
		return 0;
	}
	return is_user ? cfi_read_sleb128_s32_slow_user(s, b & 0x7f, out) :
			 cfi_read_sleb128_s32_slow_kmem(s, b & 0x7f, out);
}

/**
 * cfi_encoded_ptr_size() - Return the fixed byte width of a DW_EH_PE_* encoding
 * @enc: Exception-header pointer encoding byte.
 * @ws: Target word size in bytes (4 or 8) for DW_EH_PE_absptr.
 *
 * Used to skip CIE personality pointers ('P' augmentation) without decoding or
 * dereferencing them. Variable-length LEB128 forms return -EINVAL.
 *
 * Return: Width in bytes (0 for DW_EH_PE_omit), or -EINVAL if unsupported.
 */
static __always_inline int cfi_encoded_ptr_size(u8 enc, u8 ws)
{
	if (enc == DW_EH_PE_omit)
		return 0;

	switch (enc & DW_EH_PE_FORM) {
	case DW_EH_PE_absptr:
		return ws;
	case DW_EH_PE_udata2:
	case DW_EH_PE_sdata2:
		return 2;
	case DW_EH_PE_udata4:
	case DW_EH_PE_sdata4:
		return 4;
	case DW_EH_PE_udata8:
	case DW_EH_PE_sdata8:
		return 8;
	default:
		return -EINVAL;
	}
}

/**
 * cfi_read_encoded_ptr() - Decode a DW_EH_PE_* pointer without dereferencing
 * @s: Active CFI stream positioned at the encoded pointer.
 * @enc: DW_EH_PE_* format and adjustment byte.
 * @ws: Target word size in bytes (4 or 8); 4-byte targets reject values
 *      outside [S32_MIN, U32_MAX] and wrap results to u32.
 * @datarel_base: Base address for DW_EH_PE_datarel (0 if unavailable).
 * @out: Output decoded virtual address or range value.
 * @is_user: Compile-time constant selecting user-window vs. direct kmem mode.
 *
 * Rejects DW_EH_PE_indirect and zero-base DW_EH_PE_datarel encodings so
 * malformed unwind tables can never trigger arbitrary memory dereferences.
 *
 * Return: 0 on success, -EINVAL / -EOVERFLOW on invalid encoding, or -EFAULT.
 */
static __always_inline int cfi_read_encoded_ptr(struct dwarf_cfi_stream *s,
						u8 enc, u8 ws,
						unsigned long datarel_base,
						unsigned long *out,
						bool is_user)
{
	unsigned long field_addr = cfi_stream_addr(s);
	s64 raw = 0;
	u8 buf[8];
	int err;

	if (enc == DW_EH_PE_omit) {
		*out = 0;
		return 0;
	}
	if (enc & DW_EH_PE_indirect)
		return -EINVAL;

	switch (enc & DW_EH_PE_FORM) {
	case DW_EH_PE_absptr:
		err = cfi_read_bytes(s, buf, ws, is_user);
		if (err)
			return err;
		raw = (ws == 8) ? (s64)cfi_get_u64(buf) :
				  (s64)cfi_get_u32(buf);
		break;
	case DW_EH_PE_udata2:
		err = cfi_read_bytes(s, buf, 2, is_user);
		if (err)
			return err;
		raw = cfi_get_u16(buf);
		break;
	case DW_EH_PE_sdata2:
		err = cfi_read_bytes(s, buf, 2, is_user);
		if (err)
			return err;
		raw = (s16)cfi_get_u16(buf);
		break;
	case DW_EH_PE_udata4:
		err = cfi_read_bytes(s, buf, 4, is_user);
		if (err)
			return err;
		raw = cfi_get_u32(buf);
		break;
	case DW_EH_PE_sdata4:
		err = cfi_read_bytes(s, buf, 4, is_user);
		if (err)
			return err;
		raw = (s32)cfi_get_u32(buf);
		break;
	case DW_EH_PE_udata8: {
		u64 u64val;

		err = cfi_read_bytes(s, buf, 8, is_user);
		if (err)
			return err;
		u64val = cfi_get_u64(buf);
		if (ws == 4 && u64val > U32_MAX)
			return -EOVERFLOW;
		raw = (s64)u64val;
		break;
	}
	case DW_EH_PE_sdata8:
		err = cfi_read_bytes(s, buf, 8, is_user);
		if (err)
			return err;
		raw = (s64)cfi_get_u64(buf);
		break;
	case DW_EH_PE_uleb128: {
		u32 uval;

		err = cfi_read_uleb128_u32(s, &uval, is_user);
		if (err)
			return err;
		raw = uval;
		break;
	}
	case DW_EH_PE_sleb128: {
		s32 sval;

		err = cfi_read_sleb128_s32(s, &sval, is_user);
		if (err)
			return err;
		raw = sval;
		break;
	}
	default:
		return -EINVAL;
	}

	/*
	 * A 4-byte target cannot use a value outside the 32-bit signed or
	 * unsigned range, so reject it instead of silently truncating. This
	 * also stops 8-byte forms losing their high bits on 32-bit kernels,
	 * where ws is always 4. The (u32) masking below then only wraps
	 * pointer arithmetic within the 32-bit address space.
	 */
	if (ws == 4 && (raw < S32_MIN || raw > (s64)U32_MAX))
		return -EOVERFLOW;

	switch (enc & DW_EH_PE_ADJUST) {
	case DW_EH_PE_abs:
		*out = (unsigned long)raw;
		break;
	case DW_EH_PE_pcrel:
		*out = field_addr + (unsigned long)raw;
		break;
	case DW_EH_PE_datarel:
		if (!datarel_base)
			return -EINVAL;
		*out = datarel_base + (unsigned long)raw;
		break;
	default:
		return -EINVAL;
	}

	if (ws == 4)
		*out = (u32)*out;

	return 0;
}

/**
 * cfi_factored_offset() - Multiply a CFI factored offset by CIE data_align
 * @factor_operand: Unfactored signed or unsigned offset operand.
 * @data_align: Signed CIE data alignment factor (e.g. -8 on 64-bit targets).
 * @out: Output byte offset validated to fit in s32.
 *
 * Return: 0 on success, or -EOVERFLOW if the product exceeds [S32_MIN, S32_MAX].
 */
static __always_inline int cfi_factored_offset(s64 factor_operand,
					       s32 data_align, s32 *out)
{
	s64 prod;

	if (unlikely(check_mul_overflow(factor_operand, (s64)data_align, &prod)))
		return -EOVERFLOW;
	if (unlikely(prod < S32_MIN || prod > S32_MAX))
		return -EOVERFLOW;

	*out = (s32)prod;
	return 0;
}

static __always_inline bool cfi_cfa_is_reg_off(const struct dwarf_cfi_row *row)
{
	return row->cfa_rule == DWARF_CFI_CFA_SP ||
	       row->cfa_rule == DWARF_CFI_CFA_FP ||
	       row->cfa_rule == DWARF_CFI_CFA_REGISTER;
}

static __always_inline bool cfi_reg_is_tracked(u32 reg,
					       const struct dwarf_cfi_arch *arch,
					       u8 ra_reg)
{
	return reg == arch->fp_reg || reg == ra_reg || reg == arch->sp_reg;
}

/**
 * cfi_set_cfa_reg() - Classify and assign a DWARF CFA base register
 * @reg: DWARF register number from DW_CFA_def_cfa* / DW_CFA_def_cfa_register.
 * @arch: Target architecture DWARF register descriptor.
 * @row: Unwind row whose @cfa_rule and @cfa_reg fields are updated.
 *
 * Maps @arch->sp_reg to %DWARF_CFI_CFA_SP, @arch->fp_reg to %DWARF_CFI_CFA_FP,
 * and any other byte-sized register to %DWARF_CFI_CFA_REGISTER (used for
 * transient DRAP or stack-clash scratch registers).
 *
 * Return: 0 on success, or -EINVAL if @reg exceeds U8_MAX.
 */
static __always_inline int cfi_set_cfa_reg(u32 reg,
					   const struct dwarf_cfi_arch *arch,
					   struct dwarf_cfi_row *row)
{
	if (reg > U8_MAX)
		return -EINVAL;
	row->cfa_deref_off = 0;
	if (reg == arch->sp_reg) {
		row->cfa_rule = DWARF_CFI_CFA_SP;
		row->cfa_reg = (u8)reg;
		return 0;
	}
	if (reg == arch->fp_reg) {
		row->cfa_rule = DWARF_CFI_CFA_FP;
		row->cfa_reg = (u8)reg;
		return 0;
	}
	/*
	 * Allow transient prologue/epilogue DRAP scratch registers so scanning
	 * reaches the body's FP/FP_INDIRECT state (or recovers from pt_regs).
	 */
	row->cfa_rule = DWARF_CFI_CFA_REGISTER;
	row->cfa_reg = (u8)reg;
	return 0;
}

/**
 * cfi_parse_breg_expr() - Match fixed DRAP / sigreturn / realigned expressions
 * @s: Active CFI stream positioned at the expression payload.
 * @expr_len: Declared byte length of the DWARF expression.
 * @expect_deref: True when DW_OP_deref (with optional trailing
 *                DW_OP_plus_uconst) is required (CFA expression); false for
 *                register save-location expressions.
 * @arch: Target architecture DWARF register descriptor.
 * @is_fp: Output flag set true for DW_OP_breg(fp_reg), false for sp_reg.
 * @off: Output signed SLEB128 byte offset from FP or SP.
 * @deref_off: Optional output post-dereference addend from DW_OP_plus_uconst
 *             (set to 0 when absent; unused when @expect_deref is false).
 * @is_user: Compile-time constant selecting user-window vs. direct kmem mode.
 *
 * Enforces the Minimal DWARF CFI expression boundary: a fixed, non-looping
 * affine grammar with no DWARF expression stack and at most one memory
 * dereference. Strictly matches ``DW_OP_breg(fp_reg | sp_reg) <sleb128>`` when
 * @expect_deref is false, or
 * ``DW_OP_breg(fp_reg | sp_reg) <sleb128> DW_OP_deref [DW_OP_plus_uconst <uleb128>]``
 * when @expect_deref is true, within a 16-byte stack buffer (guarded with
 * barrier_nospec()). Multi-dereference chains, loops, and all general
 * Turing-complete DWARF expressions are rejected.
 *
 * Return: 0 on match, -EINVAL if unsupported/malformed, -EOVERFLOW if an
 * operand exceeds s32 range, or -EFAULT on user memory fault.
 */
static __always_inline int
cfi_parse_breg_expr(struct dwarf_cfi_stream *s, u32 expr_len,
		    bool expect_deref, const struct dwarf_cfi_arch *arch,
		    bool *is_fp, s32 *off, s32 *deref_off, bool is_user)
{
	struct dwarf_cfi_stream es;
	u32 min_len = expect_deref ? 3 : 2;
	/* breg(1) + sleb128(5) + deref(1) + plus_uconst(1) + uleb128(5) = 13 */
	u32 max_len = expect_deref ? 13 : 6;
	u8 expr_buf[16], op;
	int err;

	if (expr_len < min_len || expr_len > max_len)
		return -EINVAL;
	/* Prevent Spectre v1.1 speculative stack overflow of expr_buf[16] */
	barrier_nospec();

	err = cfi_read_bytes(s, expr_buf, expr_len, is_user);
	if (err)
		return err;

	cfi_stream_init_kmem(&es, expr_buf, expr_len);
	err = cfi_read_u8(&es, &op, /*is_user=*/false);
	if (err)
		return err;

	if (arch->fp_reg <= 31 && op == (u8)(DW_OP_breg0 + arch->fp_reg))
		*is_fp = true;
	else if (arch->sp_reg <= 31 && op == (u8)(DW_OP_breg0 + arch->sp_reg))
		*is_fp = false;
	else
		return -EINVAL;

	err = cfi_read_sleb128_s32(&es, off, /*is_user=*/false);
	if (err)
		return err;

	if (deref_off)
		*deref_off = 0;

	if (expect_deref) {
		err = cfi_read_u8(&es, &op, /*is_user=*/false);
		if (err || op != DW_OP_deref)
			return -EINVAL;

		if (!cfi_stream_empty(&es, /*is_user=*/false)) {
			u32 addend;

			err = cfi_read_u8(&es, &op, /*is_user=*/false);
			if (err || op != DW_OP_plus_uconst)
				return -EINVAL;
			err = cfi_read_uleb128_u32(&es, &addend,
						   /*is_user=*/false);
			if (err)
				return err;
			if (addend > (u32)S32_MAX)
				return -EOVERFLOW;
			if (deref_off)
				*deref_off = (s32)addend;
		}
	}

	if (!cfi_stream_empty(&es, /*is_user=*/false))
		return -EINVAL;

	return 0;
}

/**
 * cfi_parse_indirect_cfa_expr() - Parse a DW_CFA_def_cfa_expression rule
 * @s: Active CFI stream positioned at the expression payload.
 * @expr_len: Declared byte length of the expression.
 * @arch: Target architecture DWARF register descriptor.
 * @row: Unwind row updated to %DWARF_CFI_CFA_FP_INDIRECT or
 *       %DWARF_CFI_CFA_SP_INDIRECT on success.
 * @is_user: Compile-time constant selecting user-window vs. direct kmem mode.
 *
 * Accepts only indirect DRAP (``*(FP + off) [+ deref_off]``) and
 * signal-trampoline or stack-realigned assembly
 * (``*(SP + off) [+ deref_off]``) CFA expressions, where the optional
 * post-dereference addend comes from DW_OP_plus_uconst (as emitted by
 * OpenSSL/BoringSSL x86-64 perlasm routines).
 *
 * Return: 0 on success, -EINVAL / -EOVERFLOW if unsupported, or -EFAULT.
 */
static __always_inline int
cfi_parse_indirect_cfa_expr(struct dwarf_cfi_stream *s, u32 expr_len,
			    const struct dwarf_cfi_arch *arch,
			    struct dwarf_cfi_row *row, bool is_user)
{
	bool is_fp;
	s32 off, deref_off;
	int err;

	err = cfi_parse_breg_expr(s, expr_len, /*expect_deref=*/true, arch,
				  &is_fp, &off, &deref_off, is_user);
	if (err)
		return err;

	row->cfa_rule = is_fp ? DWARF_CFI_CFA_FP_INDIRECT :
				DWARF_CFI_CFA_SP_INDIRECT;
	row->cfa_off = off;
	row->cfa_deref_off = deref_off;
	return 0;
}

/**
 * cfi_parse_reg_expr() - Parse a DW_CFA_expression rule for a tracked register
 * @s: Active CFI stream positioned at the expression payload.
 * @reg: Target DWARF register number (already verified tracked).
 * @expr_len: Declared byte length of the expression.
 * @arch: Target architecture DWARF register descriptor.
 * @ra_reg: Active CIE return-address column number.
 * @row: Unwind row updated with %DWARF_CFI_RULE_FP_OFFSET or
 *       %DWARF_CFI_RULE_SP_OFFSET on success.
 * @is_user: Compile-time constant selecting user-window vs. direct kmem mode.
 *
 * Accepts FP saved via FP/SP offset (DRAP/sigframe), RA saved via SP offset
 * (sigframe), and SP saved via SP offset when matching an indirect SP CFA
 * with zero post-dereference addend.
 *
 * Return: 0 on success, -EINVAL if unsupported, or -EFAULT on user fault.
 */
static __always_inline int
cfi_parse_reg_expr(struct dwarf_cfi_stream *s, u32 reg, u32 expr_len,
		   const struct dwarf_cfi_arch *arch, u8 ra_reg,
		   struct dwarf_cfi_row *row, bool is_user)
{
	enum dwarf_cfi_rule rule;
	bool is_fp;
	s32 off;
	int err;

	err = cfi_parse_breg_expr(s, expr_len, /*expect_deref=*/false, arch,
				  &is_fp, &off, /*deref_off=*/NULL, is_user);
	if (err)
		return err;

	rule = is_fp ? DWARF_CFI_RULE_FP_OFFSET : DWARF_CFI_RULE_SP_OFFSET;
	if (reg == arch->fp_reg) {
		row->fp_rule = rule;
		row->fp_reg = 0;
		row->fp_off = off;
		return 0;
	}
	if (reg == ra_reg && rule == DWARF_CFI_RULE_SP_OFFSET) {
		row->ra_rule = rule;
		row->ra_reg = 0;
		row->ra_off = off;
		return 0;
	}
	if (reg == arch->sp_reg && rule == DWARF_CFI_RULE_SP_OFFSET &&
	    row->cfa_rule == DWARF_CFI_CFA_SP_INDIRECT &&
	    !row->cfa_deref_off && off == row->cfa_off) {
		row->sp_rule = rule;
		row->sp_reg = 0;
		row->sp_off = off;
		return 0;
	}

	return -EINVAL;
}

/**
 * cfi_apply_reg_rule() - Update the recovery rule for SP, FP, or RA in @row
 * @reg: DWARF register number being updated.
 * @rule: Recovery rule (&enum dwarf_cfi_rule).
 * @src_reg: Source DWARF register number for %DWARF_CFI_RULE_REGISTER (else 0).
 * @off: Signed byte offset for offset/val_offset rules (else 0).
 * @arch: Target architecture DWARF register descriptor.
 * @ra_reg: Active CIE return-address column number.
 * @row: Unwind row to update; non-tracked GPRs are intentionally ignored.
 */
static __always_inline void
cfi_apply_reg_rule(u32 reg, enum dwarf_cfi_rule rule, u8 src_reg, s32 off,
		   const struct dwarf_cfi_arch *arch, u8 ra_reg,
		   struct dwarf_cfi_row *row)
{
	if (reg == arch->fp_reg) {
		row->fp_rule = rule;
		row->fp_reg = src_reg;
		row->fp_off = off;
	} else if (reg == ra_reg) {
		row->ra_rule = rule;
		row->ra_reg = src_reg;
		row->ra_off = off;
	} else if (reg == arch->sp_reg) {
		row->sp_rule = rule;
		row->sp_reg = src_reg;
		row->sp_off = off;
	}
	/* All other general-purpose registers are intentionally ignored. */
}

/**
 * cfi_restore_reg() - Reset a tracked register's rule to its CIE initial state
 * @reg: DWARF register number from DW_CFA_restore / DW_CFA_restore_extended.
 * @arch: Target architecture DWARF register descriptor.
 * @ra_reg: Active CIE return-address column number.
 * @cie_row: Initial unwind row evaluated from the CIE.
 * @row: Active FDE unwind row to update.
 */
static __always_inline void
cfi_restore_reg(u32 reg, const struct dwarf_cfi_arch *arch, u8 ra_reg,
		const struct dwarf_cfi_row *cie_row, struct dwarf_cfi_row *row)
{
	if (reg == arch->fp_reg) {
		row->fp_rule = cie_row->fp_rule;
		row->fp_reg = cie_row->fp_reg;
		row->fp_off = cie_row->fp_off;
	} else if (reg == ra_reg) {
		row->ra_rule = cie_row->ra_rule;
		row->ra_reg = cie_row->ra_reg;
		row->ra_off = cie_row->ra_off;
	} else if (reg == arch->sp_reg) {
		row->sp_rule = cie_row->sp_rule;
		row->sp_reg = cie_row->sp_reg;
		row->sp_off = cie_row->sp_off;
	}
}

/**
 * cfi_advance_pc() - Advance the interpreter's current PC monotonically
 * @loc: Current PC updated in place by @delta * @code_align.
 * @delta: Unsigned advance delta from DW_CFA_advance_loc*.
 * @code_align: CIE code alignment factor.
 *
 * Return: 0 on success, or -EOVERFLOW if the multiplication or addition wraps.
 */
static __always_inline int cfi_advance_pc(unsigned long *loc, u32 delta,
					  u32 code_align)
{
	unsigned long step;

	if (likely(code_align == 1)) {
		if (unlikely(check_add_overflow(*loc, (unsigned long)delta, loc)))
			return -EOVERFLOW;
		return 0;
	}

	if (check_mul_overflow((unsigned long)delta, (unsigned long)code_align, &step) ||
	    check_add_overflow(*loc, step, loc))
		return -EOVERFLOW;
	return 0;
}

/**
 * cfi_apply_factored_reg() - Scale a factored offset and apply it to @reg
 * @reg: Target DWARF register number (non-tracked GPRs are silently ignored).
 * @factor: Unfactored offset operand to multiply by @cie->data_align.
 * @rule: %DWARF_CFI_RULE_OFFSET or %DWARF_CFI_RULE_VAL_OFFSET (SP only).
 * @cie: Parsed CIE providing @data_align and @ra_reg.
 * @arch: Target architecture DWARF register descriptor.
 * @row: Active unwind row to update.
 *
 * Return: 0 on success, -EINVAL for non-SP val_offset, or -EOVERFLOW.
 */
static __always_inline int
cfi_apply_factored_reg(u32 reg, s64 factor, enum dwarf_cfi_rule rule,
		       const struct dwarf_cfi_cie *cie,
		       const struct dwarf_cfi_arch *arch,
		       struct dwarf_cfi_row *row)
{
	s32 off;
	int err;

	if (!cfi_reg_is_tracked(reg, arch, cie->ra_reg))
		return 0;
	if (rule == DWARF_CFI_RULE_VAL_OFFSET && reg != arch->sp_reg)
		return -EINVAL;

	err = cfi_factored_offset(factor, cie->data_align, &off);
	if (err)
		return err;

	cfi_apply_reg_rule(reg, rule, /*src_reg=*/0, off, arch, cie->ra_reg,
			   row);
	return 0;
}

/* Body of dwarf_cfi_exec_insns(), specialized at compile time by @is_user. */
static __always_inline int
__dwarf_cfi_exec_insns(struct dwarf_cfi_stream *s,
		       const struct dwarf_cfi_cie *cie,
		       const struct dwarf_cfi_arch *arch,
		       const struct dwarf_cfi_row *cie_row,
		       struct dwarf_cfi_row *row,
		       bool check_pc, unsigned long start_pc,
		       unsigned long target_pc, bool is_user)
{
	struct dwarf_cfi_row state_stack[DWARF_CFI_MAX_STATE_STACK];
	unsigned int stack_depth = 0;
	unsigned long loc = start_pc;

	while (!cfi_stream_empty(s, is_user) && (!check_pc || loc <= target_pc)) {
		u8 op, hi, lo;
		u32 reg, uval;
		s32 sval, off;
		int err;

		err = cfi_read_u8(s, &op, is_user);
		if (err)
			return err;

		hi = op & 0xc0;
		lo = op & 0x3f;

		if (hi == 0x40) {
			/* DW_CFA_advance_loc */
			err = cfi_advance_pc(&loc, lo, cie->code_align);
			if (err)
				return err;
			continue;
		}
		if (hi == 0x80) {
			/* DW_CFA_offset */
			err = cfi_read_uleb128_u32(s, &uval, is_user);
			if (err)
				return err;
			err = cfi_apply_factored_reg(lo, uval,
						     DWARF_CFI_RULE_OFFSET,
						     cie, arch, row);
			if (err)
				return err;
			continue;
		}
		if (hi == 0xc0) {
			/* DW_CFA_restore */
			if (cie_row)
				cfi_restore_reg(lo, arch, cie->ra_reg, cie_row, row);
			continue;
		}

		switch (op) {
		case DW_CFA_nop:
			break;

		case DW_CFA_advance_loc1: {
			u8 d8;

			err = cfi_read_u8(s, &d8, is_user);
			if (err)
				return err;
			err = cfi_advance_pc(&loc, d8, cie->code_align);
			if (err)
				return err;
			break;
		}

		case DW_CFA_advance_loc2: {
			u8 b2[2];

			err = cfi_read_bytes(s, b2, 2, is_user);
			if (err)
				return err;
			err = cfi_advance_pc(&loc, cfi_get_u16(b2),
					     cie->code_align);
			if (err)
				return err;
			break;
		}

		case DW_CFA_advance_loc4: {
			u8 b4[4];

			err = cfi_read_bytes(s, b4, 4, is_user);
			if (err)
				return err;
			err = cfi_advance_pc(&loc, cfi_get_u32(b4),
					     cie->code_align);
			if (err)
				return err;
			break;
		}

		case DW_CFA_def_cfa:
			err = cfi_read_uleb128_u32(s, &reg, is_user);
			if (err)
				return err;
			err = cfi_read_uleb128_u32(s, &uval, is_user);
			if (err)
				return err;
			if (uval > (u32)S32_MAX)
				return -EOVERFLOW;
			err = cfi_set_cfa_reg(reg, arch, row);
			if (err)
				return err;
			row->cfa_off = (s32)uval;
			break;

		case DW_CFA_def_cfa_sf:
			err = cfi_read_uleb128_u32(s, &reg, is_user);
			if (err)
				return err;
			err = cfi_read_sleb128_s32(s, &sval, is_user);
			if (err)
				return err;
			err = cfi_factored_offset(sval, cie->data_align, &off);
			if (err)
				return err;
			err = cfi_set_cfa_reg(reg, arch, row);
			if (err)
				return err;
			row->cfa_off = off;
			break;

		case DW_CFA_def_cfa_register:
			if (!cfi_cfa_is_reg_off(row))
				return -EINVAL;
			err = cfi_read_uleb128_u32(s, &reg, is_user);
			if (err)
				return err;
			err = cfi_set_cfa_reg(reg, arch, row);
			if (err)
				return err;
			break;

		case DW_CFA_def_cfa_offset:
			if (!cfi_cfa_is_reg_off(row))
				return -EINVAL;
			err = cfi_read_uleb128_u32(s, &uval, is_user);
			if (err)
				return err;
			if (uval > (u32)S32_MAX)
				return -EOVERFLOW;
			row->cfa_off = (s32)uval;
			break;

		case DW_CFA_def_cfa_offset_sf:
			if (!cfi_cfa_is_reg_off(row))
				return -EINVAL;
			err = cfi_read_sleb128_s32(s, &sval, is_user);
			if (err)
				return err;
			err = cfi_factored_offset(sval, cie->data_align, &off);
			if (err)
				return err;
			row->cfa_off = off;
			break;

		case DW_CFA_offset_extended:
		case DW_CFA_GNU_negative_offset_extended:
		case DW_CFA_val_offset: {
			enum dwarf_cfi_rule rule = op == DW_CFA_val_offset ?
				DWARF_CFI_RULE_VAL_OFFSET :
				DWARF_CFI_RULE_OFFSET;
			s64 factor;

			err = cfi_read_uleb128_u32(s, &reg, is_user);
			if (err)
				return err;
			err = cfi_read_uleb128_u32(s, &uval, is_user);
			if (err)
				return err;
			factor = op == DW_CFA_GNU_negative_offset_extended ?
				 -(s64)uval : (s64)uval;
			err = cfi_apply_factored_reg(reg, factor, rule,
						     cie, arch, row);
			if (err)
				return err;
			break;
		}

		case DW_CFA_offset_extended_sf:
		case DW_CFA_val_offset_sf: {
			enum dwarf_cfi_rule rule = op == DW_CFA_val_offset_sf ?
				DWARF_CFI_RULE_VAL_OFFSET :
				DWARF_CFI_RULE_OFFSET;

			err = cfi_read_uleb128_u32(s, &reg, is_user);
			if (err)
				return err;
			err = cfi_read_sleb128_s32(s, &sval, is_user);
			if (err)
				return err;
			err = cfi_apply_factored_reg(reg, sval, rule,
						     cie, arch, row);
			if (err)
				return err;
			break;
		}

		case DW_CFA_restore_extended:
			err = cfi_read_uleb128_u32(s, &reg, is_user);
			if (err)
				return err;
			if (cie_row)
				cfi_restore_reg(reg, arch, cie->ra_reg, cie_row, row);
			break;

		case DW_CFA_undefined:
			err = cfi_read_uleb128_u32(s, &reg, is_user);
			if (err)
				return err;
			cfi_apply_reg_rule(reg, DWARF_CFI_RULE_UNDEFINED,
					   /*src_reg=*/0, /*off=*/0, arch,
					   cie->ra_reg, row);
			break;

		case DW_CFA_same_value:
			err = cfi_read_uleb128_u32(s, &reg, is_user);
			if (err)
				return err;
			if (reg == arch->sp_reg) {
				/*
				 * sp_rule == DWARF_CFI_RULE_SAME means caller
				 * SP equals CFA; explicit DW_CFA_same_value on
				 * SP means caller SP retains current SP.
				 */
				cfi_apply_reg_rule(reg, DWARF_CFI_RULE_REGISTER,
						   arch->sp_reg, /*off=*/0,
						   arch, cie->ra_reg, row);
			} else if (reg == cie->ra_reg &&
				   cie->ra_reg != arch->ra_reg) {
				cfi_apply_reg_rule(reg, DWARF_CFI_RULE_REGISTER,
						   cie->ra_reg, /*off=*/0, arch,
						   cie->ra_reg, row);
			} else {
				cfi_apply_reg_rule(reg, DWARF_CFI_RULE_SAME,
						   /*src_reg=*/0, /*off=*/0,
						   arch, cie->ra_reg, row);
			}
			break;

		case DW_CFA_remember_state:
			if (stack_depth >= DWARF_CFI_MAX_STATE_STACK)
				return -EINVAL;
			stack_depth = array_index_nospec(stack_depth,
							 DWARF_CFI_MAX_STATE_STACK);
			state_stack[stack_depth++] = *row;
			break;

		case DW_CFA_restore_state: {
			unsigned int idx;

			if (!stack_depth)
				return -EINVAL;
			idx = array_index_nospec(stack_depth - 1,
						 DWARF_CFI_MAX_STATE_STACK);
			stack_depth = idx;
			*row = state_stack[idx];
			break;
		}

		case DW_CFA_GNU_args_size:
			err = cfi_read_uleb128_u32(s, &uval, is_user);
			if (err)
				return err;
			break;

		case DW_CFA_AARCH64_negate_ra_state:
			if (arch->ws != 8 || arch->ra_reg != 30)
				return -EINVAL;
			row->ra_signed = !row->ra_signed;
			break;

		case DW_CFA_register:
			err = cfi_read_uleb128_u32(s, &reg, is_user);
			if (err)
				return err;
			err = cfi_read_uleb128_u32(s, &uval, is_user);
			if (err)
				return err;
			if (cfi_reg_is_tracked(reg, arch, cie->ra_reg)) {
				if (uval > U8_MAX)
					return -EINVAL;
				cfi_apply_reg_rule(reg, DWARF_CFI_RULE_REGISTER,
						   (u8)uval, /*off=*/0, arch,
						   cie->ra_reg, row);
			}
			break;

		case DW_CFA_def_cfa_expression:
			err = cfi_read_uleb128_u32(s, &uval, is_user);
			if (err)
				return err;
			err = cfi_parse_indirect_cfa_expr(s, uval, arch, row,
							  is_user);
			if (err)
				return err;
			break;

		case DW_CFA_expression:
			err = cfi_read_uleb128_u32(s, &reg, is_user);
			if (err)
				return err;
			err = cfi_read_uleb128_u32(s, &uval, is_user);
			if (err)
				return err;
			if (cfi_reg_is_tracked(reg, arch, cie->ra_reg)) {
				err = cfi_parse_reg_expr(s, reg, uval, arch,
							 cie->ra_reg, row,
							 is_user);
				if (err)
					return err;
				break;
			}
			err = cfi_skip_bytes(s, uval, is_user);
			if (err)
				return err;
			break;

		case DW_CFA_val_expression:
			err = cfi_read_uleb128_u32(s, &reg, is_user);
			if (err)
				return err;
			err = cfi_read_uleb128_u32(s, &uval, is_user);
			if (err)
				return err;
			if (cfi_reg_is_tracked(reg, arch, cie->ra_reg))
				return -EINVAL;
			err = cfi_skip_bytes(s, uval, is_user);
			if (err)
				return err;
			break;

		/*
		 * Strictly rejected: backward PC jumps and unknown opcodes.
		 */
		case DW_CFA_set_loc:
		default:
			return -EINVAL;
		}
	}

	return 0;
}

static noinline noinstr int
dwarf_cfi_exec_insns_kmem(struct dwarf_cfi_stream *s,
			  const struct dwarf_cfi_cie *cie,
			  const struct dwarf_cfi_arch *arch,
			  const struct dwarf_cfi_row *cie_row,
			  struct dwarf_cfi_row *row,
			  bool check_pc, unsigned long start_pc,
			  unsigned long target_pc)
{
	return __dwarf_cfi_exec_insns(s, cie, arch, cie_row, row, check_pc,
				      start_pc, target_pc, /*is_user=*/false);
}

static noinline int
dwarf_cfi_exec_insns_user(struct dwarf_cfi_stream *s,
			  const struct dwarf_cfi_cie *cie,
			  const struct dwarf_cfi_arch *arch,
			  const struct dwarf_cfi_row *cie_row,
			  struct dwarf_cfi_row *row,
			  bool check_pc, unsigned long start_pc,
			  unsigned long target_pc)
{
	return __dwarf_cfi_exec_insns(s, cie, arch, cie_row, row, check_pc,
				      start_pc, target_pc, /*is_user=*/true);
}

/**
 * dwarf_cfi_exec_insns() - Execute standard DWARF CFA bytecode up to @target_pc
 * @s: Active CFI bytecode stream (CIE initial instructions or FDE program).
 * @cie: Parsed CIE attributes (@code_align, @data_align, @ra_reg).
 * @arch: Target architecture DWARF register descriptor.
 * @cie_row: Initial CIE row used by DW_CFA_restore* (NULL when executing CIE).
 * @row: Unwind row updated in place through @target_pc.
 * @check_pc: True for FDE execution (stop once @loc > @target_pc); false for
 *            CIE initial instructions (run to end of stream).
 * @start_pc: Initial PC of the FDE (0 when @check_pc is false).
 * @target_pc: Target instruction pointer to evaluate @row at.
 * @is_user: Compile-time constant selecting user-window vs. direct kmem mode.
 *
 * Callers pass unmodified standard .eh_frame bytecode; this interpreter
 * enforces the Minimal DWARF CFI subset in a single forward pass with a
 * %DWARF_CFI_MAX_STATE_STACK-entry remember/restore stack and zero
 * allocations. Only CFA, SP, FP, and the CIE's RA column are tracked:
 *
 * - Parsed and ignored (stream stays synchronized, returns 0): rules for
 *   non-tracked registers (callee-saved GPRs/FPRs/vector registers, including
 *   skipping their DW_CFA_{,val_}expression payloads), DW_CFA_GNU_args_size,
 *   and DW_CFA_nop.
 * - Rejected with -EINVAL (or -EOVERFLOW) so callers can fall back to FP
 *   unwinding rather than mis-unwinding: backward/absolute PC jumps
 *   (DW_CFA_set_loc), unknown opcodes, any DWARF expression on CFA or tracked
 *   registers outside the fixed non-looping, at-most-one-dereference,
 *   stackless affine breg patterns (including optional trailing
 *   DW_OP_plus_uconst on indirect CFA), non-SP DW_CFA_val_offset*, state-stack
 *   overflow/underflow, and invalid CFA or register transitions.
 *
 * Execution stops as soon as @loc > @target_pc when @check_pc is true, so
 * unsupported opcodes appearing only after @target_pc are never reached.
 *
 * The interpreter is emitted once per stream mode, out of line (a noinstr
 * copy for kernel memory and a faultable copy for user memory), rather than
 * inlined into each CIE and FDE caller.
 *
 * Return: 0 on success, -EINVAL / -EOVERFLOW on unsupported or malformed
 * bytecode, or -EFAULT on user memory fault.
 */
static __always_inline int
dwarf_cfi_exec_insns(struct dwarf_cfi_stream *s,
		     const struct dwarf_cfi_cie *cie,
		     const struct dwarf_cfi_arch *arch,
		     const struct dwarf_cfi_row *cie_row,
		     struct dwarf_cfi_row *row,
		     bool check_pc, unsigned long start_pc,
		     unsigned long target_pc, bool is_user)
{
	return is_user ?
		dwarf_cfi_exec_insns_user(s, cie, arch, cie_row, row,
					  check_pc, start_pc, target_pc) :
		dwarf_cfi_exec_insns_kmem(s, cie, arch, cie_row, row,
					  check_pc, start_pc, target_pc);
}

/**
 * dwarf_cfi_parse_cie() - Parse a CIE record and evaluate its initial rules
 * @s: Active CFI stream positioned at the CIE version byte (after length + id).
 * @arch: Target architecture DWARF register descriptor.
 * @cie: Output parsed CIE attributes.
 * @cie_row: Output initial unwind row produced by the CIE's initial CFA program.
 * @is_user: Compile-time constant selecting user-window vs. direct kmem mode.
 *
 * Supports CIE versions 1, 3, and 4 and the 'z' augmentation string flags
 * ('R' FDE encoding, 'L' LSDA encoding, 'P' personality skipped without deref,
 * 'S' signal frame, and 'B' AArch64 B-key). Initializes @cie_row with
 * @arch->sp_off (e.g. -160 on s390) and any non-default CIE return-address
 * register before running dwarf_cfi_exec_insns().
 *
 * Return: 0 on success, -EINVAL / -EOVERFLOW on invalid CIE, or -EFAULT.
 */
static __always_inline int
dwarf_cfi_parse_cie(struct dwarf_cfi_stream *s,
		    const struct dwarf_cfi_arch *arch,
		    struct dwarf_cfi_cie *cie,
		    struct dwarf_cfi_row *cie_row,
		    bool is_user)
{
	char aug[8];
	unsigned int aug_idx = 0;
	u8 version;
	u32 ra_col;
	int err;

	memset(cie, 0, sizeof(*cie));
	cie->fde_enc = DW_EH_PE_absptr;

	err = cfi_read_u8(s, &version, is_user);
	if (err)
		return err;
	if (version != 1 && version != 3 && version != 4)
		return -EINVAL;

	/* Read NUL-terminated augmentation string (bounded to 7 chars) */
	for (;;) {
		u8 ch;

		err = cfi_read_u8(s, &ch, is_user);
		if (err)
			return err;
		if (ch == '\0') {
			aug[aug_idx] = '\0';
			break;
		}
		if (aug_idx >= sizeof(aug) - 1)
			return -EINVAL;
		aug_idx = array_index_nospec(aug_idx, sizeof(aug) - 1);
		aug[aug_idx++] = (char)ch;
	}

	if (version == 4) {
		u8 addr_sz, seg_sz;

		err = cfi_read_u8(s, &addr_sz, is_user);
		if (err)
			return err;
		err = cfi_read_u8(s, &seg_sz, is_user);
		if (err)
			return err;
		if (addr_sz != arch->ws || seg_sz != 0)
			return -EINVAL;
	}

	err = cfi_read_uleb128_u32(s, &cie->code_align, is_user);
	if (err)
		return err;
	err = cfi_read_sleb128_s32(s, &cie->data_align, is_user);
	if (err)
		return err;
	if (!cie->code_align || !cie->data_align)
		return -EINVAL;

	if (version == 1) {
		u8 ra8;

		err = cfi_read_u8(s, &ra8, is_user);
		if (err)
			return err;
		ra_col = ra8;
	} else {
		err = cfi_read_uleb128_u32(s, &ra_col, is_user);
		if (err)
			return err;
	}
	if (ra_col > U8_MAX || ra_col == arch->sp_reg || ra_col == arch->fp_reg)
		return -EINVAL;
	cie->ra_reg = (u8)ra_col;

	if (aug[0] == 'z') {
		u32 aug_len;
		unsigned long aug_end;
		unsigned int i;

		cie->has_z = true;
		err = cfi_read_uleb128_u32(s, &aug_len, is_user);
		if (err)
			return err;
		if (aug_len > DWARF_CFI_MAX_CIE_LEN)
			return -EINVAL;

		aug_end = cfi_stream_addr(s) + aug_len;
		for (i = 1; aug[i] != '\0'; i++) {
			u8 enc;
			int psize;

			if (cfi_stream_addr(s) > aug_end)
				return -EINVAL;

			switch (aug[i]) {
			case 'R':
				err = cfi_read_u8(s, &cie->fde_enc, is_user);
				if (err)
					return err;
				if ((cie->fde_enc & DW_EH_PE_indirect) ||
				    (cie->fde_enc & DW_EH_PE_ADJUST) == DW_EH_PE_datarel)
					return -EINVAL;
				break;
			case 'L':
				/* LSDA encoding byte; never dereferenced */
				err = cfi_read_u8(s, &enc, is_user);
				if (err)
					return err;
				break;
			case 'P':
				/* Personality encoding + pointer; skipped without deref */
				err = cfi_read_u8(s, &enc, is_user);
				if (err)
					return err;
				psize = cfi_encoded_ptr_size(enc, arch->ws);
				if (psize < 0)
					return psize;
				err = cfi_skip_bytes(s, psize, is_user);
				if (err)
					return err;
				break;
			case 'S':
				cie->signal = true;
				break;
			case 'B':
				break;
			default:
				return -EINVAL;
			}
		}

		if (cfi_stream_addr(s) > aug_end)
			return -EINVAL;
		if (cfi_stream_addr(s) < aug_end) {
			err = cfi_skip_bytes(s, aug_end - cfi_stream_addr(s),
					     is_user);
			if (err)
				return err;
		}
	} else if (aug[0] != '\0') {
		return -EINVAL;
	}

	memset(cie_row, 0, sizeof(*cie_row));
	if (arch->sp_off) {
		cie_row->sp_rule = DWARF_CFI_RULE_VAL_OFFSET;
		cie_row->sp_off = arch->sp_off;
	}
	if (cie->ra_reg != arch->ra_reg) {
		cie_row->ra_rule = DWARF_CFI_RULE_REGISTER;
		cie_row->ra_reg = cie->ra_reg;
	}
	cie_row->signal = cie->signal;

	return dwarf_cfi_exec_insns(s, cie, arch, /*cie_row=*/NULL, cie_row,
				    /*check_pc=*/false, /*start_pc=*/0,
				    /*target_pc=*/0, is_user);
}

/**
 * dwarf_cfi_eval_fde_streams() - Evaluate paired CIE and FDE streams at @pc
 * @cie_s: Stream positioned at the CIE payload (after its 8-byte header).
 * @fde_s: Stream positioned at the FDE payload (after its 8-byte header).
 * @pc: Target instruction pointer to evaluate.
 * @arch: Target architecture DWARF register descriptor.
 * @out_row: Output Minimal DWARF unwind row at @pc.
 * @is_user: Compile-time constant selecting user-window vs. direct kmem mode.
 *
 * Parses the CIE, decodes the FDE's [initial_location, initial_location +
 * address_range) bounds (using a fast path for the common pcrel|sdata4
 * encoding), skips any FDE 'z' augmentation payload (such as LSDA), and runs
 * the FDE CFA bytecode up to @pc.
 *
 * Return: 0 on success, -ENOENT if @pc is outside the FDE's range,
 * -EINVAL / -EOVERFLOW on invalid encodings, or -EFAULT on user fault.
 */
static __always_inline int
dwarf_cfi_eval_fde_streams(struct dwarf_cfi_stream *cie_s,
			   struct dwarf_cfi_stream *fde_s,
			   unsigned long pc,
			   const struct dwarf_cfi_arch *arch,
			   struct dwarf_cfi_row *out_row,
			   bool is_user)
{
	struct dwarf_cfi_cie cie;
	struct dwarf_cfi_row cie_row, row;
	unsigned long init_loc, pc_range, end_loc;
	int err;

	err = dwarf_cfi_parse_cie(cie_s, arch, &cie, &cie_row, is_user);
	if (err)
		return err;

	if (likely(cie.fde_enc == (DW_EH_PE_pcrel | DW_EH_PE_sdata4) &&
		   fde_s->win_len >= 8 && fde_s->pos <= fde_s->win_len - 8)) {
		unsigned long faddr;
		s32 rel;
		u32 rng;

		if (is_user)
			barrier_nospec();
		faddr = cfi_stream_addr(fde_s);
		rel = (s32)cfi_get_u32(fde_s->buf + fde_s->pos);
		rng = cfi_get_u32(fde_s->buf + fde_s->pos + 4);

		fde_s->pos += 8;
		init_loc = faddr + (long)rel;
		if (arch->ws == 4)
			init_loc = (u32)init_loc;
		pc_range = rng;
	} else {
		u8 range_enc = (cie.fde_enc & DW_EH_PE_FORM) & ~DW_EH_PE_SIGNED;

		err = cfi_read_encoded_ptr(fde_s, cie.fde_enc, arch->ws,
					   /*datarel_base=*/0, &init_loc,
					   is_user);
		if (err)
			return err;
		err = cfi_read_encoded_ptr(fde_s, range_enc, arch->ws,
					   /*datarel_base=*/0, &pc_range,
					   is_user);
		if (err)
			return err;
	}

	if (!pc_range || check_add_overflow(init_loc, pc_range, &end_loc))
		return -EINVAL;
	if (arch->ws == 4 && (u64)end_loc > U32_MAX)
		return -EINVAL;
	if (pc < init_loc || pc >= end_loc)
		return -ENOENT;

	if (cie.has_z) {
		u32 aug_len;

		err = cfi_read_uleb128_u32(fde_s, &aug_len, is_user);
		if (err)
			return err;
		err = cfi_skip_bytes(fde_s, aug_len, is_user);
		if (err)
			return err;
	}

	row = cie_row;
	err = dwarf_cfi_exec_insns(fde_s, &cie, arch, &cie_row, &row,
				   /*check_pc=*/true, init_loc, pc, is_user);
	if (err)
		return err;

	*out_row = row;
	return 0;
}

/**
 * cfi_resolve_cie_kmem() - Locate and validate an in-kernel FDE's parent CIE
 * @fde: Start of the FDE record in kernel memory.
 * @cie_delta: Backward byte offset from @fde + 4 (the CIE pointer field) to
 *             the CIE record start.
 * @eh_start: Start of the containing .eh_frame section.
 * @eh_end: End (exclusive) of the containing .eh_frame section.
 * @cie_s: Output kernel-memory stream initialized to the CIE payload.
 *
 * Validates that the CIE stays within [@eh_start, @eh_end), has CIE_id == 0,
 * and does not exceed %DWARF_CFI_MAX_CIE_LEN.
 *
 * Return: 0 on success, or -EINVAL if the CIE pointer or header is invalid.
 */
static __always_inline int
cfi_resolve_cie_kmem(const u8 *fde, u32 cie_delta,
		     const u8 *eh_start, const u8 *eh_end,
		     struct dwarf_cfi_stream *cie_s)
{
	const u8 *cie;
	u32 cie_len;

	if (cie_delta < 4 || (size_t)((fde + 4) - eh_start) < cie_delta)
		return -EINVAL;

	cie = (fde + 4) - cie_delta;
	if (cie < eh_start || cie >= eh_end || (size_t)(eh_end - cie) < 8)
		return -EINVAL;

	cie_len = cfi_get_u32(cie);
	if (cie_len <= 4 || cie_len > DWARF_CFI_MAX_CIE_LEN ||
	    (size_t)(eh_end - cie) - 4 < (size_t)cie_len ||
	    cfi_get_u32(cie + 4) != 0)
		return -EINVAL;

	cfi_stream_init_kmem(cie_s, cie + 8, cie_len - 4);
	return 0;
}

/**
 * dwarf_cfi_eval_fde_kmem() - Evaluate an in-kernel FDE record at @pc
 * @fde: Pointer to the start of the FDE record within [@eh_start, @eh_end).
 * @eh_start: Start of the containing kernel/module .eh_frame section.
 * @eh_end: End (exclusive) of the containing kernel/module .eh_frame section.
 * @pc: Target kernel instruction pointer.
 * @arch: Target architecture DWARF register descriptor.
 * @out_row: Output Minimal DWARF unwind row at @pc.
 *
 * Validates CIE/FDE bounds within [@eh_start, @eh_end) and executes the FDE
 * directly in kernel memory with zero allocations, making it safe in atomic,
 * NMI, and noinstr contexts.
 *
 * Return: 0 on success, -ENOENT if @pc is outside the FDE's PC range, or
 * -EINVAL / -EOVERFLOW if the FDE or CIE is malformed or out of bounds.
 */
noinstr int dwarf_cfi_eval_fde_kmem(const u8 *fde, const u8 *eh_start,
				    const u8 *eh_end, unsigned long pc,
				    const struct dwarf_cfi_arch *arch,
				    struct dwarf_cfi_row *out_row)
{
	struct dwarf_cfi_stream cie_s, fde_s;
	u32 fde_len, cie_delta;
	int err;

	if (eh_end < eh_start || fde < eh_start || fde >= eh_end ||
	    (size_t)(eh_end - fde) < 8)
		return -EINVAL;

	fde_len = cfi_get_u32(fde);
	cie_delta = cfi_get_u32(fde + 4);
	if (fde_len <= 4 || fde_len > DWARF_CFI_MAX_FDE_LEN)
		return -EINVAL;
	if ((size_t)(eh_end - fde) - 4 < (size_t)fde_len)
		return -EINVAL;

	err = cfi_resolve_cie_kmem(fde, cie_delta, eh_start, eh_end, &cie_s);
	if (err)
		return err;

	cfi_stream_init_kmem(&fde_s, fde + 8, fde_len - 4);

	return dwarf_cfi_eval_fde_streams(&cie_s, &fde_s, pc, arch, out_row,
					  /*is_user=*/false);
}

/**
 * eh_hdr_entry_addr() - Decode a signed 32-bit .eh_frame_hdr table offset
 * @hdr_base: Base virtual address of the .eh_frame_hdr section/segment.
 * @entry_addr: Virtual address of the s32 offset field inside the table entry.
 * @off: Signed 32-bit offset read from the table entry.
 * @table_enc: Validated table encoding (datarel|sdata4 or pcrel|sdata4).
 * @ws: Target word size in bytes (4 or 8).
 *
 * Return: Decoded virtual address (masked to 32 bits when @ws == 4).
 */
static __always_inline unsigned long
eh_hdr_entry_addr(unsigned long hdr_base, unsigned long entry_addr, s32 off,
		  u8 table_enc, u8 ws)
{
	unsigned long addr;

	if ((table_enc & DW_EH_PE_ADJUST) == DW_EH_PE_pcrel)
		addr = entry_addr + (long)off;
	else
		addr = hdr_base + (long)off;

	return (ws == 4) ? (u32)addr : addr;
}

/**
 * eh_hdr_fde_addr() - Resolve the FDE address for .eh_frame_hdr entry @idx
 * @hdr: Parsed .eh_frame_hdr search-table descriptor.
 * @idx: Zero-based index of the matched table entry.
 * @fde_off: Signed 32-bit @fde_off field from entry @idx.
 * @ws: Target word size in bytes (4 or 8).
 *
 * Return: Virtual address of the FDE record in .eh_frame.
 */
static __always_inline unsigned long
eh_hdr_fde_addr(const struct dwarf_cfi_user_hdr *hdr, u32 idx, s32 fde_off,
		u8 ws)
{
	unsigned long foff_uaddr = hdr->table_uaddr +
		(size_t)idx * sizeof(struct eh_frame_hdr_entry) +
		offsetof(struct eh_frame_hdr_entry, fde_off);

	return eh_hdr_entry_addr(hdr->hdr_uaddr, foff_uaddr, fde_off,
				 hdr->table_enc, ws);
}

/**
 * cfi_parse_eh_frame_hdr_prefix() - Parse a version-1 .eh_frame_hdr prefix
 * @prefix: Buffer containing the first @prefix_len bytes of .eh_frame_hdr.
 * @prefix_len: Valid byte count in @prefix (at least 12).
 * @hdr_base: Virtual base address of the .eh_frame_hdr section/segment.
 * @hdr_size: Total size in bytes of the .eh_frame_hdr section/segment.
 * @ws: Target word size in bytes (4 or 8).
 * @out_hdr: Output validated search-table descriptor.
 *
 * Shared by both in-kernel (noinstr) and user-space header parsers. Validates
 * version 1, datarel|sdata4 or pcrel|sdata4 table encoding, bounded FDE count
 * (%DWARF_CFI_MAX_FDE_COUNT), and that the entire lookup table fits in
 * @hdr_size.
 *
 * Return: 0 on success, or -EINVAL / -EOVERFLOW if malformed or truncated.
 */
static __always_inline int
cfi_parse_eh_frame_hdr_prefix(const u8 *prefix, size_t prefix_len,
			      unsigned long hdr_base, size_t hdr_size,
			      u8 ws, struct dwarf_cfi_user_hdr *out_hdr)
{
	const size_t ent_sz = sizeof(struct eh_frame_hdr_entry);
	unsigned long fde_cnt_ul, table_off;
	u8 table_enc;

	if (hdr_size < 12 || prefix_len < 12 || (ws != 4 && ws != 8) ||
	    prefix[0] != 1)
		return -EINVAL;

	table_enc = prefix[3];
	if (table_enc != (DW_EH_PE_datarel | DW_EH_PE_sdata4) &&
	    table_enc != (DW_EH_PE_pcrel | DW_EH_PE_sdata4))
		return -EINVAL;

	if (likely(prefix[1] == (DW_EH_PE_pcrel | DW_EH_PE_sdata4) &&
		   prefix[2] == DW_EH_PE_udata4)) {
		fde_cnt_ul = cfi_get_u32(prefix + 8);
		table_off = 12;
	} else {
		struct dwarf_cfi_stream hs;
		unsigned long eh_ptr;
		int err;

		cfi_stream_init_kmem(&hs, prefix + 4, prefix_len - 4);
		hs.cur_base_addr = hdr_base + 4;

		err = cfi_read_encoded_ptr(&hs, prefix[1], ws, hdr_base,
					   &eh_ptr, /*is_user=*/false);
		if (err)
			return err;
		/* fde_count is a count, not an address: no pcrel/datarel */
		if ((prefix[2] & DW_EH_PE_ADJUST) != DW_EH_PE_abs)
			return -EINVAL;
		err = cfi_read_encoded_ptr(&hs, prefix[2], ws, hdr_base,
					   &fde_cnt_ul, /*is_user=*/false);
		if (err)
			return err;
		table_off = 4 + hs.pos;
	}

	if (!fde_cnt_ul || fde_cnt_ul > DWARF_CFI_MAX_FDE_COUNT)
		return -EINVAL;
	if (hdr_size - table_off < fde_cnt_ul * ent_sz)
		return -EINVAL;

	memset(out_hdr, 0, sizeof(*out_hdr));
	out_hdr->hdr_uaddr = hdr_base;
	out_hdr->table_uaddr = hdr_base + table_off;
	out_hdr->fde_cnt = (u32)fde_cnt_ul;
	out_hdr->table_enc = table_enc;
	return 0;
}

/**
 * dwarf_cfi_unwind_eh_frame_hdr() - Look up and evaluate kernel CFI via hdr
 * @hdr: Pointer to the kernel's .eh_frame_hdr section.
 * @hdr_size: Size in bytes of @hdr.
 * @eh_start: Start of the kernel's .eh_frame section.
 * @eh_end: End (exclusive) of the kernel's .eh_frame section.
 * @pc: Target kernel instruction pointer.
 * @arch: Target architecture DWARF register descriptor.
 * @out_row: Output Minimal DWARF unwind row at @pc.
 *
 * Performs an O(log N) binary search over the sorted version-1 .eh_frame_hdr
 * lookup table and evaluates the matching FDE in [@eh_start, @eh_end). Safe in
 * NMI and noinstr contexts.
 *
 * Return: 0 on success, -ENOENT if @pc is not covered by any FDE in @hdr, or
 * -EINVAL / -EOVERFLOW on invalid header or FDE encodings.
 */
noinstr int dwarf_cfi_unwind_eh_frame_hdr(const u8 *hdr, size_t hdr_size,
					  const u8 *eh_start, const u8 *eh_end,
					  unsigned long pc,
					  const struct dwarf_cfi_arch *arch,
					  struct dwarf_cfi_row *out_row)
{
	const size_t ent_sz = sizeof(struct eh_frame_hdr_entry);
	struct dwarf_cfi_user_hdr parsed;
	unsigned long fde_addr;
	const u8 *table, *fent;
	u32 lo, hi;
	int err;

	if (!hdr || !arch)
		return -EINVAL;

	err = cfi_parse_eh_frame_hdr_prefix(hdr, hdr_size, (unsigned long)hdr,
					    hdr_size, arch->ws, &parsed);
	if (err)
		return err;

	table = (const u8 *)parsed.table_uaddr;
	lo = 0;
	hi = parsed.fde_cnt;
	while (lo < hi) {
		u32 mid = lo + (hi - lo) / 2;
		const u8 *ent = table + (size_t)mid * ent_sz;
		s32 off = (s32)cfi_get_u32(ent);
		unsigned long e_pc = eh_hdr_entry_addr(parsed.hdr_uaddr,
						       (unsigned long)ent, off,
						       parsed.table_enc,
						       arch->ws);

		if (e_pc <= pc)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (!lo)
		return -ENOENT;

	fent = table + (size_t)(lo - 1) * ent_sz + 4;
	fde_addr = eh_hdr_fde_addr(&parsed, lo - 1, (s32)cfi_get_u32(fent),
				   arch->ws);

	return dwarf_cfi_eval_fde_kmem((const u8 *)fde_addr, eh_start, eh_end,
				       pc, arch, out_row);
}

/**
 * dwarf_cfi_parse_user_eh_frame_hdr() - Parse a user-space .eh_frame_hdr prefix
 * @hdr_uaddr: User virtual address of the binary's PT_GNU_EH_FRAME segment.
 * @hdr_size: Size in bytes of the PT_GNU_EH_FRAME segment.
 * @ws: User word size in bytes (4 or 8).
 * @out_hdr: Output validated search-table descriptor for caching across frames.
 *
 * Reads and validates the version-1 .eh_frame_hdr prefix (up to 28 bytes) once
 * so callers can cache @out_hdr and invoke dwarf_cfi_unwind_user_table()
 * without re-reading the header on every frame. Must be called in sleepable
 * task context (calls might_fault()).
 *
 * Return: 0 on success, -EFAULT on unmapped user memory, or -EINVAL /
 * -EOVERFLOW on invalid header encodings or truncated segments.
 */
int dwarf_cfi_parse_user_eh_frame_hdr(unsigned long hdr_uaddr,
				      size_t hdr_size, u8 ws,
				      struct dwarf_cfi_user_hdr *out_hdr)
{
	u8 hdr_prefix[28];
	size_t prefix_len;
	int err;

	might_fault();

	if (!hdr_uaddr || hdr_size < 12 || (ws != 4 && ws != 8) || !out_hdr)
		return -EINVAL;

	prefix_len = min_t(size_t, hdr_size, sizeof(hdr_prefix));
	if (copy_from_user(hdr_prefix, (const void __user *)hdr_uaddr, prefix_len))
		return -EFAULT;

	err = cfi_parse_eh_frame_hdr_prefix(hdr_prefix, prefix_len, hdr_uaddr,
					    hdr_size, ws, out_hdr);
	if (!err)
		kmsan_unpoison_memory(out_hdr, sizeof(*out_hdr));
	return err;
}

/**
 * dwarf_cfi_eval_user_fde() - Stream and evaluate a user-space FDE at @pc
 * @fde_uaddr: User virtual address of the FDE record selected from
 *             .eh_frame_hdr.
 * @pc: Target user instruction pointer to evaluate.
 * @arch: User architecture DWARF register descriptor (native or compat).
 * @out_row: Output Minimal DWARF unwind row at @pc.
 *
 * Reads the 8-byte FDE and parent CIE headers via copy_from_user(), enforces
 * %DWARF_CFI_MAX_FDE_LEN, %DWARF_CFI_MAX_CIE_DELTA, and %DWARF_CFI_MAX_CIE_LEN
 * bounds, initializes two %DWARF_CFI_WIN_SIZE stack-window streams, evaluates
 * the CIE and FDE via dwarf_cfi_eval_fde_streams(), and unpoisons @out_row for
 * KMSAN. Must be called in sleepable task context (caller runs might_fault()).
 *
 * Return: 0 on success, -ENOENT if @pc is outside the FDE's PC range, -EFAULT
 * on unmapped user memory, or -EINVAL / -EOVERFLOW on invalid CFI records.
 */
static int dwarf_cfi_eval_user_fde(unsigned long fde_uaddr, unsigned long pc,
				   const struct dwarf_cfi_arch *arch,
				   struct dwarf_cfi_row *out_row)
{
	struct dwarf_cfi_stream cie_s, fde_s;
	u8 cie_win[DWARF_CFI_WIN_SIZE], fde_win[DWARF_CFI_WIN_SIZE];
	u8 fde_hdr[8], cie_hdr[8];
	u32 fde_len, cie_delta, cie_len, cie_id;
	unsigned long cie_uaddr;
	int err;

	if (copy_from_user(fde_hdr, (const void __user *)fde_uaddr, sizeof(fde_hdr)))
		return -EFAULT;

	fde_len = cfi_get_u32(fde_hdr);
	cie_delta = cfi_get_u32(fde_hdr + 4);
	if (fde_len <= 4 || fde_len > DWARF_CFI_MAX_FDE_LEN ||
	    cie_delta < 4 || cie_delta > DWARF_CFI_MAX_CIE_DELTA)
		return -EINVAL;
	if (fde_uaddr + 4 < cie_delta)
		return -EINVAL;

	cie_uaddr = (fde_uaddr + 4) - cie_delta;
	if (copy_from_user(cie_hdr, (const void __user *)cie_uaddr, sizeof(cie_hdr)))
		return -EFAULT;

	cie_len = cfi_get_u32(cie_hdr);
	cie_id = cfi_get_u32(cie_hdr + 4);
	if (cie_id != 0 || cie_len <= 4 || cie_len > DWARF_CFI_MAX_CIE_LEN)
		return -EINVAL;

	err = cfi_stream_init_user(&cie_s, cie_uaddr + 8, cie_len - 4, cie_win);
	if (err)
		return err;
	err = cfi_stream_init_user(&fde_s, fde_uaddr + 8, fde_len - 4, fde_win);
	if (err)
		return err;

	err = dwarf_cfi_eval_fde_streams(&cie_s, &fde_s, pc, arch, out_row,
					 /*is_user=*/true);
	if (!err)
		kmsan_unpoison_memory(out_row, sizeof(*out_row));
	return err;
}

/**
 * dwarf_cfi_unwind_user_table() - Search a parsed user .eh_frame_hdr table
 * @hdr: Pre-validated user .eh_frame_hdr search-table descriptor.
 * @pc: Target user instruction pointer (typically state->ip - 1 for calls).
 * @signal_pc: Optional exact signal-trampoline PC (non-zero when @pc ==
 *             @signal_pc - 1). If the table entry immediately following
 *             @pc's entry starts exactly at @signal_pc, that FDE is tried
 *             first, avoiding a second binary search for signal trampolines
 *             that lack a leading NOP.
 * @arch: User architecture DWARF register descriptor (native or compat).
 * @out_row: Output Minimal DWARF unwind row at @signal_pc or @pc.
 *
 * Performs the O(log N) binary search over @hdr within a single
 * user_read_access_begin() / unsafe_get_user() window (falling back to
 * copy_from_user() only if @hdr->table_uaddr is unaligned), then streams the
 * matching FDE and its CIE through bounded 128-byte stack windows. Must be
 * called in sleepable task context (calls might_fault()).
 *
 * A handler returning into a signal trampoline that lacks a leading NOP
 * leaves the trampoline's first instruction as the return address, so
 * @pc = @signal_pc - 1 lands in whatever FDE precedes the trampoline. The
 * trampoline's FDE at @signal_pc is therefore evaluated first and accepted
 * only if its CIE carries the 'S' (signal frame) augmentation; otherwise (or
 * if it cannot be evaluated) the FDE covering @pc is used. Evaluating the
 * preceding FDE first would let a contiguous function, or a preceding FDE
 * that fails validation, shadow the trampoline.
 *
 * Return: 0 on success, -ENOENT if no FDE covers @pc (or signal @signal_pc),
 * -EFAULT on unmapped user memory, or -EINVAL / -EOVERFLOW on invalid data.
 */
int dwarf_cfi_unwind_user_table(const struct dwarf_cfi_user_hdr *hdr,
				unsigned long pc, unsigned long signal_pc,
				const struct dwarf_cfi_arch *arch,
				struct dwarf_cfi_row *out_row)
{
	const struct eh_frame_hdr_entry __user *table;
	const size_t ent_sz = sizeof(struct eh_frame_hdr_entry);
	unsigned long fde_uaddr = 0, sig_fde_uaddr = 0;
	bool have_sig_fde = false;
	u32 lo = 0, hi;
	int err;

	might_fault();

	if (!hdr || !arch || (arch->ws != 4 && arch->ws != 8) ||
	    !hdr->hdr_uaddr || !hdr->table_uaddr ||
	    !hdr->fde_cnt || hdr->fde_cnt > DWARF_CFI_MAX_FDE_COUNT)
		return -EINVAL;
	if (hdr->table_enc != (DW_EH_PE_datarel | DW_EH_PE_sdata4) &&
	    hdr->table_enc != (DW_EH_PE_pcrel | DW_EH_PE_sdata4))
		return -EINVAL;

	table = (const struct eh_frame_hdr_entry __user *)hdr->table_uaddr;
	hi = hdr->fde_cnt;

	if (likely(IS_ALIGNED(hdr->table_uaddr, sizeof(s32)))) {
		bool sig_hi_match = false;
		s32 fde_off;

		if (!user_read_access_begin(table, (size_t)hdr->fde_cnt * ent_sz))
			return -EFAULT;

		while (lo < hi) {
			u32 mid = lo + (hi - lo) / 2;
			unsigned long ent_uaddr = hdr->table_uaddr +
						  (size_t)mid * ent_sz;
			s32 start_off;
			unsigned long e_pc;

			unsafe_get_user(start_off, &table[mid].start_off, efault);
			start_off = (s32)cfi_get_u32((const u8 *)&start_off);
			e_pc = eh_hdr_entry_addr(hdr->hdr_uaddr, ent_uaddr,
						 start_off, hdr->table_enc,
						 arch->ws);
			if (e_pc <= pc) {
				lo = mid + 1;
			} else {
				sig_hi_match = signal_pc && e_pc == signal_pc;
				hi = mid;
			}
		}

		if (lo) {
			unsafe_get_user(fde_off, &table[lo - 1].fde_off, efault);
			fde_off = (s32)cfi_get_u32((const u8 *)&fde_off);
			fde_uaddr = eh_hdr_fde_addr(hdr, lo - 1, fde_off,
						    arch->ws);
		}
		if (sig_hi_match) {
			unsafe_get_user(fde_off, &table[lo].fde_off, efault);
			fde_off = (s32)cfi_get_u32((const u8 *)&fde_off);
			sig_fde_uaddr = eh_hdr_fde_addr(hdr, lo, fde_off,
							arch->ws);
			have_sig_fde = true;
		}

		user_read_access_end();
	} else {
		while (lo < hi) {
			u32 mid = lo + (hi - lo) / 2;
			unsigned long ent_uaddr = hdr->table_uaddr +
						  (size_t)mid * ent_sz;
			struct eh_frame_hdr_entry ent;
			unsigned long e_pc;

			if (copy_from_user(&ent, &table[mid], sizeof(ent)))
				return -EFAULT;

			ent.start_off = (s32)cfi_get_u32((const u8 *)&ent.start_off);
			ent.fde_off = (s32)cfi_get_u32((const u8 *)&ent.fde_off);
			e_pc = eh_hdr_entry_addr(hdr->hdr_uaddr, ent_uaddr,
						 ent.start_off, hdr->table_enc,
						 arch->ws);
			if (e_pc <= pc) {
				fde_uaddr = eh_hdr_fde_addr(hdr, mid,
							    ent.fde_off,
							    arch->ws);
				lo = mid + 1;
			} else {
				have_sig_fde = signal_pc && e_pc == signal_pc;
				if (have_sig_fde)
					sig_fde_uaddr = eh_hdr_fde_addr(hdr, mid,
									ent.fde_off,
									arch->ws);
				hi = mid;
			}
		}
	}

	/*
	 * Prefer an 'S' signal-frame FDE starting exactly at @signal_pc over
	 * the FDE covering @pc = @signal_pc - 1 (see the kernel-doc above).
	 * A non-signal FDE at @signal_pc means @pc is an ordinary return
	 * address (e.g. after a noreturn call ending the preceding function).
	 */
	if (have_sig_fde) {
		err = dwarf_cfi_eval_user_fde(sig_fde_uaddr, signal_pc, arch,
					      out_row);
		if (!err && out_row->signal)
			return 0;
	}

	if (lo)
		return dwarf_cfi_eval_user_fde(fde_uaddr, pc, arch, out_row);

	return -ENOENT;

efault:
	user_read_access_end();
	return -EFAULT;
}
