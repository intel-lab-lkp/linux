// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (C) 2026 Opinsys Oy */

#define _GNU_SOURCE
#include <errno.h>
#include <linux/capability.h>
#include <linux/keyctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "../kselftest_harness.h"
#include "dm-crypt.h"
#include "evm.h"
#include "lifecycle.h"
#include "policy.h"

#define LORE "https://lore.kernel.org/r/"
#define COVER LORE "20261214021420.1799762-1-jarkko@kernel.org/"

#define OWNER "new 32 keyhandle=40000001"
#define AUTH_VALUE OWNER " blobauth=test policydigest=" \
	"8fcd2169ab92694e0c633f1ab772842b8241bbc20288981fc7ac1eddc1fddb0e"

/* TPM2B_PUBLIC of the P-256 signer followed by an empty policyRef. */
#define SIGNER "00560023000b00040040000000100010000300100020" \
	"eb9b75c3ebaf5b01a4ae674b728216623caf89183b9e5de4cf7d83cf7b9c9846" \
	"0020ee6bb1a3452878ab388a57a48bbb380d762795729dc0dc39cff1f0d8a0eda33f" \
	"0000"
#define AUTHORIZE "a16a30683066a0040202016aa15e045c" SIGNER "0010"

#define SIGNED_KEY OWNER " policydigest=" \
	"47e2b161cb9e509ae3131c116c2fbdc8190bf40fed44e0532a1b89547c6c3531"
#define SIGNED_KEY_384 OWNER " hash=sha384 policydigest=" \
	"d1d43db5256983b205550fffd3123217d18106d59b74512a7f5bf83847e9ff5e" \
	"5983d8f91dfcdead5c083db102f46c2d"

/*
 * PolicyCommandCode followed by PolicyAuthorize. The signer signs a SHA-256
 * aHash, as the TPM uses the nameAlg of keySign and not the session hash.
 */
#define SIGNED_BRANCH(cc, r, s) \
	"3081c7a181c43081c1300ea0040202016ca1060404" cc \
	"3081aea0040202016aa181a50481a2" SIGNER "0018000b0020" r "0020" s
#define UNSEAL_BRANCH SIGNED_BRANCH("0000015e", \
	"c68de4a41636abacdbfe5257de93b9f9600eda4c0b307c96af834910d1378a0e", \
	"c5e5d7ed625c9090a3d7af591b6437fe51ab09edc940bed7985a08e621a967db")
#define DUPLICATE_BRANCH_384 SIGNED_BRANCH("0000014b", \
	"10dd15140719c3963732b46f2614d09a40fc225e805aee760b5a44d23bb7b857", \
	"1c6d5b1306608788233fbfc2f981b66639fc926b93bbfb340c11ffe9a86b48da")
#define UNSEAL_BRANCH_384 SIGNED_BRANCH("0000015e", \
	"7389716dfc0e74f23ad879c15da6ead2046ddf4d1e224c8a3d4dacd326335d89", \
	"dcfe4e1d28763998361ae60f4d9403ce48cbcb1294ff15cd680cf9eb7f644b4f")

static const char signed_policy[] = AUTHORIZE "a381cd3081ca" UNSEAL_BRANCH;
static const char signed_alternatives[] =
	AUTHORIZE "a382019830820194" DUPLICATE_BRANCH_384 UNSEAL_BRANCH_384;

enum test_op {
	DIRECT_REQUEST,
	POLICY_RELOAD,
	CRYPT_ROUNDTRIP,
	EVM_ROUNDTRIP,
	MODULE_RELOAD,
	TPM_REBIND,
};

struct test {
	const char *title;
	const char *url;
	enum test_op op;
	const char *payload;
	const char *policy;
	const char *options;
	unsigned int key_size;
	enum pcr_variant variant;
	int expected_errno;
	bool drop_caps;
	bool no_owner_required;
};

static int reload_policy(const struct test *test, const struct pcr_policy *pcr,
			 int *result, struct key_error *error)
{
	char load[POLICY_LOAD_SIZE];
	int id, rc;

	id = seal_key("sealed", pcr ? pcr->seal : test->payload, error);
	if (id < 0)
		return id;
	rc = policy_payload(id, pcr, test->policy, test->options, load,
			    sizeof(load), error);
	rc = key_cleanup(error, rc, "unlink sealed key", unlink_key(id));
	if (rc)
		return rc;
	*result = add_key("trusted", "loaded", load);
	return 0;
}

static void check_keyring(struct __test_metadata *_metadata, int ring, int key)
{
	int id;
	long n;

	n = syscall(SYS_keyctl, KEYCTL_READ, ring, &id, sizeof(id));
	ASSERT_LE(0, n) TH_LOG("read session keyring: %m");

	if (!key) {
		EXPECT_EQ(0, n);
		return;
	}

	ASSERT_EQ((long)sizeof(id), n);
	EXPECT_EQ(key, id);
}

