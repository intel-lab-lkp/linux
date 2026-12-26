// SPDX-License-Identifier: GPL-2.0
/*
 * Kexec loader for EFI zboot images (vmlinuz.efi): a signed PE/COFF wrapper
 * around a compressed arm64 Image. Verify the signature over the whole file,
 * decompress the payload, and load the Image with the arm64 Image loader.
 * zlib/zstd are used directly as the lib/decompress_* helpers are __init only.
 */

#define pr_fmt(fmt)	"kexec_file(zboot): " fmt

#include <linux/crc32.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/kexec.h>
#include <linux/overflow.h>
#include <linux/pe.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/unaligned.h>
#include <linux/vmalloc.h>
#include <linux/zlib.h>
#include <linux/zstd.h>

#include <asm/image.h>

/* EFI zboot header; see drivers/firmware/efi/libstub/zboot-header.S. */
struct arm64_zboot_header {
	__le32	msdos_magic;		/* "MZ" */
	char	image_type[4];		/* "zimg" */
	__le32	payload_offset;
	__le32	payload_size;
	__le64	load_size;		/* decompressed Image size */
	char	compression_type[32];	/* "gzip" or "zstd" */
	__le32	linux_magic;		/* LINUX_PE_MAGIC */
	__le32	pe_header_offset;
};

static_assert(sizeof(struct arm64_zboot_header) == 0x40);

/* gzip framing (RFC 1952): 10-byte header, 8-byte trailer. */
#define GZIP_HEADER_LEN		10
#define GZIP_TRAILER_LEN	8

/* Sanity bound on the decompressed Image size. */
#define ZBOOT_MAX_IMAGE_SIZE	SZ_1G

enum zboot_comp {
	ZBOOT_COMP_GZIP,
	ZBOOT_COMP_ZSTD,
};

/* Kept alive until the loaded segments have been copied. */
struct arm64_zboot_loader_data {
	void *image_buf;
};

/* Validate the header and locate the payload. */
static int zboot_parse(const char *buf, unsigned long len,
		       const u8 **payload, unsigned long *payload_len,
		       enum zboot_comp *comp)
{
	const struct arm64_zboot_header *h = (const void *)buf;
	enum zboot_comp c;
	u32 off, size;

	if (!buf || len < sizeof(*h))
		return -ENOEXEC;

	if ((le32_to_cpu(h->msdos_magic) & 0xffff) != IMAGE_DOS_SIGNATURE ||
	    memcmp(h->image_type, "zimg", sizeof(h->image_type)) ||
	    le32_to_cpu(h->linux_magic) != LINUX_PE_MAGIC ||
	    le32_to_cpu(h->pe_header_offset) < sizeof(*h) ||
	    le32_to_cpu(h->pe_header_offset) >= len)
		return -ENOEXEC;

	if (!strncmp(h->compression_type, "gzip", sizeof(h->compression_type)))
		c = ZBOOT_COMP_GZIP;
	/* Pre-0b2c29fb68f8 kernels recorded "zstd22"; the layout is the same. */
	else if (!strncmp(h->compression_type, "zstd", sizeof(h->compression_type)) ||
		 !strncmp(h->compression_type, "zstd22", sizeof(h->compression_type)))
		c = ZBOOT_COMP_ZSTD;
	else
		return -ENOEXEC;

	off = le32_to_cpu(h->payload_offset);
	size = le32_to_cpu(h->payload_size);

	/* The payload must lie within the file. */
	if (off < sizeof(*h) || off > len || size > len - off)
		return -ENOEXEC;
	if (c == ZBOOT_COMP_GZIP ? size < GZIP_HEADER_LEN + GZIP_TRAILER_LEN
				 : size < 8)
		return -ENOEXEC;

	if (payload) {
		*payload = (const u8 *)buf + off;
		*payload_len = size;
	}
	if (comp)
		*comp = c;
	return 0;
}

static int zboot_probe(const char *kernel_buf, unsigned long kernel_len)
{
	return zboot_parse(kernel_buf, kernel_len, NULL, NULL, NULL);
}

