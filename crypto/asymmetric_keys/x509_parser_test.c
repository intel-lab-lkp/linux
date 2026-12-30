// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the X.509 certificate parser.
 *
 * The cases build a minimal certificate in memory, vary the Subject or Issuer
 * name, and call x509_cert_parse().  The key and signature are dummies, so
 * Issuer and Subject must differ or the parser tries to verify the signature
 * as a self-signed certificate.  The authorityKeyIdentifier cases use the same
 * name for both, so a failed self-signature check shows up as a parse error.
 */
#include <crypto/hash.h>
#include <kunit/test.h>
#include <linux/cleanup.h>
#include <linux/crypto.h>
#include <linux/err.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "x509_parser.h"

/* Name DERs: empty, CN=x, CN=y, and one whose member is not a SET. */
static const u8 name_empty[] = { 0x30, 0x00 };
static const u8 name_cn[] = {
	0x30, 0x0c, 0x31, 0x0a, 0x30, 0x08, 0x06, 0x03, 0x55, 0x04, 0x03,
	0x0c, 0x01, 0x78
};

static const u8 name_other_cn[] = {
	0x30, 0x0c, 0x31, 0x0a, 0x30, 0x08, 0x06, 0x03, 0x55, 0x04, 0x03,
	0x0c, 0x01, 0x79
};

static const u8 name_not_a_set[] = { 0x30, 0x03, 0x02, 0x01, 0x00 };

static const u8 cert_version[] = { 0xa0, 0x03, 0x02, 0x01, 0x02 };
static const u8 cert_serial[] = { 0x02, 0x01, 0x01 };
/* sha256WithRSAEncryption, NULL parameters */
static const u8 cert_sig_algo[] = {
	0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01,
	0x0b, 0x05, 0x00
};

/* 2026-01-01 to 2036-01-01 */
static const u8 cert_validity[] = {
	0x30, 0x1e,
	0x17, 0x0d, '2', '6', '0', '1', '0', '1', '0', '0', '0', '0', '0', '0', 'Z',
	0x17, 0x0d, '3', '6', '0', '1', '0', '1', '0', '0', '0', '0', '0', '0', 'Z'
};

/* rsaEncryption with a dummy 4-byte key; the key is not parsed here */
static const u8 cert_spki[] = {
	0x30, 0x16,
	0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01,
	0x01, 0x05, 0x00,
	0x03, 0x05, 0x00, 0x01, 0x02, 0x03, 0x04
};

static const u8 cert_signature[] = { 0x03, 0x05, 0x00, 0x01, 0x02, 0x03, 0x04 };

/* Write tag, length (up to 65535) and @len bytes of @val at @out. */
static u8 *put_tlv(u8 *out, u8 tag, const u8 *val, size_t len)
{
	*out++ = tag;
	if (len > 255) {
		*out++ = 0x82;
		*out++ = len >> 8;
	} else if (len > 127) {
		*out++ = 0x81;
	}
	*out++ = len;
	memcpy(out, val, len);
	return out + len;
}

static u8 *put_raw(u8 *out, const u8 *val, size_t len)
{
	memcpy(out, val, len);
	return out + len;
}

/*
 * Big enough for the fixed parts (101 bytes with their headers), names of up
 * to 64 bytes and extensions of up to 512 bytes with their two headers.
 */
#define CERT_BUF_SIZE	1024

static struct x509_certificate *parse_cert_ext(struct kunit *test,
					       const u8 *issuer, size_t issuer_len,
					       const u8 *subject, size_t subject_len,
					       const u8 *exts, size_t exts_len)
{
	/* The parsed certificate keeps pointers into @cert. */
	u8 *cert = kunit_kzalloc(test, CERT_BUF_SIZE, GFP_KERNEL);
	u8 *tbs = kunit_kzalloc(test, CERT_BUF_SIZE, GFP_KERNEL);
	u8 *body = kunit_kzalloc(test, CERT_BUF_SIZE, GFP_KERNEL);
	u8 *ext_seq = kunit_kzalloc(test, CERT_BUF_SIZE, GFP_KERNEL);
	u8 *p = tbs, *q = body;

	KUNIT_ASSERT_NOT_NULL(test, cert);
	KUNIT_ASSERT_NOT_NULL(test, tbs);
	KUNIT_ASSERT_NOT_NULL(test, body);
	KUNIT_ASSERT_NOT_NULL(test, ext_seq);
	KUNIT_ASSERT_LE(test, issuer_len + subject_len, 64);
	KUNIT_ASSERT_LE(test, exts_len, 512);

	p = put_raw(p, cert_version, sizeof(cert_version));
	p = put_raw(p, cert_serial, sizeof(cert_serial));
	p = put_raw(p, cert_sig_algo, sizeof(cert_sig_algo));
	p = put_raw(p, issuer, issuer_len);
	p = put_raw(p, cert_validity, sizeof(cert_validity));
	p = put_raw(p, subject, subject_len);
	p = put_raw(p, cert_spki, sizeof(cert_spki));
	if (exts_len) {
		/* extensions [3] EXPLICIT SEQUENCE OF Extension */
		u8 *e = put_tlv(ext_seq, 0x30, exts, exts_len);

		p = put_tlv(p, 0xa3, ext_seq, e - ext_seq);
	}

	q = put_tlv(q, 0x30, tbs, p - tbs);
	q = put_raw(q, cert_sig_algo, sizeof(cert_sig_algo));
	q = put_raw(q, cert_signature, sizeof(cert_signature));
	p = put_tlv(cert, 0x30, body, q - body);

	return x509_cert_parse(cert, p - cert);
}

