/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _VIDEO_BMP_H
#define _VIDEO_BMP_H

#include <linux/types.h>

/* "BM", the first two bytes of a BMP file */
#define BMP_FILE_MAGIC_ID 0x4d42

/*
 * The headers at the start of a BMP file. Every field is little endian,
 * whatever the CPU, and the headers need not be aligned in memory: read them
 * with get_unaligned_le16() and get_unaligned_le32().
 */
struct bmp_file_header {
	__le16 id;
	__le32 file_size;
	__le32 reserved;
	__le32 bitmap_offset;
} __packed;

/*
 * BITMAPINFOHEADER. Width and height are signed: a negative width means
 * nothing, and a negative height that the rows go top to bottom.
 */
struct bmp_dib_header {
	__le32 dib_header_size;
	__le32 width;
	__le32 height;
	__le16 planes;
	__le16 bpp;
	__le32 compression;
	__le32 bitmap_size;
	__le32 horz_resolution;
	__le32 vert_resolution;
	__le32 colors_used;
	__le32 colors_important;
} __packed;

#endif /* _VIDEO_BMP_H */
