/* inffast.h -- header to use inffast.c
 * Copyright (C) 1995-2003 Mark Adler
 * For conditions of distribution and use, see copyright notice in zlib.h
 */

/* WARNING: this file should *not* be used by applications. It is
   part of the implementation of the compression library and is
   subject to change. Applications should only use zlib.h.
 */

/*
 * On machines with efficient unaligned access, inflate_fast() first runs a
 * loop that refills the bit buffer eight bytes at a time on 64-bit machines,
 * or four bytes at a time on 32-bit ones, and copies matches eight or sixteen
 * bytes at a time.  The test is on the compiler's long rather than
 * CONFIG_64BIT because some pre-boot code is built as 32-bit code for a
 * 64-bit kernel (the powerpc boot wrapper of a big-endian kernel).
 */
#if defined(CONFIG_HAVE_EFFICIENT_UNALIGNED_ACCESS) && __SIZEOF_LONG__ == 8
#define INFLATE_FAST64
#elif defined(CONFIG_HAVE_EFFICIENT_UNALIGNED_ACCESS) && __SIZEOF_LONG__ == 4
#define INFLATE_FAST32
#endif

void inflate_fast (z_streamp strm, unsigned start);
