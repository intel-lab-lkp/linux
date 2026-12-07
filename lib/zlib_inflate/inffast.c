/* inffast.c -- fast decoding
 * Copyright (C) 1995-2004 Mark Adler
 * For conditions of distribution and use, see copyright notice in zlib.h
 */

#include <linux/zutil.h>
#include "inftrees.h"
#include "inflate.h"
#include "inffast.h"

#ifndef ASMINF

union uu {
	unsigned short us;
	unsigned char b[2];
};

/* Endian independent version */
static inline unsigned short
get_unaligned16(const unsigned short *p)
{
	union uu  mm;
	unsigned char *b = (unsigned char *)p;

	mm.b[0] = b[0];
	mm.b[1] = b[1];
	return mm.us;
}

#if defined(INFLATE_FAST64) || defined(INFLATE_FAST32)
/*
 * Copy len >= 1 bytes from dist bytes back in the output to out, and return
 * out + len.  It may write up to fifteen bytes after out + len, so the caller
 * must have that room.
 */
static __always_inline unsigned char *copy_back(unsigned char *out,
						unsigned int dist,
						unsigned int len)
{
	const unsigned char *from = out - dist;
	unsigned char *stop = out + len;

	if (dist >= 16) {		/* sixteen at a time, no overlap */
		do {
			__builtin_memcpy(out, from, 16);
			out += 16;
			from += 16;
		} while (out < stop);
	} else if (dist >= 8) {		/* eight at a time, no overlap */
		do {
			__builtin_memcpy(out, from, 8);
			out += 8;
			from += 8;
		} while (out < stop);
	} else if (dist == 1) {		/* a run of one byte */
		unsigned long run = *from * (~0UL / 0xff);

		do {
			__builtin_memcpy(out, &run, sizeof(run));
			if (sizeof(run) == 4)
				__builtin_memcpy(out + 4, &run, 4);
			out += 8;
		} while (out < stop);
	} else {
		/*
		 * Distances 2 to 7: eight bytes per step, of which the
		 * first dist are right; the next step rewrites the rest.
		 */
		do {
			unsigned long long v;

			__builtin_memcpy(&v, from, 8);
			__builtin_memcpy(out, &v, 8);
			out += dist;
			from += dist;
		} while (out < stop);
	}
	return stop;
}
#endif

#ifdef INFLATE_FAST64
/*
 * The eight bytes at p as a little-endian number.  __builtin_memcpy() keeps
 * the load inline where the pre-boot code builds with -fno-builtin.
 */
static __always_inline unsigned long load64_le(const unsigned char *p)
{
	unsigned long v;

	__builtin_memcpy(&v, p, sizeof(v));
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
	v = __builtin_bswap64(v);
#endif
	return v;
}

/*
 * Input and output that each iteration of inflate_fast64() may use: two
 * refills of eight bytes (the first advancing by up to seven), and up to two
 * literals followed by a match of up to 258 bytes, which copy_back() may
 * overrun by up to fifteen.
 */
#define FAST64_IN	16
#define FAST64_OUT	(2 + 258 + 15)

/*
 * Decode with a 64-bit bit buffer while FAST64_IN bytes of input and
 * FAST64_OUT bytes of output space remain.  The buffer is refilled once per
 * length/distance pair or per up to three literals, so each literal/length
 * code starts with at least 56 bits in it, enough for a length/distance pair
 * (at most 48 bits).  Returns at the end of a block, on an error, or at those
 * limits, with fewer than eight bits in the buffer; inflate_fast()'s
 * byte-wise loop then continues.
 */