static struct x509_certificate *parse_cert(struct kunit *test,
					   const u8 *issuer, size_t issuer_len,
					   const u8 *subject, size_t subject_len)
{
	return parse_cert_ext(test, issuer, issuer_len, subject, subject_len,
			      NULL, 0);
}

/* RFC 5280 allows an empty Subject, so the certificate must parse. */
static void x509_empty_subject(struct kunit *test)
{
	struct x509_certificate *cert __free(x509_free_certificate) =
		parse_cert(test, name_other_cn, sizeof(name_other_cn),
			   name_empty, sizeof(name_empty));

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, cert);
	/* raw_subject_size counts the contents, not the tag and length. */
	KUNIT_EXPECT_EQ(test, cert->raw_subject_size, 0);
}

/* Control: the same certificate with a one-RDN Subject parses. */
static void x509_named_subject(struct kunit *test)
{
	struct x509_certificate *cert __free(x509_free_certificate) =
		parse_cert(test, name_other_cn, sizeof(name_other_cn),
			   name_cn, sizeof(name_cn));

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, cert);
	KUNIT_EXPECT_EQ(test, cert->raw_subject_size, sizeof(name_cn) - 2);
}

/* A Subject member that is not a SET must be rejected, not looped over. */
static void x509_subject_not_a_set(struct kunit *test)
{
	struct x509_certificate *cert __free(x509_free_certificate) =
		parse_cert(test, name_other_cn, sizeof(name_other_cn),
			   name_not_a_set, sizeof(name_not_a_set));

	KUNIT_EXPECT_EQ(test, PTR_ERR_OR_ZERO(cert), -EBADMSG);
}

/* The Issuer must not be empty. */
static void x509_empty_issuer(struct kunit *test)
{
	struct x509_certificate *cert __free(x509_free_certificate) =
		parse_cert(test, name_empty, sizeof(name_empty),
			   name_cn, sizeof(name_cn));

	KUNIT_EXPECT_EQ(test, PTR_ERR_OR_ZERO(cert), -EBADMSG);
}

/*
 * Extensions for the authorityKeyIdentifier cases.  The obsolete form
 * (2.5.29.1) is SEQUENCE { [0] keyIdentifier, [1] Name, [2] serial }.
 */
static const u8 kid_old[] = { 0xde, 0xad, 0xbe, 0xef };
static const u8 kid_new[] = { 0xca, 0xfe, 0xba, 0xbe };

static const u8 ext_old_akid[] = {
	0x30, 0x1f, 0x06, 0x03, 0x55, 0x1d, 0x01, 0x04, 0x18,
	0x30, 0x16,
	0x80, 0x04, 0xde, 0xad, 0xbe, 0xef,
	0xa1, 0x0e,
	0x30, 0x0c, 0x31, 0x0a, 0x30, 0x08, 0x06, 0x03, 0x55, 0x04, 0x03,
	0x0c, 0x01, 0x78
};

static const u8 ext_new_akid[] = {
	0x30, 0x0f, 0x06, 0x03, 0x55, 0x1d, 0x23, 0x04, 0x08,
	0x30, 0x06, 0x80, 0x04, 0xca, 0xfe, 0xba, 0xbe
};

static const u8 ext_skid[] = {
	0x30, 0x0d, 0x06, 0x03, 0x55, 0x1d, 0x0e, 0x04, 0x06,
	0x04, 0x04, 0xca, 0xfe, 0xba, 0xbe
};

