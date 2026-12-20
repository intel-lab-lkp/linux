// SPDX-License-Identifier: GPL-2.0
#include <linux/kernel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef HAVE_ZLIB_SUPPORT
#include <zlib.h>
#endif

#include "tests.h"
#include "util/pprof-proto.h"

static int check_bytes(const char *label, const struct pprof_buf *buf,
		       const u8 *expected, size_t expected_len)
{
	if (buf->err || buf->len != expected_len ||
	    (expected_len && memcmp(buf->data, expected, expected_len) != 0)) {
		pr_debug("%s: mismatch (err=%d len=%zu expected=%zu)\n",
			 label, buf->err, buf->len, expected_len);
		return TEST_FAIL;
	}
	return TEST_OK;
}

static int test__varint_and_scalars(struct test_suite *test __maybe_unused,
				    int subtest __maybe_unused)
{
	struct pprof_buf buf;
	static const u8 exp_varints[] = {
		0x00, 0x01, 0x7f, 0x80, 0x01, 0xac, 0x02,
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01,
	};
	static const u8 exp_neg1[] = {
		0x08,
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01,
	};
	static const u8 exp_bool[] = { 0x38, 0x01 };
	int ret;

	pprof_buf__init(&buf);

	pprof_buf__write_varint(&buf, 0);
	pprof_buf__write_varint(&buf, 1);
	pprof_buf__write_varint(&buf, 127);
	pprof_buf__write_varint(&buf, 128);
	pprof_buf__write_varint(&buf, 300);
	pprof_buf__write_varint(&buf, UINT64_MAX);
	ret = check_bytes("varints", &buf, exp_varints, sizeof(exp_varints));
	if (ret != TEST_OK)
		goto out;

	pprof_buf__reset(&buf);
	pprof_buf__write_int64(&buf, 1, -1);
	ret = check_bytes("neg_int64", &buf, exp_neg1, sizeof(exp_neg1));
	if (ret != TEST_OK)
		goto out;

	pprof_buf__reset(&buf);
	pprof_buf__write_uint64(&buf, 1, 0);
	pprof_buf__write_int64(&buf, 2, 0);
	ret = check_bytes("defaults_omitted", &buf, NULL, 0);
	if (ret != TEST_OK)
		goto out;

	pprof_buf__reset(&buf);
	pprof_buf__write_uint64(&buf, 7, 1);
	ret = check_bytes("bool_true", &buf, exp_bool, sizeof(exp_bool));

out:
	pprof_buf__exit(&buf);
	return ret;
}

static int test__string_table_and_packed(struct test_suite *test __maybe_unused,
					 int subtest __maybe_unused)
{
	struct pprof_buf buf;
	static const u8 exp_strings[] = {
		0x32, 0x00,
		0x32, 0x07, 's', 'a', 'm', 'p', 'l', 'e', 's',
	};
	static const u64 uvals[] = { 1, 150, 3 };
	static const u8 exp_packed_u64[] = {
		0x0a, 0x04, 0x01, 0x96, 0x01, 0x03,
	};
	static const s64 svals[] = { 42, -1 };
	static const u8 exp_packed_s64[] = {
		0x12, 0x0b, 0x2a,
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01,
	};
	int ret;

	pprof_buf__init(&buf);

	pprof_buf__write_string(&buf, 6, "");
	pprof_buf__write_string(&buf, 6, "samples");
	ret = check_bytes("string_table", &buf, exp_strings, sizeof(exp_strings));
	if (ret != TEST_OK)
		goto out;

	pprof_buf__reset(&buf);
	pprof_buf__write_packed_uint64(&buf, 1, uvals, ARRAY_SIZE(uvals));
	ret = check_bytes("packed_u64", &buf,
			  exp_packed_u64, sizeof(exp_packed_u64));
	if (ret != TEST_OK)
		goto out;

	pprof_buf__reset(&buf);
	pprof_buf__write_packed_uint64(&buf, 2, (const u64 *)svals,
				       ARRAY_SIZE(svals));
	ret = check_bytes("packed_s64", &buf,
			  exp_packed_s64, sizeof(exp_packed_s64));
	if (ret != TEST_OK)
		goto out;

	pprof_buf__reset(&buf);
	pprof_buf__write_packed_uint64(&buf, 1, uvals, 0);
	ret = check_bytes("packed_empty", &buf, NULL, 0);

out:
	pprof_buf__exit(&buf);
	return ret;
}

static int test__submsg_and_gzip(struct test_suite *test __maybe_unused,
				 int subtest __maybe_unused)
{
	struct pprof_buf outer, sub;
	static const u8 exp_empty[] = { 0x0a, 0x00 };
	static const u8 exp_submsg[] = { 0x0a, 0x04, 0x08, 0x01, 0x10, 0x02 };
	int ret;

	pprof_buf__init(&outer);
	pprof_buf__init(&sub);

	pprof_buf__write_submsg(&outer, 1, &sub);
	ret = check_bytes("empty_submsg", &outer, exp_empty, sizeof(exp_empty));
	if (ret != TEST_OK)
		goto out;

	pprof_buf__reset(&outer);
	pprof_buf__write_int64(&sub, 1, 1);
	pprof_buf__write_int64(&sub, 2, 2);
	pprof_buf__write_submsg(&outer, 1, &sub);
	ret = check_bytes("submsg", &outer, exp_submsg, sizeof(exp_submsg));
	if (ret != TEST_OK)
		goto out;

#ifdef HAVE_ZLIB_SUPPORT
	{
		char path[] = "/tmp/__perf_test_pprof_proto.XXXXXX";
		struct pprof_gz_writer w;
		u8 magic[2] = {}, decoded[sizeof(exp_submsg) + 4] = {};
		FILE *fp;
		gzFile gz;
		int fd, n;

		fd = mkstemp(path);
		if (fd < 0) {
			ret = TEST_FAIL;
			goto out;
		}
		close(fd);

		if (pprof_gz_open(&w, path, true) < 0 ||
		    pprof_gz_write_buf(&w, &outer) < 0 ||
		    pprof_gz_close(&w) < 0) {
			pprof_gz_close(&w);
			unlink(path);
			ret = TEST_FAIL;
			goto out;
		}

		fp = fopen(path, "rb");
		n = fp ? (int)fread(magic, 1, 2, fp) : 0;
		if (fp)
			fclose(fp);

		gz = gzopen(path, "rb");
		if (n != 2 || magic[0] != 0x1f || magic[1] != 0x8b || !gz) {
			if (gz)
				gzclose(gz);
			unlink(path);
			ret = TEST_FAIL;
			goto out;
		}

		n = gzread(gz, decoded, sizeof(decoded));
		gzclose(gz);
		unlink(path);

		if (n != (int)sizeof(exp_submsg) ||
		    memcmp(decoded, exp_submsg, sizeof(exp_submsg)) != 0)
			ret = TEST_FAIL;
	}
#endif

out:
	pprof_buf__exit(&sub);
	pprof_buf__exit(&outer);
	return ret;
}

static struct test_case tests__pprof_proto[] = {
	TEST_CASE("varints and proto3 scalar defaults", varint_and_scalars),
	TEST_CASE("string_table and packed repeated fields",
		  string_table_and_packed),
	TEST_CASE("submessage framing and gzip round-trip", submsg_and_gzip),
	{	.name = NULL, }
};

struct test_suite suite__pprof_proto = {
	.desc = "pprof protobuf wire encoder",
	.test_cases = tests__pprof_proto,
};