static __always_inline void inflate_fast64(z_streamp strm,
					   struct inflate_state *state,
					   unsigned char *beg,
					   const unsigned char **inp,
					   unsigned char **outp,
					   unsigned long *holdp,
					   unsigned int *bitsp)
{
	const unsigned char *in = *inp;
	unsigned char *out = *outp;
	unsigned long hold = *holdp;
	unsigned int bits = *bitsp;
	const unsigned char *last = in + (strm->avail_in - FAST64_IN);
	unsigned char *end = out + (strm->avail_out - FAST64_OUT);
	const code *lcode = state->lencode;
	const code *dcode = state->distcode;
	unsigned long lmask = (1UL << state->lenbits) - 1;
	unsigned long dmask = (1UL << state->distbits) - 1;
	const code *here;
	const unsigned char *from;
	unsigned int op, len, dist;

	do {
		hold |= load64_le(in) << bits;
		in += (63 - bits) >> 3;
		bits |= 56;
		here = lcode + (hold & lmask);
		if (here->op == 0) {	/* up to three literals per refill */
			hold >>= here->bits;
			bits -= here->bits;
			*out++ = (unsigned char)here->val;
			here = lcode + (hold & lmask);
			if (here->op == 0) {
				hold >>= here->bits;
				bits -= here->bits;
				*out++ = (unsigned char)here->val;
				here = lcode + (hold & lmask);
				if (here->op == 0) {
					hold >>= here->bits;
					bits -= here->bits;
					*out++ = (unsigned char)here->val;
					continue;
				}
			}
			hold |= load64_le(in) << bits;	/* 56 bits for a pair */
			in += (63 - bits) >> 3;
			bits |= 56;
		}
dolen:
		op = here->bits;
		hold >>= op;
		bits -= op;
		op = here->op;
		if (op == 0) {				/* literal */
			*out++ = (unsigned char)here->val;
		} else if (op & 16) {			/* length base */
			len = here->val;
			op &= 15;			/* number of extra bits */
			len += (unsigned int)hold & ((1U << op) - 1);
			hold >>= op;
			bits -= op;
			here = dcode + (hold & dmask);
dodist:
			op = here->bits;
			hold >>= op;
			bits -= op;
			op = here->op;
			if (op & 16) {			/* distance base */
				dist = here->val;
				op &= 15;		/* number of extra bits */
				dist += (unsigned int)hold & ((1U << op) - 1);
#ifdef INFLATE_STRICT
				if (dist > state->dmax) {
					strm->msg = (char *)"invalid distance too far back";
					state->mode = BAD;
					break;
				}
#endif
				hold >>= op;
				bits -= op;
				op = (unsigned int)(out - beg);	/* max distance in output */
				if (dist <= op) {
					out = copy_back(out, dist, len);
					continue;
				}
				op = dist - op;		/* distance back in window */
				if (op > state->whave) {
					strm->msg = (char *)"invalid distance too far back";
					state->mode = BAD;
					break;
				}
				from = state->window;
				if (state->write == 0) {	/* very common case */
					from += state->wsize - op;
				} else if (state->write < op) {	/* wrap around window */
					from += state->wsize + state->write - op;
					op -= state->write;
					if (op < len) {	/* end of window, then start */
						memcpy(out, from, op);
						out += op;
						len -= op;
						from = state->window;
						op = state->write;
					}
				} else {			/* contiguous in window */
					from += state->write - op;
				}
				if (op > len)
					op = len;
				memcpy(out, from, op);
				out += op;
				len -= op;
				if (len)			/* rest from output */
					out = copy_back(out, dist, len);
			} else if ((op & 64) == 0) {	/* 2nd level distance code */
				here = dcode + here->val + (hold & ((1U << op) - 1));
				goto dodist;
			} else {
				strm->msg = (char *)"invalid distance code";
				state->mode = BAD;
				break;
			}
		} else if ((op & 64) == 0) {		/* 2nd level length code */
			here = lcode + here->val + (hold & ((1U << op) - 1));
			goto dolen;
		} else {
			if (op & 32) {			/* end-of-block */
				state->mode = TYPE;
			} else {
				strm->msg = (char *)"invalid literal/length code";
				state->mode = BAD;
			}
			break;
		}
	} while (in <= last && out <= end);

	/* return the whole bytes not used, leaving fewer than eight bits */
	len = bits >> 3;
	in -= len;
	bits -= len << 3;
	*inp = in;
	*outp = out;
	*holdp = hold & ((1UL << bits) - 1);
	*bitsp = bits;
}
#endif /* INFLATE_FAST64 */

#ifdef INFLATE_FAST32
/*
 * The four bytes at p as a little-endian number.  __builtin_memcpy() keeps
 * the load inline where the pre-boot code builds with -fno-builtin.
 */