static void expect_auth_id1(struct kunit *test, struct x509_certificate *cert,
			    const u8 *kid, size_t kid_len)
{
	const struct asymmetric_key_id *id;

	/* EXPECT and return, so that the caller still frees @cert. */
	KUNIT_EXPECT_NOT_ERR_OR_NULL(test, cert);
	if (IS_ERR_OR_NULL(cert))
		return;
	KUNIT_EXPECT_FALSE(test, cert->self_signed);
	id = cert->sig->auth_ids[1];
	KUNIT_EXPECT_NOT_NULL(test, id);
	if (!id)
		return;
	KUNIT_EXPECT_EQ(test, id->len, kid_len);
	if (id->len == kid_len)
		KUNIT_EXPECT_MEMEQ(test, id->data, kid, kid_len);
}

/*
 * The self-issued cases rely on the parser checking the dummy signature.
 * Without sha256 it marks the signature unsupported and skips the check, and
 * without rsa the check fails for another reason.
 */
static void need_sig_check(struct kunit *test)
{
	if (!crypto_has_shash("sha256", 0, 0))
		kunit_skip(test, "sha256 not available");
	if (!crypto_has_alg("rsa", 0, 0))
		kunit_skip(test, "rsa not available");
}

/* Parse the self-issued certificate with these extensions, return the error. */
static int self_issued_err(struct kunit *test, const u8 *ext, size_t ext_len)
{
	struct x509_certificate *cert __free(x509_free_certificate) =
		parse_cert_ext(test, name_cn, sizeof(name_cn),
			       name_cn, sizeof(name_cn), ext, ext_len);

	return PTR_ERR_OR_ZERO(cert);
}

/*
 * Control: Subject == Issuer and no AKID, so the dummy signature is checked
 * against the certificate's own dummy key and the parse fails.
 */
static void x509_self_issued_no_akid(struct kunit *test)
{
	need_sig_check(test);

	KUNIT_EXPECT_LT(test, self_issued_err(test, NULL, 0), 0);
}

/* The self-issued certificate with these extensions parses, with @kid used. */
static void expect_kid_used(struct kunit *test, const u8 *ext, size_t ext_len,
			    const u8 *kid, size_t kid_len)
{
	struct x509_certificate *cert __free(x509_free_certificate) =
		parse_cert_ext(test, name_cn, sizeof(name_cn),
			       name_cn, sizeof(name_cn), ext, ext_len);

	expect_auth_id1(test, cert, kid, kid_len);
}

/*
 * The self-signature check fails and the obsolete AKID names another key, so
 * the certificate is not self-signed.
 */
static void x509_old_akid(struct kunit *test)
{
	need_sig_check(test);
	expect_kid_used(test, ext_old_akid, sizeof(ext_old_akid),
			kid_old, sizeof(kid_old));
}

/*
 * A malformed obsolete AKID is ignored, so the certificate fails exactly like
 * the control, rather than being rejected for the extension.
 */
static void expect_like_control(struct kunit *test, const u8 *ext,
				size_t ext_len)
{
	int control = self_issued_err(test, NULL, 0);

	KUNIT_EXPECT_LT(test, control, 0);
	KUNIT_EXPECT_EQ(test, self_issued_err(test, ext, ext_len), control);
}

/*
 * Self-signed P-256 certificate, CN=x, with no subjectKeyIdentifier and a
 * 2.5.29.1 extension that has kid_old as its keyIdentifier and names the
 * certificate itself by issuer and serial number, as makecert.exe does.
 */
