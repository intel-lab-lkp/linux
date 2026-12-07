// SPDX-License-Identifier: GPL-2.0
#include <internal/xyarray.h>
#include <linux/overflow.h>
#include <linux/zalloc.h>
#include <stdlib.h>
#include <string.h>

struct xyarray *xyarray__new(int xlen, int ylen, size_t entry_size)
{
	size_t row_size, size;
	struct xyarray *xy;

	if (xlen < 0 || ylen < 0 || !entry_size)
		return NULL;

	if (check_mul_overflow((size_t)ylen, entry_size, &row_size) ||
	    check_add_overflow(sizeof(*xy), array_size(xlen, row_size), &size))
		return NULL;

	xy = zalloc(size);
	if (xy != NULL) {
		xy->entry_size = entry_size;
		xy->row_size   = row_size;
		xy->entries    = (size_t)xlen * (size_t)ylen;
		xy->max_x      = xlen;
		xy->max_y      = ylen;
	}

	return xy;
}

void xyarray__reset(struct xyarray *xy)
{
	size_t n = xy->entries * xy->entry_size;

	memset(xy->contents, 0, n);
}

void xyarray__delete(struct xyarray *xy)
{
	free(xy);
}