/* Inflate a gzip stream into a pre-sized buffer and check its CRC. */
static int zboot_gunzip(const u8 *in, unsigned long in_len,
			void *out, unsigned long out_len)
{
	struct z_stream_s strm = {};
	unsigned long hdr = GZIP_HEADER_LEN;
	const u8 *nul;
	u32 crc;
	int rc, flg;

	/* gzip magic (1f 8b) + deflate method (08), then the flag byte. */
	if (in[0] != 0x1f || in[1] != 0x8b || in[2] != 0x08)
		return -EINVAL;
	flg = in[3];
	if (flg & 0xe0)				/* FDICT or reserved bits */
		return -EINVAL;

	if (flg & 0x04) {			/* FEXTRA */
		if (hdr + 2 > in_len)
			return -EINVAL;
		hdr += 2 + get_unaligned_le16(in + hdr);
		if (hdr > in_len)
			return -EINVAL;
	}
	if (flg & 0x08) {			/* FNAME */
		nul = memchr(in + hdr, 0, in_len - hdr);
		if (!nul)
			return -EINVAL;
		hdr = nul - in + 1;
	}
	if (flg & 0x10) {			/* FCOMMENT */
		nul = memchr(in + hdr, 0, in_len - hdr);
		if (!nul)
			return -EINVAL;
		hdr = nul - in + 1;
	}
	if (flg & 0x02)				/* FHCRC */
		hdr += 2;
	if (hdr > in_len - GZIP_TRAILER_LEN)
		return -EINVAL;

	strm.workspace = vmalloc(zlib_inflate_workspacesize());
	if (!strm.workspace)
		return -ENOMEM;

	rc = zlib_inflateInit2(&strm, -MAX_WBITS);
	if (rc != Z_OK) {
		vfree(strm.workspace);
		return -EIO;
	}

	strm.next_in = (u8 *)in + hdr;
	strm.avail_in = in_len - hdr - GZIP_TRAILER_LEN;
	strm.next_out = out;
	strm.avail_out = out_len;

	rc = zlib_inflate(&strm, Z_FINISH);
	zlib_inflateEnd(&strm);
	vfree(strm.workspace);

	if (rc != Z_STREAM_END || strm.total_out != out_len ||
	    strm.avail_in)
		return -EIO;

	/* Check the payload against the gzip trailer CRC32. */
	crc = crc32_le(~0, out, out_len) ^ ~0;
	if (crc != get_unaligned_le32(in + in_len - GZIP_TRAILER_LEN))
		return -EBADMSG;

	return 0;
}

/* Decompress one zstd frame; it carries its own integrity checksum. */
static int zboot_unzstd(const u8 *in, unsigned long in_len,
			void *out, unsigned long out_len)
{
	zstd_dctx *dctx;
	void *workspace;
	size_t wslen, rc;
	int ret = -EIO;

	wslen = zstd_dctx_workspace_bound();
	workspace = vmalloc(wslen);
	if (!workspace)
		return -ENOMEM;

	dctx = zstd_init_dctx(workspace, wslen);
	if (dctx) {
		rc = zstd_decompress_dctx(dctx, out, out_len, in, in_len);
		if (!zstd_is_error(rc) && rc == out_len)
			ret = 0;
	}

	vfree(workspace);
	return ret;
}

/*
 * Older images (pre-9bb15b6bedd5) append the uncompressed size after the
 * frame instead of recording it in the frame header.
 */
static int zboot_zstd_isize(const u8 *payload, unsigned long payload_len,
			    const u8 *buf_end, u32 *isize)
{
	zstd_frame_header hdr;
	size_t rc;

	rc = zstd_get_frame_header(&hdr, payload, payload_len);
	if (rc)
		return -EINVAL;
	/* hdr is only valid on success, and must be a plain frame. */
	if (hdr.frameType != ZSTD_frame)
		return -EINVAL;

	/* zstd_decompress_dctx() also accepts trailing frames. */
	rc = zstd_find_frame_compressed_size(payload, payload_len);
	if (zstd_is_error(rc) || rc != payload_len)
		return -EINVAL;

	if (hdr.frameContentSize != ZSTD_CONTENTSIZE_UNKNOWN) {
		if (!hdr.frameContentSize ||
		    hdr.frameContentSize > ZBOOT_MAX_IMAGE_SIZE)
			return -EINVAL;
		*isize = hdr.frameContentSize;
		return 0;
	}

	if (buf_end - payload < payload_len + sizeof(*isize))
		return -EINVAL;

	*isize = get_unaligned_le32(payload + payload_len);
	return 0;
}