static const u8 cert_self_signed_old_akid[] = {
	0x30, 0x82, 0x01, 0x2c, 0x30, 0x81, 0xd3, 0xa0, 0x03, 0x02, 0x01, 0x02,
	0x02, 0x01, 0x01, 0x30, 0x0a, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d,
	0x04, 0x03, 0x02, 0x30, 0x0c, 0x31, 0x0a, 0x30, 0x08, 0x06, 0x03, 0x55,
	0x04, 0x03, 0x0c, 0x01, 0x78, 0x30, 0x1e, 0x17, 0x0d, 0x32, 0x36, 0x30,
	0x31, 0x30, 0x31, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x5a, 0x17, 0x0d,
	0x33, 0x36, 0x30, 0x31, 0x30, 0x31, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30,
	0x5a, 0x30, 0x0c, 0x31, 0x0a, 0x30, 0x08, 0x06, 0x03, 0x55, 0x04, 0x03,
	0x0c, 0x01, 0x78, 0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2a, 0x86, 0x48,
	0xce, 0x3d, 0x02, 0x01, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03,
	0x01, 0x07, 0x03, 0x42, 0x00, 0x04, 0x6c, 0x86, 0x6d, 0x06, 0x55, 0xc3,
	0xfa, 0x37, 0xb4, 0xff, 0x30, 0x1e, 0x5c, 0xfd, 0xb4, 0xae, 0xa6, 0x40,
	0xb4, 0xe8, 0x3b, 0x4a, 0x1e, 0x34, 0xe3, 0x88, 0x83, 0x64, 0x3f, 0x87,
	0xba, 0x46, 0xbc, 0x0f, 0x80, 0x1b, 0xc0, 0x9a, 0xe6, 0xa5, 0x86, 0x5b,
	0xdd, 0x51, 0xa0, 0x4c, 0xaf, 0xfa, 0x69, 0x52, 0xf8, 0x32, 0x5d, 0xe5,
	0x85, 0xfd, 0x6a, 0x78, 0x42, 0xb8, 0x84, 0xa5, 0xa1, 0x5c, 0xa3, 0x26,
	0x30, 0x24, 0x30, 0x22, 0x06, 0x03, 0x55, 0x1d, 0x01, 0x04, 0x1b, 0x30,
	0x19, 0x80, 0x04, 0xde, 0xad, 0xbe, 0xef, 0xa1, 0x0e, 0x30, 0x0c, 0x31,
	0x0a, 0x30, 0x08, 0x06, 0x03, 0x55, 0x04, 0x03, 0x0c, 0x01, 0x78, 0x82,
	0x01, 0x01, 0x30, 0x0a, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04,
	0x03, 0x02, 0x03, 0x48, 0x00, 0x30, 0x45, 0x02, 0x20, 0x4b, 0x90, 0x31,
	0x78, 0x30, 0x70, 0xcc, 0xb0, 0xf1, 0x0e, 0xf1, 0x82, 0x2f, 0x6a, 0xe6,
	0xb0, 0x8b, 0xe5, 0xe3, 0xcc, 0x5c, 0x5c, 0x01, 0x1d, 0xef, 0xdc, 0x46,
	0x6c, 0x43, 0xfa, 0xa0, 0x1d, 0x02, 0x21, 0x00, 0xa9, 0x72, 0x25, 0x4d,
	0xba, 0x51, 0xab, 0xd4, 0x52, 0x8f, 0x01, 0x2f, 0xc8, 0x1b, 0xcf, 0x22,
	0xcc, 0x41, 0x1e, 0xc6, 0x23, 0xab, 0x5c, 0xb9, 0xb2, 0xe3, 0xac, 0x14,
	0x33, 0xb6, 0x18, 0x20
};

/* Where the serial number in its 2.5.29.1 extension is */
#define OLD_AKID_SERIAL_OFFSET	217

/*
 * If the self-signature is good, the obsolete AKID is not used, even though
 * its keyIdentifier can't be matched to the certificate.  The certificate is
 * still found by name (auth_ids[2]) in a keyring that already trusts its key.
 * With the signature damaged, it is still rejected.  With the serial number
 * in the obsolete AKID changed, the signature is bad as well, but the
 * extension names another certificate, so it is used.
 */
static void x509_old_akid_self_signed(struct kunit *test)
{
	size_t len = sizeof(cert_self_signed_old_akid);
	u8 *bad, *other;

	if (!crypto_has_shash("sha256", 0, 0))
		kunit_skip(test, "sha256 not available");
	if (!crypto_has_alg("x962(ecdsa-nist-p256)", 0, 0))
		kunit_skip(test, "ecdsa-nist-p256 not available");

	bad = kunit_kmalloc(test, len, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bad);
	memcpy(bad, cert_self_signed_old_akid, len);
	bad[len - 1] ^= 1;

	other = kunit_kmalloc(test, len, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, other);
	memcpy(other, cert_self_signed_old_akid, len);
	KUNIT_ASSERT_EQ(test, other[OLD_AKID_SERIAL_OFFSET], 1);
	other[OLD_AKID_SERIAL_OFFSET] = 2;

	struct x509_certificate *cert __free(x509_free_certificate) =
		x509_cert_parse(cert_self_signed_old_akid, len);
	struct x509_certificate *bad_cert __free(x509_free_certificate) =
		x509_cert_parse(bad, len);
	struct x509_certificate *other_cert __free(x509_free_certificate) =
		x509_cert_parse(other, len);

	KUNIT_EXPECT_NOT_ERR_OR_NULL(test, cert);
	if (!IS_ERR_OR_NULL(cert)) {
		KUNIT_EXPECT_TRUE(test, cert->self_signed);
		KUNIT_EXPECT_NULL(test, cert->sig->auth_ids[1]);
		KUNIT_EXPECT_NOT_NULL(test, cert->sig->auth_ids[2]);
	}
	KUNIT_EXPECT_TRUE(test, IS_ERR(bad_cert));
	expect_auth_id1(test, other_cert, kid_old, sizeof(kid_old));
}

