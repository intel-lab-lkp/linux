/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __PERF_PPROF_PROTO_H
#define __PERF_PPROF_PROTO_H

#include <linux/types.h>
#include <stdbool.h>
#include <stddef.h>

struct pprof_buf {
	u8     *data;
	size_t	len;
	size_t	cap;
	int	err;
};

void pprof_buf__init(struct pprof_buf *buf);
void pprof_buf__reset(struct pprof_buf *buf);
void pprof_buf__exit(struct pprof_buf *buf);

int pprof_buf__write_varint(struct pprof_buf *buf, u64 val);
int pprof_buf__write_uint64(struct pprof_buf *buf, u32 field, u64 val);
int pprof_buf__write_int64(struct pprof_buf *buf, u32 field, s64 val);
/* Always writes the field even when empty (needed for string_table[0] == ""). */
int pprof_buf__write_string(struct pprof_buf *buf, u32 field, const char *str);
int pprof_buf__write_packed_uint64(struct pprof_buf *buf, u32 field,
				   const u64 *vals, size_t count);
/* Always writes the submessage record, including zero-length submessages. */
int pprof_buf__write_submsg(struct pprof_buf *buf, u32 field,
			    const struct pprof_buf *sub);

#ifdef HAVE_ZLIB_SUPPORT
struct pprof_gz_writer {
	void *gz;
};

int pprof_gz_open(struct pprof_gz_writer *w, const char *path, bool force);
int pprof_gz_write_buf(struct pprof_gz_writer *w, struct pprof_buf *buf);
int pprof_gz_close(struct pprof_gz_writer *w);
#endif /* HAVE_ZLIB_SUPPORT */

#endif /* __PERF_PPROF_PROTO_H */