static __always_inline unsigned int load32_le(const unsigned char *p)
{
	unsigned int v;

	__builtin_memcpy(&v, p, sizeof(v));
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
	v = __builtin_bswap32(v);
#endif
	return v;
}

/*
 * Input and output that each iteration of inflate_fast32() may use: three
 * refills of four bytes (the first two advancing by up to three each), and
 * up to two literals or a match of up to 258 bytes, which copy_back() may
 * overrun by up to fifteen.
 */
#define FAST32_IN	11
#define FAST32_OUT	(258 + 15)

/* two literals from the root table fit in the 24 bits of a refill */
#if 2 * LENBITS > 24
#error "LENBITS is too large for inflate_fast32()"
#endif

/*
 * Decode with a 32-bit bit buffer while FAST32_IN bytes of input and
 * FAST32_OUT bytes of output space remain.  A refill leaves at least 24 bits
 * in the buffer, enough for a literal/length code and its extra bits (at most
 * 20) or for a distance code (at most 15).  So the distance code gets its own
 * refill, and its extra bits another when too few bits are left for them.
 * Returns at the end of a block, on an error, or at those limits, with fewer
 * than eight bits in the buffer; inflate_fast()'s byte-wise loop then
 * continues.
 */
static __always_inline void inflate_fast32(z_streamp strm,
					   struct inflate_state *state,
					   unsigned char *beg,
					   const unsigned char **inp,
					   unsigned char **outp,
					   unsigned long *holdp,
					   unsigned int *bitsp)
{
	const unsigned char *in = *inp;
	unsigned char *out = *outp;
	unsigned int hold = *holdp;
	unsigned int bits = *bitsp;
	const unsigned char *last = in + (strm->avail_in - FAST32_IN);
	unsigned char *end = out + (strm->avail_out - FAST32_OUT);
	const code *lcode = state->lencode;
	const code *dcode = state->distcode;
	unsigned int lmask = (1U << state->lenbits) - 1;
	unsigned int dmask = (1U << state->distbits) - 1;
	const code *here;
	const unsigned char *from;
	unsigned int op, len, dist;

	do {
		hold |= load32_le(in) << bits;
		in += (31 - bits) >> 3;
		bits |= 24;
		here = lcode + (hold & lmask);
		if (here->op == 0) {	/* a literal, and maybe a second */
			hold >>= here->bits;
			bits -= here->bits;
			*out++ = (unsigned char)here->val;
			here = lcode + (hold & lmask);
			if (here->op == 0) {
				hold >>= here->bits;
				bits -= here->bits;
				*out++ = (unsigned char)here->val;
			}
			continue;
		}
dolen:
		op = here->bits;
		hold >>= op;
		bits -= op;
		op = here->op;
		if (op == 0) {				/* literal */
			*out++ = (unsigned char)here->val;
		} else if (op & 16) {			/* length base */
			len = here->val;
			op &= 15;			/* number of extra bits */
			len += hold & ((1U << op) - 1);
			hold >>= op;
			bits -= op;
			hold |= load32_le(in) << bits;	/* for the distance code */
			in += (31 - bits) >> 3;
			bits |= 24;
			here = dcode + (hold & dmask);
dodist:
			op = here->bits;
			hold >>= op;
			bits -= op;
			op = here->op;
			if (op & 16) {			/* distance base */
				dist = here->val;
				op &= 15;		/* number of extra bits */
				if (bits < op) {	/* for long distances */
					hold |= load32_le(in) << bits;
					in += (31 - bits) >> 3;
					bits |= 24;
				}
				dist += hold & ((1U << op) - 1);
#ifdef INFLATE_STRICT
				if (dist > state->dmax) {
					strm->msg = (char *)"invalid distance too far back";
					state->mode = BAD;
					break;
				}
#endif
				hold >>= op;
				bits -= op;
				op = (unsigned int)(out - beg);	/* max distance in output */
				if (dist <= op) {
					out = copy_back(out, dist, len);
					continue;
				}
				op = dist - op;		/* distance back in window */
				if (op > state->whave) {
					strm->msg = (char *)"invalid distance too far back";
					state->mode = BAD;
					break;
				}
				from = state->window;
				if (state->write == 0) {	/* very common case */
					from += state->wsize - op;
				} else if (state->write < op) {	/* wrap around window */
					from += state->wsize + state->write - op;
					op -= state->write;
					if (op < len) {	/* end of window, then start */
						memcpy(out, from, op);
						out += op;
						len -= op;
						from = state->window;
						op = state->write;
					}
				} else {			/* contiguous in window */
					from += state->write - op;
				}
				if (op > len)
					op = len;
				memcpy(out, from, op);
				out += op;
				len -= op;
				if (len)			/* rest from output */
					out = copy_back(out, dist, len);
			} else if ((op & 64) == 0) {	/* 2nd level distance code */
				here = dcode + here->val + (hold & ((1U << op) - 1));
				goto dodist;
			} else {
				strm->msg = (char *)"invalid distance code";
				state->mode = BAD;
				break;
			}
		} else if ((op & 64) == 0) {		/* 2nd level length code */
			here = lcode + here->val + (hold & ((1U << op) - 1));
			goto dolen;
		} else {
			if (op & 32) {			/* end-of-block */
				state->mode = TYPE;
			} else {
				strm->msg = (char *)"invalid literal/length code";
				state->mode = BAD;
			}
			break;
		}
	} while (in <= last && out <= end);

	/* return the whole bytes not used, leaving fewer than eight bits */
	len = bits >> 3;
	in -= len;
	bits -= len << 3;
	*inp = in;
	*outp = out;
	*holdp = hold & ((1U << bits) - 1);
	*bitsp = bits;
}
#endif /* INFLATE_FAST32 */