/*
 * With Issuer != Subject the obsolete AKID is not used, so the signer is
 * still found by Issuer name (auth_ids[2]), as before it was recognised.
 */
static void x509_old_akid_not_self_issued(struct kunit *test)
{
	struct x509_certificate *cert __free(x509_free_certificate) =
		parse_cert_ext(test, name_cn, sizeof(name_cn),
			       name_other_cn, sizeof(name_other_cn),
			       ext_old_akid, sizeof(ext_old_akid));

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, cert);
	KUNIT_EXPECT_NULL(test, cert->sig->auth_ids[0]);
	KUNIT_EXPECT_NULL(test, cert->sig->auth_ids[1]);
	KUNIT_EXPECT_NOT_NULL(test, cert->sig->auth_ids[2]);
}

/* With both forms present, 2.5.29.35 wins whichever comes first. */
static void x509_old_and_new_akid(struct kunit *test)
{
	u8 exts[sizeof(ext_old_akid) + sizeof(ext_new_akid)];
	int i;

	for (i = 0; i < 2; i++) {
		if (i == 0) {
			memcpy(exts, ext_old_akid, sizeof(ext_old_akid));
			memcpy(exts + sizeof(ext_old_akid), ext_new_akid,
			       sizeof(ext_new_akid));
		} else {
			memcpy(exts, ext_new_akid, sizeof(ext_new_akid));
			memcpy(exts + sizeof(ext_new_akid), ext_old_akid,
			       sizeof(ext_old_akid));
		}

		expect_kid_used(test, exts, sizeof(exts),
				kid_new, sizeof(kid_new));
	}
}

/*
 * An AKID that names the certificate's own key makes it self-signed.  When
 * that signature is bad, the obsolete AKID must not get it accepted: neither
 * one that names another key next to a 2.5.29.35 extension that names this
 * one, nor one that names this key itself.
 */
static void x509_old_akid_bad_self_sig(struct kunit *test)
{
	u8 exts[sizeof(ext_skid) + sizeof(ext_new_akid) + sizeof(ext_old_akid)];
	u8 *p;

	need_sig_check(test);
	p = put_raw(exts, ext_skid, sizeof(ext_skid));
	p = put_raw(p, ext_new_akid, sizeof(ext_new_akid));
	p = put_raw(p, ext_old_akid, sizeof(ext_old_akid));
	expect_like_control(test, exts, p - exts);

	p = put_raw(exts, ext_skid, sizeof(ext_skid));
	memcpy(p - sizeof(kid_old), kid_old, sizeof(kid_old));
	p = put_raw(p, ext_old_akid, sizeof(ext_old_akid));
	expect_like_control(test, exts, p - exts);
}

/*
 * Next to a subjectKeyIdentifier, the obsolete AKID is used if it names
 * another key, even one whose keyIdentifier starts like this one's, but not
 * if its keyIdentifier is empty.
 */
static void x509_old_akid_with_skid(struct kunit *test)
{
	static const u8 ext_prefix[] = {
		0x30, 0x0e, 0x06, 0x03, 0x55, 0x1d, 0x01, 0x04, 0x07,
		0x30, 0x05, 0x80, 0x03, 0xca, 0xfe, 0xba
	};
	static const u8 ext_empty[] = {
		0x30, 0x0b, 0x06, 0x03, 0x55, 0x1d, 0x01, 0x04, 0x04,
		0x30, 0x02, 0x80, 0x00
	};
	u8 exts[sizeof(ext_skid) + sizeof(ext_old_akid)];
	u8 *p, *q;

	need_sig_check(test);
	p = put_raw(exts, ext_skid, sizeof(ext_skid));

	q = put_raw(p, ext_old_akid, sizeof(ext_old_akid));
	expect_kid_used(test, exts, q - exts, kid_old, sizeof(kid_old));

	q = put_raw(p, ext_prefix, sizeof(ext_prefix));
	expect_kid_used(test, exts, q - exts, ext_prefix + 13, 3);

	q = put_raw(p, ext_empty, sizeof(ext_empty));
	expect_like_control(test, exts, q - exts);
}

/*
 * Encodings of the 2.5.29.1 value, each either used (its keyIdentifier
 * becomes auth_ids[1]) or ignored (the certificate fails like the control).
 * The certificate's own Issuer is CN=x and its serial number is 1.  Both are
 * followed by a 0x30 byte in the certificate, as are the longer ones here.
 * The BIG_* cases are built at run time because they need long lengths.
 */
enum { SMALL, BIG_SEQ_81, BIG_SEQ_82, BIG_KID_81, BIG_SEQ_INDEF };

struct old_akid_case {
	const char *desc;
	int kind;
	bool used;
	u8 len;
	u8 val[40];
};

