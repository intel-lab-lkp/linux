########################################################################
# Implement fast SHA-512 with SSSE3 instructions. (x86_64)
#
# Copyright (C) 2013 Intel Corporation.
# Copyright 2026 Google LLC
#
# Authors:
#     James Guilford <james.guilford@intel.com>
#     Kirk Yap <kirk.s.yap@intel.com>
#     David Cote <david.m.cote@intel.com>
#     Tim Chen <tim.c.chen@linux.intel.com>
#
# This software is available to you under a choice of one of two
# licenses.  You may choose to be licensed under the terms of the GNU
# General Public License (GPL) Version 2, available from the file
# COPYING in the main directory of this source tree, or the
# OpenIB.org BSD license below:
#
#     Redistribution and use in source and binary forms, with or
#     without modification, are permitted provided that the following
#     conditions are met:
#
#      - Redistributions of source code must retain the above
#        copyright notice, this list of conditions and the following
#        disclaimer.
#
#      - Redistributions in binary form must reproduce the above
#        copyright notice, this list of conditions and the following
#        disclaimer in the documentation and/or other materials
#        provided with the distribution.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
# EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
# MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
# NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS
# BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
# ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
# CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.
#
########################################################################
#
# This code is described in an Intel White-Paper:
# "Fast SHA-512 Implementations on Intel Architecture Processors"
#
# To find it, surf to http://www.intel.com/p/en_US/embedded
# and search for that title.
#
########################################################################

#include <linux/linkage.h>

.text

# Virtual Registers
# ARG1
digest =	%rdi
# ARG2
msg =		%rsi
# ARG3
msglen =	%rdx
T1 =		%rcx
T2 =		%r8
a_64 =		%r9
b_64 =		%r10
c_64 =		%r11
d_64 =		%r12
e_64 =		%r13
f_64 =		%r14
g_64 =		%r15
h_64 =		%rbx
tmp0 =		%rax
# Used in the rounds 14-77 loop, while digest and msglen are spilled
kptr =		%rdi	# Pointer to .L_K512[72]
toff =		%rdx	# 8*(t - 80), where W[t] is the first QWORD scheduled in the iteration.

XWK =		%xmm5	# {W[t]+K[t], W[t+1]+K[t+1]} for the next two rounds
# Rolling window of the last 16 message schedule QWORDs:
# XW0 = {W[t-16], W[t-15]}, ..., XW7 = {W[t-2], W[t-1]}
XW0 =		%xmm6
XW1 =		%xmm7
XW2 =		%xmm8
XW3 =		%xmm9
XW4 =		%xmm10
XW5 =		%xmm11
XW6 =		%xmm12
XW7 =		%xmm13
XBSWAP =	%xmm14	# .L_XMM_QWORD_BSWAP
XROR8 =		%xmm15	# .L_XMM_QWORD_ROR8

# Useful QWORD "arrays" for simpler memory references
# MSG, DIGEST, K_t are arrays

# Input message (arg2)
#define MSG(i)    8*i(msg)

# Output Digest (arg1)
#define DIGEST(i) 8*i(digest)

# SHA Constants (static mem)
#define K_t(i)    8*i+.L_K512(%rip)

# Add \mem to \reg, then copy the result back to \mem.
.macro addm mem reg
	add	\mem, \reg
	mov	\reg, \mem
.endm

.macro RotateXW
	# Rotate symbols XW0..XW7 left
	XWTMP = XW0
	XW0   = XW1
	XW1   = XW2
	XW2   = XW3
	XW3   = XW4
	XW4   = XW5
	XW5   = XW6
	XW6   = XW7
	XW7   = XWTMP
.endm

.macro RotateState
	# Rotate symbols a..h right
	TMP   = h_64
	h_64  = g_64
	g_64  = f_64
	f_64  = e_64
	e_64  = d_64
	d_64  = c_64
	c_64  = b_64
	b_64  = a_64
	a_64  = TMP
.endm