static void check_request(struct __test_metadata *_metadata, int ring,
			  int result, int expected_errno)
{
	if (result < 0 && result != -expected_errno)
		TH_LOG("add_key: %s", strerror(-result));
	if (expected_errno) {
		EXPECT_EQ(-expected_errno, result);
		check_keyring(_metadata, ring, 0);
	} else {
		EXPECT_LT(0, result);
		/* A failed request must not leave a key behind either. */
		check_keyring(_metadata, ring, result > 0 ? result : 0);
	}
}

static void check_key(struct __test_metadata *_metadata,
		      const struct test *test, int ring)
{
	struct key_error error = {};
	struct pcr_policy policy;
	int result, rc;

	if (test->variant != PCR_NONE || test->op == CRYPT_ROUNDTRIP ||
	    test->op == EVM_ROUNDTRIP) {
		rc = pcr_policy(test->variant, test->key_size, &policy, &error);
		if (rc)
			goto fail;
	}

	switch (test->op) {
	case DIRECT_REQUEST:
		result = add_key("trusted", "sealed", test->payload);
		if (result == -ENODEV || result == -ENOKEY)
			SKIP(return, "TPM trusted keys required");
		check_request(_metadata, ring, result, test->expected_errno);
		return;
	case POLICY_RELOAD:
		rc = reload_policy(test,
				   test->variant == PCR_NONE ? NULL : &policy,
				   &result, &error);
		if (rc)
			goto fail;
		check_request(_metadata, ring, result, test->expected_errno);
		return;
	case CRYPT_ROUNDTRIP:
		rc = crypt_roundtrip(&policy, &error);
		break;
	case EVM_ROUNDTRIP:
		rc = evm_roundtrip(&policy, &error);
		break;
	case MODULE_RELOAD:
	case TPM_REBIND:
		rc = lifecycle_roundtrip(test->payload, test->op == TPM_REBIND, &error);
		break;
	}
	if (rc)
		goto fail;
	check_keyring(_metadata, ring, 0);
	return;
fail:
	if (error.unavailable && !error.cleanup_error)
		SKIP(return, "%s: %s", error.operation, strerror(-rc));
	EXPECT_EQ(0, rc) TH_LOG("%s: %s", error.operation, strerror(-rc));
	if (error.cleanup_error)
		TH_LOG("%s: %s", error.cleanup, strerror(-error.cleanup_error));
}

static void run_test(struct __test_metadata *_metadata, const struct test *test,
		     int *ring)
{
	struct __user_cap_data_struct caps[_LINUX_CAPABILITY_U32S_3] = {};
	const char *owner = getenv("TRUSTED_KEYS_EMPTY_OWNER");
	const char *vm = getenv("TRUSTED_KEYS_TEST_VM");
	struct __user_cap_header_struct hdr = {
		.version = _LINUX_CAPABILITY_VERSION_3,
	};
	int rc;

	TH_LOG("%s%s%s", test->title, test->url ? ": " : "", test->url ?: "");
	rc = access("/dev/tpmrm0", F_OK);
	if (rc && (errno == ENOENT || errno == EACCES))
		SKIP(return, "TPM 2.0 required");
	ASSERT_EQ(0, rc) TH_LOG("access /dev/tpmrm0: %m");
	if (!test->no_owner_required && (!owner || strcmp(owner, "1")))
		SKIP(return, "set TRUSTED_KEYS_EMPTY_OWNER=1 for an empty owner auth");
	if ((test->op == MODULE_RELOAD || test->op == TPM_REBIND) &&
	    (!vm || strcmp(vm, "1")))
		SKIP(return, "set TRUSTED_KEYS_TEST_VM=1 only in a disposable VM with a vTPM");
	if (test->drop_caps) {
		ASSERT_EQ(0, syscall(SYS_capset, &hdr, caps)) TH_LOG("capset: %m");
	} else if (test->op != DIRECT_REQUEST) {
		ASSERT_EQ(0, syscall(SYS_capget, &hdr, caps)) TH_LOG("capget: %m");
		if (!(caps[CAP_TO_INDEX(CAP_SYS_ADMIN)].effective & CAP_TO_MASK(CAP_SYS_ADMIN)))
			SKIP(return, "CAP_SYS_ADMIN required to seal under the owner hierarchy");
	}
	*ring = syscall(SYS_keyctl, KEYCTL_JOIN_SESSION_KEYRING, NULL);
	if (*ring < 0 && errno == ENOSYS)
		SKIP(return, "CONFIG_KEYS required");
	ASSERT_LT(0, *ring) TH_LOG("join session keyring: %m");
	check_key(_metadata, test, *ring);
}

static void clear_keyring(struct __test_metadata *_metadata, int ring)
{
	if (ring > 0) {
		EXPECT_EQ(0, syscall(SYS_keyctl, KEYCTL_CLEAR, ring))
			TH_LOG("clear session keyring: %m");
	}
}

FIXTURE(parent) { int ring; };
FIXTURE_SETUP(parent) {}
FIXTURE_TEARDOWN(parent) { clear_keyring(_metadata, self->ring); }

FIXTURE(policy) { int ring; };
FIXTURE_SETUP(policy) {}
FIXTURE_TEARDOWN(policy) { clear_keyring(_metadata, self->ring); }

