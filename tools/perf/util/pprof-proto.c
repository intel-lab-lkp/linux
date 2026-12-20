// SPDX-License-Identifier: GPL-2.0
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef HAVE_ZLIB_SUPPORT
#include <zlib.h>
#endif

#include "debug.h"
#include "pprof-proto.h"

enum {
	PPROF_WIRE_VARINT = 0,
	PPROF_WIRE_LEN    = 2,
};

void pprof_buf__init(struct pprof_buf *buf)
{
	memset(buf, 0, sizeof(*buf));
}

void pprof_buf__reset(struct pprof_buf *buf)
{
	buf->len = 0;
	buf->err = 0;
}

void pprof_buf__exit(struct pprof_buf *buf)
{
	free(buf->data);
	memset(buf, 0, sizeof(*buf));
}

static int pprof_buf__reserve(struct pprof_buf *buf, size_t extra)
{
	size_t need, new_cap;
	u8 *new_data;

	if (buf->err)
		return buf->err;
	if (extra > SIZE_MAX - buf->len)
		return buf->err = -ENOMEM;

	need = buf->len + extra;
	if (need <= buf->cap)
		return 0;

	new_cap = buf->cap ? buf->cap : 256;
	while (new_cap < need) {
		if (new_cap > SIZE_MAX / 2) {
			new_cap = need;
			break;
		}
		new_cap *= 2;
	}

	new_data = realloc(buf->data, new_cap);
	if (!new_data)
		return buf->err = -ENOMEM;

	buf->data = new_data;
	buf->cap = new_cap;
	return 0;
}

int pprof_buf__write_varint(struct pprof_buf *buf, u64 val)
{
	if (pprof_buf__reserve(buf, 10))
		return buf->err;

	while (val >= 0x80) {
		buf->data[buf->len++] = (u8)((val & 0x7f) | 0x80);
		val >>= 7;
	}
	buf->data[buf->len++] = (u8)val;
	return 0;
}

static int write_tag(struct pprof_buf *buf, u32 field, u32 wire_type)
{
	return pprof_buf__write_varint(buf, ((u64)field << 3) | wire_type);
}

int pprof_buf__write_uint64(struct pprof_buf *buf, u32 field, u64 val)
{
	if (!val || write_tag(buf, field, PPROF_WIRE_VARINT))
		return buf->err;
	return pprof_buf__write_varint(buf, val);
}

int pprof_buf__write_int64(struct pprof_buf *buf, u32 field, s64 val)
{
	/* Protobuf encodes negative int64 as a 10-byte two's-complement varint. */
	return pprof_buf__write_uint64(buf, field, (u64)val);
}

static int write_len_delim(struct pprof_buf *buf, u32 field,
			   const void *data, size_t len)
{
	if (write_tag(buf, field, PPROF_WIRE_LEN) ||
	    pprof_buf__write_varint(buf, len))
		return buf->err;

	if (len) {
		if (pprof_buf__reserve(buf, len))
			return buf->err;
		memcpy(buf->data + buf->len, data, len);
		buf->len += len;
	}
	return 0;
}

int pprof_buf__write_string(struct pprof_buf *buf, u32 field, const char *str)
{
	if (!str)
		str = "";
	return write_len_delim(buf, field, str, strlen(str));
}

int pprof_buf__write_packed_uint64(struct pprof_buf *buf, u32 field,
				   const u64 *vals, size_t count)
{
	struct pprof_buf tmp;
	size_t i;
	int ret;

	if (!count)
		return buf->err;

	pprof_buf__init(&tmp);
	for (i = 0; i < count && !tmp.err; i++)
		pprof_buf__write_varint(&tmp, vals[i]);
	ret = pprof_buf__write_submsg(buf, field, &tmp);
	pprof_buf__exit(&tmp);
	return ret;
}

int pprof_buf__write_submsg(struct pprof_buf *buf, u32 field,
			    const struct pprof_buf *sub)
{
	if (sub->err)
		return buf->err ? buf->err : (buf->err = sub->err);
	return write_len_delim(buf, field, sub->data, sub->len);
}

#ifdef HAVE_ZLIB_SUPPORT
int pprof_gz_open(struct pprof_gz_writer *w, const char *path, bool force)
{
	int fd, saved_errno;

	memset(w, 0, sizeof(*w));

	if (!strcmp(path, "-")) {
		fd = dup(STDOUT_FILENO);
		if (fd < 0) {
			saved_errno = errno;
			pr_err("Failed to duplicate stdout: %s\n",
			       strerror(saved_errno));
			return -saved_errno;
		}
	} else {
		fd = open(path, O_CREAT | O_WRONLY | (force ? O_TRUNC : O_EXCL), 0666);
		if (fd < 0) {
			saved_errno = errno;
			if (saved_errno == EEXIST)
				pr_err("Output file exists. Use --force to overwrite it.\n");
			else
				pr_err("Error opening '%s': %s\n", path,
				       strerror(saved_errno));
			return -saved_errno;
		}
	}

	w->gz = gzdopen(fd, "wb");
	if (!w->gz) {
		saved_errno = errno ? errno : ENOMEM;
		close(fd);
		pr_err("Error initializing gzip output stream.\n");
		return -saved_errno;
	}
	return 0;
}

int pprof_gz_write_buf(struct pprof_gz_writer *w, struct pprof_buf *buf)
{
	size_t off = 0;

	if (buf->err)
		return buf->err;

	while (off < buf->len) {
		unsigned int chunk = (buf->len - off) > (1U << 20) ?
				     (1U << 20) : (unsigned int)(buf->len - off);
		int written = gzwrite(w->gz, buf->data + off, chunk);

		if (written <= 0 || (unsigned int)written != chunk) {
			int errnum = 0, saved_errno = errno;

			pr_err("Error writing gzip stream: %s\n",
			       gzerror(w->gz, &errnum));
			return (errnum == Z_ERRNO && saved_errno) ? -saved_errno : -EIO;
		}
		off += chunk;
	}

	pprof_buf__reset(buf);
	return 0;
}

int pprof_gz_close(struct pprof_gz_writer *w)
{
	int zret, saved_errno;

	if (!w->gz)
		return 0;

	zret = gzclose(w->gz);
	saved_errno = errno;
	w->gz = NULL;
	if (zret != Z_OK) {
		pr_err("Error finalizing gzip stream (zlib err %d)\n", zret);
		return (zret == Z_ERRNO && saved_errno) ? -saved_errno : -EIO;
	}
	return 0;
}
#endif /* HAVE_ZLIB_SUPPORT */