/*
   Decode literal, length, and distance codes and write out the resulting
   literal and match bytes until either not enough input or output is
   available, an end-of-block is encountered, or a data error is encountered.
   When large enough input and output buffers are supplied to inflate(), for
   example, a 16K input buffer and a 64K output buffer, more than 95% of the
   inflate execution time is spent in this routine.

   Entry assumptions:

        state->mode == LEN
        strm->avail_in >= 6
        strm->avail_out >= 258
        start >= strm->avail_out
        state->bits < 8

   On return, state->mode is one of:

        LEN -- ran out of enough output space or enough available input
        TYPE -- reached end of block code, inflate() to interpret next block
        BAD -- error in block data

   Notes:

    - The maximum input bits used by a length/distance pair is 15 bits for the
      length code, 5 bits for the length extra, 15 bits for the distance code,
      and 13 bits for the distance extra.  This totals 48 bits, or six bytes.
      Therefore if strm->avail_in >= 6, then there is enough input to avoid
      checking for available input while decoding.

    - The maximum bytes that a single length/distance pair can output is 258
      bytes, which is the maximum length that can be coded.  inflate_fast()
      requires strm->avail_out >= 258 for each loop to avoid checking for
      output space.

    - @start:	inflate()'s starting value for strm->avail_out
 */