.macro SHA512_Round rnd

	# Compute Round \rnd
	.if ((\rnd) % 2) == 0
		movq	XWK, T2
	.else
		psrldq	$8, XWK
		movq	XWK, T2
	.endif
	mov	f_64, T1          # T1 = f
	mov	e_64, tmp0        # tmp = e
	xor	g_64, T1          # T1 = f ^ g
	ror	$23, tmp0 # 41    # tmp = e ror 23
	and	e_64, T1          # T1 = (f ^ g) & e
	xor	e_64, tmp0        # tmp = (e ror 23) ^ e
	xor	g_64, T1          # T1 = ((f ^ g) & e) ^ g = CH(e,f,g)
	add	T2, T1            # + W[t] + K[t] from message scheduler
	ror	$4, tmp0  # 18    # tmp = ((e ror 23) ^ e) ror 4
	xor	e_64, tmp0        # tmp = (((e ror 23) ^ e) ror 4) ^ e
	mov	a_64, T2          # T2 = a
	add	h_64, T1          # T1 = CH(e,f,g) + W[t] + K[t] + h
	ror	$14, tmp0 # 14    # tmp = ((((e ror23)^e)ror4)^e)ror14 = S1(e)
	add	tmp0, T1          # T1 = CH(e,f,g) + W[t] + K[t] + h + S1(e)
	mov	a_64, tmp0        # tmp = a
	xor	c_64, T2          # T2 = a ^ c
	and	c_64, tmp0        # tmp = a & c
	and	b_64, T2          # T2 = (a ^ c) & b
	xor	tmp0, T2          # T2 = ((a ^ c) & b) ^ (a & c) = Maj(a,b,c)
	mov	a_64, tmp0        # tmp = a
	ror	$5, tmp0 # 39     # tmp = a ror 5
	xor	a_64, tmp0        # tmp = (a ror 5) ^ a
	add	T1, d_64          # e(next_state) = d + T1
	ror	$6, tmp0 # 34     # tmp = ((a ror 5) ^ a) ror 6
	xor	a_64, tmp0        # tmp = (((a ror 5) ^ a) ror 6) ^ a
	ror	$28, tmp0 # 28    # tmp = ((((a ror5)^a)ror6)^a)ror28 = S0(a)
	add	tmp0, T2          # T2 = Maj(a,b,c) + S0(a)
	lea	(T1, T2), h_64    # a(next_state) = T1 + Maj(a,b,c) + S0(a)
	RotateState
.endm