static void *zboot_load(struct kimage *image,
			char *kernel, unsigned long kernel_len,
			char *initrd, unsigned long initrd_len,
			char *cmdline, unsigned long cmdline_len)
{
	struct arm64_zboot_loader_data *ldata;
	struct arm64_image_header *h;
	const u8 *payload;
	unsigned long payload_len;
	enum zboot_comp comp;
	void *image_buf, *ret;
	u64 image_size, text_offset, memsz;
	u32 isize;
	int rc;

	rc = zboot_parse(kernel, kernel_len, &payload, &payload_len, &comp);
	if (rc)
		return ERR_PTR(rc);

	if (comp == ZBOOT_COMP_GZIP) {
		/* The gzip trailer's last 4 bytes hold the uncompressed size. */
		isize = get_unaligned_le32(payload + payload_len - 4);
	} else {
		rc = zboot_zstd_isize(payload, payload_len,
				      kernel + kernel_len, &isize);
		if (rc) {
			pr_err("zstd payload has no recorded size\n");
			return ERR_PTR(rc);
		}
	}

	if (isize < sizeof(struct arm64_image_header) ||
	    isize > ZBOOT_MAX_IMAGE_SIZE) {
		pr_err("Implausible decompressed size %u\n", isize);
		return ERR_PTR(-EINVAL);
	}

	image_buf = vmalloc(isize);
	if (!image_buf)
		return ERR_PTR(-ENOMEM);

	if (comp == ZBOOT_COMP_GZIP)
		rc = zboot_gunzip(payload, payload_len, image_buf, isize);
	else
		rc = zboot_unzstd(payload, payload_len, image_buf, isize);
	if (rc) {
		pr_err("Failed to decompress payload: %d\n", rc);
		goto err_free_buf;
	}

	/* The decompressed payload must be a bare arm64 Image. */
	rc = kexec_image_ops.probe(image_buf, isize);
	if (rc) {
		pr_err("Decompressed payload is not an arm64 Image: %d\n", rc);
		goto err_free_buf;
	}

	h = image_buf;
	image_size = le64_to_cpu(h->image_size);
	text_offset = le64_to_cpu(h->text_offset);

	/*
	 * image_load() drops text_offset again, so the Image must fit in
	 * image_size; its ALIGN() also wraps near ULONG_MAX and would make
	 * it retry the same memory hole forever.
	 */
	if (image_size < isize ||
	    check_add_overflow(image_size, text_offset, &memsz) ||
	    memsz > ULONG_MAX - (PAGE_SIZE - 1)) {
		pr_err("Invalid size in the Image header\n");
		rc = -EINVAL;
		goto err_free_buf;
	}

	kexec_dprintk("Inflated %lu byte payload into %u byte Image\n",
		      payload_len, isize);

	ldata = kzalloc_obj(*ldata);
	if (!ldata) {
		rc = -ENOMEM;
		goto err_free_buf;
	}

	/* Hand the decompressed Image to the normal arm64 Image loader. */
	ret = kexec_image_ops.load(image, image_buf, isize, initrd, initrd_len,
				   cmdline, cmdline_len);
	if (IS_ERR(ret)) {
		rc = PTR_ERR(ret);
		kfree(ldata);
		goto err_free_buf;
	}

	/* image_buf is now a kexec segment; freed in zboot_cleanup(). */
	ldata->image_buf = image_buf;
	return ldata;

err_free_buf:
	vfree(image_buf);
	return ERR_PTR(rc);
}

static int zboot_cleanup(void *loader_data)
{
	struct arm64_zboot_loader_data *ldata = loader_data;

	if (ldata)
		vfree(ldata->image_buf);

	return 0;
}

const struct kexec_file_ops kexec_zboot_ops = {
	.probe = zboot_probe,
	.load = zboot_load,
	.cleanup = zboot_cleanup,
#ifdef CONFIG_KEXEC_IMAGE_VERIFY_SIG
	.verify_sig = kexec_kernel_verify_pe_sig,
#endif
};