FIXTURE(dm_crypt) { int ring; };
FIXTURE_SETUP(dm_crypt) {}
FIXTURE_TEARDOWN(dm_crypt) { clear_keyring(_metadata, self->ring); }

FIXTURE(evm) { int ring; };
FIXTURE_SETUP(evm) {}
FIXTURE_TEARDOWN(evm) { clear_keyring(_metadata, self->ring); }

FIXTURE(lifecycle) { int ring; };
FIXTURE_SETUP(lifecycle) {}
FIXTURE_TEARDOWN(lifecycle) { clear_keyring(_metadata, self->ring); }

#define KEY_TEST(fixture, id, ...) \
	static const struct test test_##id = { __VA_ARGS__ }; \
	TEST_F(fixture, id) \
	{ \
		run_test(_metadata, &test_##id, &self->ring); \
	}

KEY_TEST(parent, 0x01, "Reject a negative ASN.1 parent handle",
	 LORE "sashiko-outbox-267683@kernel.org/",
	 .op = DIRECT_REQUEST, .no_owner_required = true,
	 .payload = "load 3012" SEALED_DATA "02048100000104000400",
	 .expected_errno = EBADMSG)

KEY_TEST(parent, 0x02, "Reject a redundant leading zero in the parent handle",
	 LORE "sashiko-outbox-267683@kernel.org/",
	 .op = DIRECT_REQUEST, .no_owner_required = true,
	 .payload = "load 3010" SEALED_DATA "0202000104000400",
	 .expected_errno = EBADMSG)

KEY_TEST(parent, 0x03, "Require CAP_SYS_ADMIN for a hierarchy parent",
	 LORE "sashiko-outbox-267684@kernel.org/",
	 .op = DIRECT_REQUEST, .payload = OWNER,
	 .expected_errno = EPERM, .drop_caps = true)

KEY_TEST(parent, 0x04, "Reject nonzero keyauth for a hierarchy parent",
	 LORE "sashiko-outbox-267684@kernel.org/",
	 .op = DIRECT_REQUEST,
	 .payload = OWNER " keyauth=0100000000000000000000000000000000000000",
	 .expected_errno = EINVAL)

KEY_TEST(policy, 0x05, "Reject PolicyPassword in a TPMKey file",
	 LORE "77858cf00a24057d0162c69af4a79308fb739ea8.camel@HansenPartnership.com/",
	 .op = POLICY_RELOAD, .payload = AUTH_VALUE,
	 .policy = "a10e300c300aa0040202018ca1020400",
	 .options = " blobauth=test", .expected_errno = EOPNOTSUPP)

KEY_TEST(policy, 0x06, "Unseal with PolicyAuthValue and blobauth",
	 LORE "77858cf00a24057d0162c69af4a79308fb739ea8.camel@HansenPartnership.com/",
	 .op = POLICY_RELOAD, .payload = AUTH_VALUE,
	 .policy = "a10e300c300aa0040202016ba1020400",
	 .options = " blobauth=test")

KEY_TEST(policy, 0x07, "Unseal with a signed PolicyAuthorize branch",
	 LORE "f93c6958f38149d82a46a205e94842cd69209dac.camel@HansenPartnership.com/",
	 .op = POLICY_RELOAD, .payload = SIGNED_KEY, .policy = signed_policy)

KEY_TEST(dm_crypt, 0x08, "Unlock a dm-crypt volume with PCRs 7 and 11", COVER,
	 .op = CRYPT_ROUNDTRIP, .key_size = 64, .variant = PCR_DIRECT)

KEY_TEST(dm_crypt, 0x09, "Unlock a dm-crypt volume via SHA-384 PolicyOR recovery", COVER,
	 .op = CRYPT_ROUNDTRIP, .key_size = 64, .variant = PCR_OR)

KEY_TEST(evm, 0x0a, "Restore an encrypted EVM key under a trusted master", COVER,
	 .op = EVM_ROUNDTRIP, .key_size = 32, .variant = PCR_DIRECT)

KEY_TEST(policy, 0x0b, "Reject an authPolicy branch with the wrong PolicyOR digest", COVER,
	 .op = POLICY_RELOAD, .key_size = 64, .variant = PCR_OR_MISMATCH,
	 .expected_errno = EINVAL)

KEY_TEST(lifecycle, 0x0c, "Recover a sealed key after reloading trusted.ko",
	 .op = MODULE_RELOAD, .payload = OWNER)

KEY_TEST(lifecycle, 0x0d, "Recover a sealed key after rebinding the TPM driver",
	 .op = TPM_REBIND, .payload = OWNER)

KEY_TEST(policy, 0x0e, "Unseal with empty policy and authPolicy sequences",
	 LORE "sashiko-outbox-274039@kernel.org/",
	 .op = POLICY_RELOAD, .payload = OWNER, .policy = "a1023000a3023000")

KEY_TEST(policy, 0x0f, "Skip a signed Duplicate branch in a SHA-384 policy",
	 LORE "sashiko-outbox-274075@kernel.org/",
	 .op = POLICY_RELOAD, .payload = SIGNED_KEY_384,
	 .policy = signed_alternatives)

TEST_HARNESS_MAIN