.macro SHA512_2Sched_2Round_sse offset

	# Compute rounds t-2 and t-1
	# Compute message schedule QWORDS t and t+1
	# where t = 80 + (toff + \offset) / 8

	#   Two rounds are computed based on the values for K[t-2]+W[t-2] and
	# K[t-1]+W[t-1] which were previously stored in XWK by the message
	# scheduler.
	#   The two new schedule QWORDS are stored in XW0 (which previously held
	# W[t-16] and W[t-15], and is rotated to XW7 at the end of the macro).
	# They are then added to their respective SHA512 constants at
	# (\offset + 64)(kptr, toff) and (\offset + 72)(kptr, toff) and stored in XWK.
	#   For brevity, the comments following vectored instructions only refer to
	# the first of a pair of QWORDS.
	# Eg. XW7=W[t-2] really means XW7={W[t-2]|W[t-1]}
	#   The computation of the message schedule and the rounds are tightly
	# stitched to take advantage of instruction-level parallelism.

	movq	XWK, T2
	mov	f_64, T1
	movdqa	XW1, %xmm2		    # XMM2 = W[t-14]
	xor	g_64, T1
	and	e_64, T1
	movdqa	XW7, %xmm0		    # XMM0 = W[t-2]
	xor	g_64, T1
	add	T2, T1
	palignr	$8, XW0, %xmm2		    # XMM2 = W[t-15]
	mov	e_64, tmp0
	ror	$23, tmp0 # 41
	movdqa	%xmm2, %xmm3	            # XMM3 = W[t-15]
	xor	e_64, tmp0
	ror	$4, tmp0 # 18
	psrlq	$61-19, %xmm0		    # XMM0 = W[t-2] >> 42
	xor	e_64, tmp0
	ror	$14, tmp0 # 14
	pshufb	XROR8, %xmm3		    # XMM3 = W[t-15] ror 8
	add	h_64, T1
	add	tmp0, T1
	pxor	XW7, %xmm0		    # XMM0 = (W[t-2] >> 42) ^ W[t-2]
	mov	a_64, T2
	xor	c_64, T2
	movdqa	%xmm2, %xmm4		    # XMM4 = W[t-15]
	and	b_64, T2
	mov	a_64, tmp0
	psrlq	$(19-6), %xmm0		    # XMM0 = ((W[t-2]>>42)^W[t-2])>>13
	and	c_64, tmp0
	xor	tmp0, T2
	psllq	$63, %xmm4		    # XMM4 = W[t-15] << 63
	mov	a_64, tmp0
	ror	$5, tmp0 # 39
	pxor	XW7, %xmm0		    # XMM0 = (((W[t-2]>>42)^W[t-2])>>13)^W[t-2]
	xor	a_64, tmp0
	ror	$6, tmp0 # 34
	psrlq	$1, %xmm2		    # XMM2 = W[t-15] >> 1
	xor	a_64, tmp0
	ror	$28, tmp0 # 28
	psrlq	$6, %xmm0                   # XMM0 = ((((W[t-2]>>42)^W[t-2])>>13)^W[t-2])>>6
	add	tmp0, T2
	add	T1, d_64
	pxor	%xmm4, %xmm3                # XMM3 = (W[t-15] ror 8) ^ (W[t-15] << 63)
	lea	(T1, T2), h_64
	RotateState
	psrldq	$8, XWK
	movq	XWK, T2
	movdqa	XW7, %xmm1		    # XMM1 = W[t-2]
	mov	f_64, T1
	xor	g_64, T1
	pxor	%xmm2, %xmm3		    # XMM3 = (W[t-15] ror 8) ^ (W[t-15] ror 1)
	and	e_64, T1
	xor	g_64, T1
	psllq	$(64-19)-(64-61) , %xmm1    # XMM1 = W[t-2] << 42
	add	T2, T1
	mov	e_64, tmp0
	psrlq	$6, %xmm2		    # XMM2 = W[t-15] >> 7
	ror	$23, tmp0 # 41
	xor	e_64, tmp0
	pxor	XW7, %xmm1		    # XMM1 = (W[t-2] << 42)^W[t-2]
	ror	$4, tmp0 # 18
	xor	e_64, tmp0
	pxor	%xmm2, %xmm3		    # XMM3 = s0(W[t-15])
	ror	$14, tmp0 # 14
	add	h_64, T1
	psllq	$(64-61), %xmm1		    # XMM1 = ((W[t-2] << 42)^W[t-2])<<3
	add	tmp0, T1
	mov	a_64, T2
	xor	c_64, T2
	and	b_64, T2
	pxor	%xmm1, %xmm0		    # XMM0 = s1(W[t-2])
	mov	a_64, tmp0
	and	c_64, tmp0
	movdqa	XW5, %xmm1		    # XMM1 = W[t-6]
	xor	tmp0, T2
	mov	a_64, tmp0
	paddq	%xmm3, %xmm0		    # XMM0 = s1(W[t-2]) + s0(W[t-15])
	ror	$5, tmp0 # 39
	palignr	$8, XW4, %xmm1		    # XMM1 = W[t-7]
	xor	a_64, tmp0
	paddq	XW0, %xmm0		    # XMM0 = s1(W[t-2]) + s0(W[t-15]) + W[t-16]
	ror	$6, tmp0 # 34
	paddq	%xmm1, %xmm0		    # XMM0 = s1(W[t-2]) + W[t-7] + s0(W[t-15]) + W[t-16]
	xor	a_64, tmp0
	movdqa	%xmm0, XW0		    # Store scheduled qwords
	ror	$28, tmp0 # 28
	paddq	(\offset + 64)(kptr, toff), %xmm0  # Compute W[t]+K[t]
	add	tmp0, T2
	movdqa	%xmm0, XWK		    # Save W[t]+K[t] for next rounds
	add	T1, d_64
	lea	(T1, T2), h_64
	RotateState
	RotateXW
.endm