void inflate_fast(z_streamp strm, unsigned start)
{
    struct inflate_state *state;
    const unsigned char *in;    /* local strm->next_in */
    const unsigned char *last;  /* while in < last, enough input available */
    unsigned char *out;         /* local strm->next_out */
    unsigned char *beg;         /* inflate()'s initial strm->next_out */
    unsigned char *end;         /* while out < end, enough space available */
#ifdef INFLATE_STRICT
    unsigned dmax;              /* maximum distance from zlib header */
#endif
    unsigned wsize;             /* window size or zero if not using window */
    unsigned whave;             /* valid bytes in the window */
    unsigned write;             /* window write index */
    unsigned char *window;      /* allocated sliding window, if wsize != 0 */
    unsigned long hold;         /* local strm->hold */
    unsigned bits;              /* local strm->bits */
    code const *lcode;          /* local strm->lencode */
    code const *dcode;          /* local strm->distcode */
    unsigned lmask;             /* mask for first level of length codes */
    unsigned dmask;             /* mask for first level of distance codes */
    code this;                  /* retrieved table entry */
    unsigned op;                /* code bits, operation, extra bits, or */
                                /*  window position, window bytes to copy */
    unsigned len;               /* match length, unused bytes */
    unsigned dist;              /* match distance */
    unsigned char *from;        /* where to copy match from */

    /* copy state to local variables */
    state = (struct inflate_state *)strm->state;
    in = strm->next_in;
    last = in + (strm->avail_in - 5);
    out = strm->next_out;
    beg = out - (start - strm->avail_out);
    end = out + (strm->avail_out - 257);
#ifdef INFLATE_STRICT
    dmax = state->dmax;
#endif
    wsize = state->wsize;
    whave = state->whave;
    write = state->write;
    window = state->window;
    hold = state->hold;
    bits = state->bits;
    lcode = state->lencode;
    dcode = state->distcode;
    lmask = (1U << state->lenbits) - 1;
    dmask = (1U << state->distbits) - 1;

#ifdef INFLATE_FAST64
	if (strm->avail_in >= FAST64_IN && strm->avail_out >= FAST64_OUT) {
		inflate_fast64(strm, state, beg, &in, &out, &hold, &bits);
		/* in < last: an iteration starts with 16 bytes and uses <= 9 */
		if (state->mode != LEN || out >= end)
			goto leave;
	}
#endif
#ifdef INFLATE_FAST32
	if (strm->avail_in >= FAST32_IN && strm->avail_out >= FAST32_OUT) {
		inflate_fast32(strm, state, beg, &in, &out, &hold, &bits);
		if (state->mode != LEN || in >= last || out >= end)
			goto leave;
	}
#endif

    /* decode literals and length/distances until end-of-block or not enough
       input data or output space */
    do {
        if (bits < 15) {
            hold += (unsigned long)(*in++) << bits;
            bits += 8;
            hold += (unsigned long)(*in++) << bits;
            bits += 8;
        }
        this = lcode[hold & lmask];
      dolen:
        op = (unsigned)(this.bits);
        hold >>= op;
        bits -= op;
        op = (unsigned)(this.op);
        if (op == 0) {                          /* literal */
            *out++ = (unsigned char)(this.val);
        }
        else if (op & 16) {                     /* length base */
            len = (unsigned)(this.val);
            op &= 15;                           /* number of extra bits */
            if (op) {
                if (bits < op) {
                    hold += (unsigned long)(*in++) << bits;
                    bits += 8;
                }
                len += (unsigned)hold & ((1U << op) - 1);
                hold >>= op;
                bits -= op;
            }
            if (bits < 15) {
                hold += (unsigned long)(*in++) << bits;
                bits += 8;
                hold += (unsigned long)(*in++) << bits;
                bits += 8;
            }
            this = dcode[hold & dmask];
          dodist:
            op = (unsigned)(this.bits);
            hold >>= op;
            bits -= op;
            op = (unsigned)(this.op);
            if (op & 16) {                      /* distance base */
                dist = (unsigned)(this.val);
                op &= 15;                       /* number of extra bits */
                if (bits < op) {
                    hold += (unsigned long)(*in++) << bits;
                    bits += 8;
                    if (bits < op) {
                        hold += (unsigned long)(*in++) << bits;
                        bits += 8;
                    }
                }
                dist += (unsigned)hold & ((1U << op) - 1);
#ifdef INFLATE_STRICT
                if (dist > dmax) {
                    strm->msg = (char *)"invalid distance too far back";
                    state->mode = BAD;
                    break;
                }
#endif
                hold >>= op;
                bits -= op;
                op = (unsigned)(out - beg);     /* max distance in output */
                if (dist > op) {                /* see if copy from window */
                    op = dist - op;             /* distance back in window */
                    if (op > whave) {
                        strm->msg = (char *)"invalid distance too far back";
                        state->mode = BAD;
                        break;
                    }
                    from = window;
                    if (write == 0) {           /* very common case */
                        from += wsize - op;
                        if (op < len) {         /* some from window */
                            len -= op;
                            do {
                                *out++ = *from++;
                            } while (--op);
                            from = out - dist;  /* rest from output */
                        }
                    }
                    else if (write < op) {      /* wrap around window */
                        from += wsize + write - op;
                        op -= write;
                        if (op < len) {         /* some from end of window */
                            len -= op;
                            do {
                                *out++ = *from++;
                            } while (--op);
                            from = window;
                            if (write < len) {  /* some from start of window */
                                op = write;
                                len -= op;
                                do {
                                    *out++ = *from++;
                                } while (--op);
                                from = out - dist;      /* rest from output */
                            }
                        }
                    }
                    else {                      /* contiguous in window */
                        from += write - op;
                        if (op < len) {         /* some from window */
                            len -= op;
                            do {
                                *out++ = *from++;
                            } while (--op);
                            from = out - dist;  /* rest from output */
                        }
                    }
                    while (len > 2) {
                        *out++ = *from++;
                        *out++ = *from++;
                        *out++ = *from++;
                        len -= 3;
                    }
                    if (len) {
                        *out++ = *from++;
                        if (len > 1)
                            *out++ = *from++;
                    }
                }
                else {
		    unsigned short *sout;
		    unsigned long loops;

                    from = out - dist;          /* copy direct from output */
		    /* minimum length is three */
		    /* Align out addr */
		    if (!((long)(out - 1) & 1)) {
			*out++ = *from++;
			len--;
		    }
		    sout = (unsigned short *)(out);
		    if (dist > 2) {
			unsigned short *sfrom;

			sfrom = (unsigned short *)(from);
			loops = len >> 1;
			do {
			    if (IS_ENABLED(CONFIG_HAVE_EFFICIENT_UNALIGNED_ACCESS))
				*sout++ = *sfrom++;
			    else
				*sout++ = get_unaligned16(sfrom++);
			} while (--loops);
			out = (unsigned char *)sout;
			from = (unsigned char *)sfrom;
		    } else { /* dist == 1 or dist == 2 */
			unsigned short pat16;

			pat16 = *(sout-1);
			if (dist == 1) {
				union uu mm;
				/* copy one char pattern to both bytes */
				mm.us = pat16;
				mm.b[0] = mm.b[1];
				pat16 = mm.us;
			}
			loops = len >> 1;
			do
			    *sout++ = pat16;
			while (--loops);
			out = (unsigned char *)sout;
		    }
		    if (len & 1)
			*out++ = *from++;
                }
            }
            else if ((op & 64) == 0) {          /* 2nd level distance code */
                this = dcode[this.val + (hold & ((1U << op) - 1))];
                goto dodist;
            }
            else {
                strm->msg = (char *)"invalid distance code";
                state->mode = BAD;
                break;
            }
        }
        else if ((op & 64) == 0) {              /* 2nd level length code */
            this = lcode[this.val + (hold & ((1U << op) - 1))];
            goto dolen;
        }
        else if (op & 32) {                     /* end-of-block */
            state->mode = TYPE;
            break;
        }
        else {
            strm->msg = (char *)"invalid literal/length code";
            state->mode = BAD;
            break;
        }
    } while (in < last && out < end);

#if defined(INFLATE_FAST64) || defined(INFLATE_FAST32)
leave:
#endif
    /* return unused bytes (on entry, bits < 8, so in won't go too far back) */
    len = bits >> 3;
    in -= len;
    bits -= len << 3;
    hold &= (1U << bits) - 1;

    /* update state and return */
    strm->next_in = in;
    strm->next_out = out;
    strm->avail_in = (unsigned)(in < last ? 5 + (last - in) : 5 - (in - last));
    strm->avail_out = (unsigned)(out < end ?
                                 257 + (end - out) : 257 - (out - end));
    state->hold = hold;
    state->bits = bits;
    return;
}

/*
   inflate_fast() speedups that turned out slower (on a PowerPC G3 750CXe):
   - Using bit fields for code structure
   - Different op definition to avoid & for extra bits (do & for table bits)
   - Three separate decoding do-loops for direct, window, and write == 0
   - Special case for distance > 1 copies to do overlapped load and store copy
   - Explicit branch predictions (based on measured branch probabilities)
   - Deferring match copy and interspersed it with decoding subsequent codes
   - Swapping literal/length else
   - Swapping window/direct else
   - Larger unrolled copy loops (three is about right)
   - Moving len -= 3 statement into middle of loop
 */

#endif /* !ASMINF */
