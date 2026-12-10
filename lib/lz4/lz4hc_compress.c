// SPDX-License-Identifier: GPL-2.0-only OR BSD-2-Clause
/*
 * Copyright (C) 2011 - 2016, Yann Collet.
 * Copyright (C) 2016, Sven Schmidt <4sschmid@informatik.uni-hamburg.de>
 * Copyright (c) 2026 Samsung Electronics Co., Ltd.
 * Author: Michal Wilczynski <m.wilczynski@samsung.com>
 *
 * LZ4 HC compressor -- kernel entry points
 *
 * The compressor is upstream's, in the verbatim lz4hc.c included below.
 * LZ4_compress_HC() takes the kernel's trailing wrkmem argument and forwards
 * to LZ4_compress_HC_extStateHC_fastReset(); the level-taking entry points
 * initialise the state at the size its level needs (see lz4hc_state_size()).
 */

#include "lz4_deps.h"

/* lz4hc.c includes lz4.c with LZ4_COMMONDEFS_ONLY, which stops short of
 * LZ4_compressBound().  Supply it for lz4hc.c's internal use.
 */
static int LZ4_compressBound(int isize)
{
	return LZ4_COMPRESSBOUND(isize);
}

#include "upstream/lz4hc.c"

/* Upstream's short helper macros; MIN and MAX clash with <linux/minmax.h>. */
#undef MIN
#undef MAX
#undef KB
#undef MB
#undef GB

#include "lz4_kernel_api.h"
#include <linux/bug.h>
#include <linux/export.h>
#include <linux/module.h>

/* Catch any divergence from upstream's layout at build time. */
static_assert(sizeof(LZ4_streamHC_t) == LZ4_STREAMHC_MINSIZE);
static_assert(LZ4_STREAMHC_MINSIZE == 262200); /* LZ4HC_MEM_COMPRESS */
static_assert(LZ4_STREAMHC_EXTSIZE == 327784); /* LZ4HC_MEM_COMPRESS_OPT */

/* Levels >= LZ4HC_CLEVEL_OPT_MIN (10) use the optimal parser, which needs
 * a ~64K workspace: too big for a kernel stack, and the heap mode lz4_deps.h
 * selects allocates nothing.  Upstream takes it from after the state when
 * the state was initialised at LZ4_STREAMHC_EXTSIZE bytes, which callers
 * allocate for those levels by lz4hc_mem_compress(), so initialise it so.
 * Levels 3..9 keep their meaning; 1 and 2 are upstream's lz4mid, faster and
 * weaker than the shallow hash chain the fork used for them, and levels
 * above 12 compress as 12.
 */
static size_t lz4hc_state_size(int compressionLevel)
{
	if (compressionLevel >= LZ4HC_CLEVEL_OPT_MIN)
		return LZ4_STREAMHC_EXTSIZE;

	return sizeof(LZ4_streamHC_t);
}

/* LZ4_initStreamHC() returns NULL for a misaligned state, and leaves it
 * uninitialised.  Warn, and fail the call or skip the reset.
 */
static bool lz4hc_state_misaligned(const void *state)
{
	return WARN_ON_ONCE(!LZ4_isAligned(state, LZ4_streamHC_t_alignment()));
}

int LZ4_compress_HC(const char *src, char *dst, int srcSize, int dstCapacity,
		    int compressionLevel, void *wrkmem)
{
	LZ4_streamHC_t *state;

	if (lz4hc_state_misaligned(wrkmem))
		return 0;

	state = LZ4_initStreamHC(wrkmem, lz4hc_state_size(compressionLevel));
	if (!state)
		return 0;

	return LZ4_compress_HC_extStateHC_fastReset(state, src, dst, srcSize,
						    dstCapacity,
						    compressionLevel);
}
EXPORT_SYMBOL(LZ4_compress_HC);

void LZ4_resetStreamHC(LZ4_streamHC_t *streamHCPtr, int compressionLevel)
{
	if (lz4hc_state_misaligned(streamHCPtr))
		return;

	if (LZ4_initStreamHC(streamHCPtr, lz4hc_state_size(compressionLevel)))
		LZ4_setCompressionLevel(streamHCPtr, compressionLevel);
}
EXPORT_SYMBOL(LZ4_resetStreamHC);

int LZ4_loadDictHC(LZ4_streamHC_t *streamHCPtr, const char *dictionary,
		   int dictSize)
{
	return __lz4_loadDictHC(streamHCPtr, dictionary, dictSize);
}
EXPORT_SYMBOL(LZ4_loadDictHC);

int LZ4_compress_HC_continue(LZ4_streamHC_t *streamHCPtr, const char *src,
			     char *dst, int srcSize, int maxDstSize)
{
	return __lz4_compress_HC_continue(streamHCPtr, src, dst, srcSize,
					  maxDstSize);
}
EXPORT_SYMBOL(LZ4_compress_HC_continue);

int LZ4_saveDictHC(LZ4_streamHC_t *streamHCPtr, char *safeBuffer,
		   int maxDictSize)
{
	return __lz4_saveDictHC(streamHCPtr, safeBuffer, maxDictSize);
}
EXPORT_SYMBOL(LZ4_saveDictHC);

MODULE_LICENSE("Dual BSD/GPL");
MODULE_DESCRIPTION("LZ4 HC compressor");