########################################################################
# void sha512_transform_ssse3(struct sha512_block_state *state,
#			      const u8 *data, size_t nblocks);
# Purpose: Updates the SHA512 digest stored at "state" with the message
# stored in "data".
# The size of the message pointed to by "data" must be an integer multiple
# of SHA512 message blocks.
# "nblocks" is the message length in SHA512 blocks.  Must be >= 1.
########################################################################
SYM_FUNC_START(sha512_transform_ssse3)

	# Save GPRs
	push	%rbx
	push	%r12
	push	%r13
	push	%r14
	push	%r15

	# Spill digest and msglen to free up %rdi and %rdx for kptr and toff.
	push	msglen
	push	digest

	movdqa	.L_XMM_QWORD_BSWAP(%rip), XBSWAP
	movdqa	.L_XMM_QWORD_ROR8(%rip), XROR8

	# Load state variables
	mov	DIGEST(0), a_64
	mov	DIGEST(1), b_64
	mov	DIGEST(2), c_64
	mov	DIGEST(3), d_64
	mov	DIGEST(4), e_64
	mov	DIGEST(5), f_64
	mov	DIGEST(6), g_64
	mov	DIGEST(7), h_64

.Lupdateblock:

	# Rounds 0 - 13: BSWAP W[0..15] into XW0..XW7 and compute rounds 0..13.
	movdqu	MSG(0), XW0
	pshufb	XBSWAP, XW0	# BSWAP
	movdqa	XW0, XWK
	paddq	K_t(0), XWK	# Compute W[0..1]+K[0..1]
	t = 2
	.irp reg, XW1,XW2,XW3,XW4,XW5,XW6,XW7
		movdqu	MSG(t), \reg
		pshufb	XBSWAP, \reg	# BSWAP
		SHA512_Round (t-2)	# Round t-2
		movdqa	\reg, %xmm0
		paddq	K_t(t), %xmm0	# Compute W[t]+K[t]
		SHA512_Round (t-1)	# Round t-1
		movdqa	%xmm0, XWK	# Save W[t]+K[t] for next rounds
		t = t+2
	.endr

	# Rounds 14 - 77: Schedule W[16..79] and compute rounds 14..77,
	# rolled into 8 iterations of 8 rounds each.  Unrolling to 16 rounds per
	# iteration would avoid the register swap below, but 8 rounds per
	# iteration saves ~1.1 KB of code size, which is worthwhile for this
	# fallback implementation and improves I-cache residency.
	lea	.L_K512+72*8(%rip), kptr
	mov	$-(80-16)*8, toff

.align 16
.Lsched_loop:
	SHA512_2Sched_2Round_sse 0
	SHA512_2Sched_2Round_sse 16
	SHA512_2Sched_2Round_sse 32
	SHA512_2Sched_2Round_sse 48

	# Swap XW0..XW3 (%xmm10..%xmm13) and XW4..XW7 (%xmm6..%xmm9) so the
	# rolling window is back in %xmm6..%xmm13 for the next 8-round iteration.
	movdqa	%xmm6, %xmm0
	movdqa	%xmm7, %xmm1
	movdqa	%xmm8, %xmm2
	movdqa	%xmm9, %xmm3
	movdqa	%xmm10, %xmm6
	movdqa	%xmm11, %xmm7
	movdqa	%xmm12, %xmm8
	movdqa	%xmm13, %xmm9
	movdqa	%xmm0, %xmm10
	movdqa	%xmm1, %xmm11
	movdqa	%xmm2, %xmm12
	movdqa	%xmm3, %xmm13
	.rept 4
		RotateXW
	.endr

	add	$8*8, toff
	jnz	.Lsched_loop

	# Compute last 2 Rounds
	SHA512_Round 78
	SHA512_Round 79

	# Update digest
	mov	0(%rsp), digest
	addm	DIGEST(0), a_64
	addm	DIGEST(1), b_64
	addm	DIGEST(2), c_64
	addm	DIGEST(3), d_64
	addm	DIGEST(4), e_64
	addm	DIGEST(5), f_64
	addm	DIGEST(6), g_64
	addm	DIGEST(7), h_64

	# Decrement msglen, and advance to next message block if needed
	add	$16*8, msg
	decq	8(%rsp)
	jnz	.Lupdateblock

	# Skip over digest and msglen
	add	$16, %rsp

	# Restore GPRs
	pop	%r15
	pop	%r14
	pop	%r13
	pop	%r12
	pop	%rbx

	RET