static const struct old_akid_case old_akid_cases[] = {
	{
		"kid", SMALL, true, 8,
		{ 0x30, 0x06, 0x80, 0x04, 0xde, 0xad, 0xbe, 0xef },
	},
	{
		"kid+serial", SMALL, true, 11,
		{ 0x30, 0x09, 0x80, 0x04, 0xde, 0xad, 0xbe, 0xef, 0x82, 0x01,
		  0x01 },
	},
	{
		"own name+other serial", SMALL, true, 27,
		{ 0x30, 0x19, 0x80, 0x04, 0xde, 0xad, 0xbe, 0xef, 0xa1, 0x0e,
		  0x30, 0x0c, 0x31, 0x0a, 0x30, 0x08, 0x06, 0x03, 0x55, 0x04,
		  0x03, 0x0c, 0x01, 0x78, 0x82, 0x01, 0x02 },
	},
	{
		"own name+longer serial", SMALL, true, 28,
		{ 0x30, 0x1a, 0x80, 0x04, 0xde, 0xad, 0xbe, 0xef, 0xa1, 0x0e,
		  0x30, 0x0c, 0x31, 0x0a, 0x30, 0x08, 0x06, 0x03, 0x55, 0x04,
		  0x03, 0x0c, 0x01, 0x78, 0x82, 0x02, 0x01, 0x30 },
	},
	{
		"other name+own serial", SMALL, true, 27,
		{ 0x30, 0x19, 0x80, 0x04, 0xde, 0xad, 0xbe, 0xef, 0xa1, 0x0e,
		  0x30, 0x0c, 0x31, 0x0a, 0x30, 0x08, 0x06, 0x03, 0x55, 0x04,
		  0x03, 0x0c, 0x01, 0x79, 0x82, 0x01, 0x01 },
	},
	{
		"longer name+own serial", SMALL, true, 28,
		{ 0x30, 0x1a, 0x80, 0x04, 0xde, 0xad, 0xbe, 0xef, 0xa1, 0x0f,
		  0x30, 0x0d, 0x31, 0x0a, 0x30, 0x08, 0x06, 0x03, 0x55, 0x04,
		  0x03, 0x0c, 0x01, 0x78, 0x30, 0x82, 0x01, 0x01 },
	},
	{
		"name missing", SMALL, false, 10,
		{ 0x30, 0x08, 0x80, 0x04, 0xde, 0xad, 0xbe, 0xef, 0xa1, 0x00 },
	},
	{
		"name not a seq", SMALL, false, 14,
		{ 0x30, 0x0c, 0x80, 0x04, 0xde, 0xad, 0xbe, 0xef, 0xa1, 0x04,
		  0xa4, 0x02, 0x30, 0x00 },
	},
	{
		"name with trailing data", SMALL, false, 14,
		{ 0x30, 0x0c, 0x80, 0x04, 0xde, 0xad, 0xbe, 0xef, 0xa1, 0x04,
		  0x30, 0x00, 0x05, 0x00 },
	},
	{
		"name past end", SMALL, false, 12,
		{ 0x30, 0x0a, 0x80, 0x04, 0xde, 0xad, 0xbe, 0xef, 0xa1, 0x02,
		  0x30, 0x01 },
	},
	{
		"own name+own serial", SMALL, false, 27,
		{ 0x30, 0x19, 0x80, 0x04, 0xde, 0xad, 0xbe, 0xef, 0xa1, 0x0e,
		  0x30, 0x0c, 0x31, 0x0a, 0x30, 0x08, 0x06, 0x03, 0x55, 0x04,
		  0x03, 0x0c, 0x01, 0x78, 0x82, 0x01, 0x01 },
	},
	{
		"seq non-minimal 81", SMALL, false, 9,
		{ 0x30, 0x81, 0x06, 0x80, 0x04, 0xde, 0xad, 0xbe, 0xef },
	},
	{
		"seq non-minimal 82", SMALL, false, 10,
		{ 0x30, 0x82, 0x00, 0x06, 0x80, 0x04, 0xde, 0xad, 0xbe, 0xef },
	},
	{
		"seq 83", SMALL, false, 11,
		{ 0x30, 0x83, 0x00, 0x00, 0x06, 0x80, 0x04, 0xde, 0xad, 0xbe,
		  0xef },
	},
	{
		"seq shorter than value", SMALL, false, 11,
		{ 0x30, 0x06, 0x80, 0x04, 0xde, 0xad, 0xbe, 0xef, 0x82, 0x01,
		  0x01 },
	},
	{
		"seq longer than value", SMALL, false, 8,
		{ 0x30, 0x07, 0x80, 0x04, 0xde, 0xad, 0xbe, 0xef },
	},
	{
		"not a seq", SMALL, false, 8,
		{ 0x31, 0x06, 0x80, 0x04, 0xde, 0xad, 0xbe, 0xef },
	},
	{
		"kid wrong tag", SMALL, false, 8,
		{ 0x30, 0x06, 0x04, 0x04, 0xde, 0xad, 0xbe, 0xef },
	},
	{
		"kid constructed", SMALL, false, 8,
		{ 0x30, 0x06, 0xa0, 0x04, 0xde, 0xad, 0xbe, 0xef },
	},
	{
		"kid empty", SMALL, false, 4,
		{ 0x30, 0x02, 0x80, 0x00 },
	},
	{
		"kid non-minimal 81", SMALL, false, 9,
		{ 0x30, 0x07, 0x80, 0x81, 0x04, 0xde, 0xad, 0xbe, 0xef },
	},
	{
		"kid past end", SMALL, false, 8,
		{ 0x30, 0x06, 0x80, 0x05, 0xde, 0xad, 0xbe, 0xef },
	},
	{
		"no kid", SMALL, false, 5,
		{ 0x30, 0x03, 0x82, 0x01, 0x01 },
	},
	{
		"serial then name", SMALL, false, 27,
		{ 0x30, 0x19, 0x80, 0x04, 0xde, 0xad, 0xbe, 0xef, 0x82, 0x01,
		  0x01, 0xa1, 0x0e, 0x30, 0x0c, 0x31, 0x0a, 0x30, 0x08, 0x06,
		  0x03, 0x55, 0x04, 0x03, 0x0c, 0x01, 0x78 },
	},
	{
		"name twice", SMALL, false, 40,
		{ 0x30, 0x26, 0x80, 0x04, 0xde, 0xad, 0xbe, 0xef, 0xa1, 0x0e,
		  0x30, 0x0c, 0x31, 0x0a, 0x30, 0x08, 0x06, 0x03, 0x55, 0x04,
		  0x03, 0x0c, 0x01, 0x78, 0xa1, 0x0e, 0x30, 0x0c, 0x31, 0x0a,
		  0x30, 0x08, 0x06, 0x03, 0x55, 0x04, 0x03, 0x0c, 0x01, 0x78 },
	},
	{
		"serial twice", SMALL, false, 14,
		{ 0x30, 0x0c, 0x80, 0x04, 0xde, 0xad, 0xbe, 0xef, 0x82, 0x01,
		  0x01, 0x82, 0x01, 0x01 },
	},
	{
		"lone trailing byte", SMALL, false, 9,
		{ 0x30, 0x07, 0x80, 0x04, 0xde, 0xad, 0xbe, 0xef, 0x82 },
	},
	{
		"truncated long length", SMALL, false, 10,
		{ 0x30, 0x08, 0x80, 0x04, 0xde, 0xad, 0xbe, 0xef, 0x82, 0x81 },
	},
	{
		"serial non-minimal 81", SMALL, false, 12,
		{ 0x30, 0x0a, 0x80, 0x04, 0xde, 0xad, 0xbe, 0xef, 0x82, 0x81,
		  0x01, 0x01 },
	},
	{
		"serial past end", SMALL, false, 11,
		{ 0x30, 0x09, 0x80, 0x04, 0xde, 0xad, 0xbe, 0xef, 0x82, 0x05,
		  0x01 },
	},
	{ "seq long form 81", BIG_SEQ_81, true },
	{ "seq long form 82", BIG_SEQ_82, true },
	{ "kid long form 81", BIG_KID_81, true },
	{ "seq indefinite", BIG_SEQ_INDEF, false },
};