SYM_FUNC_END(sha512_transform_ssse3)

########################################################################
### Binary Data

.section	.rodata.cst16.XMM_QWORD_BSWAP, "aM", @progbits, 16
.align 16
# Mask for byte-swapping a couple of qwords in an XMM register using pshufb.
.L_XMM_QWORD_BSWAP:
	.octa 0x08090a0b0c0d0e0f0001020304050607

.section	.rodata.cst16.XMM_QWORD_ROR8, "aM", @progbits, 16
.align 16
# Mask for rotating each qword in an XMM register right by 8 bits using pshufb.
.L_XMM_QWORD_ROR8:
	.octa 0x080f0e0d0c0b0a090007060504030201

# Mergeable 640-byte rodata section. This allows linker to merge the table
# with other, exactly the same 640-byte fragment of another rodata section
# (if such section exists).
.section	.rodata.cst640.K512, "aM", @progbits, 640
.align 64
# K[t] used in SHA512 hashing
.L_K512:
	.quad 0x428a2f98d728ae22,0x7137449123ef65cd
	.quad 0xb5c0fbcfec4d3b2f,0xe9b5dba58189dbbc
	.quad 0x3956c25bf348b538,0x59f111f1b605d019
	.quad 0x923f82a4af194f9b,0xab1c5ed5da6d8118
	.quad 0xd807aa98a3030242,0x12835b0145706fbe
	.quad 0x243185be4ee4b28c,0x550c7dc3d5ffb4e2
	.quad 0x72be5d74f27b896f,0x80deb1fe3b1696b1
	.quad 0x9bdc06a725c71235,0xc19bf174cf692694
	.quad 0xe49b69c19ef14ad2,0xefbe4786384f25e3
	.quad 0x0fc19dc68b8cd5b5,0x240ca1cc77ac9c65
	.quad 0x2de92c6f592b0275,0x4a7484aa6ea6e483
	.quad 0x5cb0a9dcbd41fbd4,0x76f988da831153b5
	.quad 0x983e5152ee66dfab,0xa831c66d2db43210
	.quad 0xb00327c898fb213f,0xbf597fc7beef0ee4
	.quad 0xc6e00bf33da88fc2,0xd5a79147930aa725
	.quad 0x06ca6351e003826f,0x142929670a0e6e70
	.quad 0x27b70a8546d22ffc,0x2e1b21385c26c926
	.quad 0x4d2c6dfc5ac42aed,0x53380d139d95b3df
	.quad 0x650a73548baf63de,0x766a0abb3c77b2a8
	.quad 0x81c2c92e47edaee6,0x92722c851482353b
	.quad 0xa2bfe8a14cf10364,0xa81a664bbc423001
	.quad 0xc24b8b70d0f89791,0xc76c51a30654be30
	.quad 0xd192e819d6ef5218,0xd69906245565a910
	.quad 0xf40e35855771202a,0x106aa07032bbd1b8
	.quad 0x19a4c116b8d2d0c8,0x1e376c085141ab53
	.quad 0x2748774cdf8eeb99,0x34b0bcb5e19b48a8
	.quad 0x391c0cb3c5c95a63,0x4ed8aa4ae3418acb
	.quad 0x5b9cca4f7763e373,0x682e6ff3d6b2b8a3
	.quad 0x748f82ee5defb2fc,0x78a5636f43172f60
	.quad 0x84c87814a1f0ab72,0x8cc702081a6439ec
	.quad 0x90befffa23631e28,0xa4506cebde82bde9
	.quad 0xbef9a3f7b2c67915,0xc67178f2e372532b
	.quad 0xca273eceea26619c,0xd186b8c721c0c207
	.quad 0xeada7dd6cde0eb1e,0xf57d4f7fee6ed178
	.quad 0x06f067aa72176fba,0x0a637dc5a2c898a6
	.quad 0x113f9804bef90dae,0x1b710b35131c471b
	.quad 0x28db77f523047d84,0x32caab7b40c72493
	.quad 0x3c9ebe0a15c9bebc,0x431d67c49c100d4c
	.quad 0x4cc5d4becb3e42b6,0x597f299cfc657e2a
	.quad 0x5fcb6fab3ad6faec,0x6c44198c4a475817