static void old_akid_case_desc(const struct old_akid_case *c, char *desc)
{
	strscpy(desc, c->desc, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(old_akid, old_akid_cases, old_akid_case_desc);

/* [1] Name with one commonName of @cn_len bytes; @tmp is scratch space. */
static u8 *put_old_akid_name(u8 *out, u8 *tmp, size_t cn_len)
{
	static const u8 oid_cn[] = { 0x06, 0x03, 0x55, 0x04, 0x03 };
	u8 *cn = tmp, *a = tmp + 512, *b = tmp + 1024, *p;

	memset(cn, 'x', cn_len);
	p = put_raw(a, oid_cn, sizeof(oid_cn));
	p = put_tlv(p, 0x0c, cn, cn_len);		/* AttributeTypeAndValue */
	p = put_tlv(b, 0x30, a, p - a);
	p = put_tlv(a, 0x31, b, p - b);			/* RDN */
	p = put_tlv(b, 0x30, a, p - a);			/* Name */
	return put_tlv(out, 0xa1, b, p - b);
}

/*
 * Build a BIG_* value at @out and return its length.  @kid and @kid_len are
 * set to the keyIdentifier it carries.
 */
static size_t build_big_old_akid(struct kunit *test, int kind, u8 *out,
				 const u8 **kid, size_t *kid_len)
{
	u8 *tmp = kunit_kzalloc(test, 1536, GFP_KERNEL);
	u8 *seq = kunit_kzalloc(test, 512, GFP_KERNEL);
	u8 *big_kid = kunit_kzalloc(test, 130, GFP_KERNEL);
	u8 *p = seq;

	KUNIT_ASSERT_NOT_NULL(test, tmp);
	KUNIT_ASSERT_NOT_NULL(test, seq);
	KUNIT_ASSERT_NOT_NULL(test, big_kid);
	*kid = kid_old;
	*kid_len = sizeof(kid_old);

	switch (kind) {
	case BIG_SEQ_81:	/* 131 bytes of contents */
		p = put_tlv(p, 0x80, kid_old, sizeof(kid_old));
		p = put_old_akid_name(p, tmp, 110);
		break;
	case BIG_SEQ_82:	/* over 255 bytes of contents */
		p = put_tlv(p, 0x80, kid_old, sizeof(kid_old));
		p = put_old_akid_name(p, tmp, 260);
		break;
	case BIG_KID_81:	/* a 130-byte keyIdentifier */
		memset(big_kid, 0xa5, 130);
		p = put_tlv(p, 0x80, big_kid, 130);
		*kid = big_kid;
		*kid_len = 130;
		break;
	case BIG_SEQ_INDEF:	/* 0x80 is indefinite, not a length of 128 */
		p = put_tlv(p, 0x80, kid_old, sizeof(kid_old));
		p = put_old_akid_name(p, tmp, 107);
		KUNIT_ASSERT_EQ(test, p - seq, 128);
		out[0] = 0x30;
		out[1] = 0x80;
		memcpy(out + 2, seq, p - seq);
		return 2 + (p - seq);
	}
	return put_tlv(out, 0x30, seq, p - seq) - out;
}

static void x509_old_akid_encodings(struct kunit *test)
{
	static const u8 ext_oid[] = { 0x06, 0x03, 0x55, 0x1d, 0x01 };
	const struct old_akid_case *c = test->param_value;
	u8 *val = kunit_kzalloc(test, 512, GFP_KERNEL);
	u8 *body = kunit_kzalloc(test, 512, GFP_KERNEL);
	u8 *ext = kunit_kzalloc(test, 512, GFP_KERNEL);
	const u8 *kid = kid_old;
	size_t kid_len = sizeof(kid_old), len;
	u8 *p;

	need_sig_check(test);
	KUNIT_ASSERT_NOT_NULL(test, val);
	KUNIT_ASSERT_NOT_NULL(test, body);
	KUNIT_ASSERT_NOT_NULL(test, ext);
	if (c->kind == SMALL) {
		memcpy(val, c->val, c->len);
		len = c->len;
	} else {
		len = build_big_old_akid(test, c->kind, val, &kid, &kid_len);
	}

	/* Extension ::= SEQUENCE { extnID, extnValue OCTET STRING } */
	p = put_raw(body, ext_oid, sizeof(ext_oid));
	p = put_tlv(p, 0x04, val, len);
	p = put_tlv(ext, 0x30, body, p - body);

	if (c->used)
		expect_kid_used(test, ext, p - ext, kid, kid_len);
	else
		expect_like_control(test, ext, p - ext);
}

static struct kunit_case x509_parser_cases[] = {
	KUNIT_CASE(x509_empty_subject),
	KUNIT_CASE(x509_named_subject),
	KUNIT_CASE(x509_subject_not_a_set),
	KUNIT_CASE(x509_empty_issuer),
	KUNIT_CASE(x509_self_issued_no_akid),
	KUNIT_CASE(x509_old_akid),
	KUNIT_CASE(x509_old_akid_self_signed),
	KUNIT_CASE(x509_old_akid_not_self_issued),
	KUNIT_CASE(x509_old_and_new_akid),
	KUNIT_CASE(x509_old_akid_bad_self_sig),
	KUNIT_CASE(x509_old_akid_with_skid),
	KUNIT_CASE_PARAM(x509_old_akid_encodings, old_akid_gen_params),
	{}
};

static struct kunit_suite x509_parser_suite = {
	.name = "x509_parser",
	.test_cases = x509_parser_cases,
};

kunit_test_suite(x509_parser_suite);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("KUnit tests for the X.509 certificate parser");
