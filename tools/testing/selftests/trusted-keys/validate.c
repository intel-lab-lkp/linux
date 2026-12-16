// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (C) 2026 Opinsys Oy */

#define _GNU_SOURCE
#include <errno.h>
#include <linux/capability.h>
#include <linux/keyctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "../kselftest.h"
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
	"a6924e1911f960f4ab726a68057e90082dd27ca658ec9d5dea24ccc2529b1b86" \
	"002052d4d2a599713f5186592e0626546505eebfd255d52a35ab720ad72c2bff0c12" \
	"0000"

#define SIGNED_KEY OWNER " policydigest=" \
	"d23cc76b10c5d8f11df450defbb4a37fa66c18c19bb0e0508c34ea55a0737563"

/* TPMT_SIGNATURE: ECDSA, SHA-256, r and s. */
#define SIGNATURE "0018000b" \
	"0020dafa1e3fc47de7f3fd18a512d9cc6d251d8c01d6f401de11dfaa42040d284cd2" \
	"00206067e5b6b78490aa52a0e9cdc7452f1202745015356697431a7fb5beff38427a"

static const char signed_policy[] =
	/* policy: PolicyAuthorize with a null signature. */
	"a16a30683066a0040202016aa15e045c" SIGNER "0010"
	/* authPolicy[0]: PolicyCommandCode(TPM2_CC_Unseal) */
	"a381cd3081ca3081c7a181c43081c1300ea0040202016ca10604040000015e"
	/* followed by the signed PolicyAuthorize. */
	"3081aea0040202016aa181a50481a2" SIGNER SIGNATURE;

enum category {
	PARENT,
	POLICY,
	LIFECYCLE,
	DM_CRYPT,
	EVM,
};

enum test_op {
	DIRECT_REQUEST,
	POLICY_RELOAD,
	CRYPT_ROUNDTRIP,
	EVM_ROUNDTRIP,
	MODULE_RELOAD,
	TPM_REBIND,
};

struct test {
	enum category category;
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

static const struct test tests[] = {
	[0x01] = {
		PARENT, "Reject a negative ASN.1 parent handle",
		LORE "sashiko-outbox-267683@kernel.org/",
		.op = DIRECT_REQUEST, .no_owner_required = true,
		.payload = "load 3012" SEALED_DATA "02048100000104000400",
		.expected_errno = EBADMSG,
	},
	[0x02] = {
		PARENT, "Reject a redundant leading zero in the parent handle",
		LORE "sashiko-outbox-267683@kernel.org/",
		.op = DIRECT_REQUEST, .no_owner_required = true,
		.payload = "load 3010" SEALED_DATA "0202000104000400",
		.expected_errno = EBADMSG,
	},
	[0x03] = {
		PARENT, "Require CAP_SYS_ADMIN for a hierarchy parent",
		LORE "sashiko-outbox-267684@kernel.org/",
		.op = DIRECT_REQUEST,
		.payload = OWNER, .expected_errno = EPERM, .drop_caps = true,
	},
	[0x04] = {
		PARENT, "Reject nonzero keyauth for a hierarchy parent",
		LORE "sashiko-outbox-267684@kernel.org/",
		.op = DIRECT_REQUEST,
		.payload = OWNER " keyauth=0100000000000000000000000000000000000000",
		.expected_errno = EINVAL,
	},
	[0x05] = {
		POLICY, "Reject PolicyPassword in a TPMKey file",
		LORE "77858cf00a24057d0162c69af4a79308fb739ea8.camel@HansenPartnership.com/",
		.op = POLICY_RELOAD,
		.payload = AUTH_VALUE,
		.policy = "a10e300c300aa0040202018ca1020400",
		.options = " blobauth=test",
		.expected_errno = EOPNOTSUPP,
	},
	[0x06] = {
		POLICY, "Unseal with PolicyAuthValue and blobauth",
		LORE "77858cf00a24057d0162c69af4a79308fb739ea8.camel@HansenPartnership.com/",
		.op = POLICY_RELOAD,
		.payload = AUTH_VALUE,
		.policy = "a10e300c300aa0040202016ba1020400",
		.options = " blobauth=test",
	},
	[0x07] = {
		POLICY, "Unseal with a signed PolicyAuthorize branch",
		LORE "f93c6958f38149d82a46a205e94842cd69209dac.camel@HansenPartnership.com/",
		.op = POLICY_RELOAD,
		.payload = SIGNED_KEY,
		.policy = signed_policy,
	},
	[0x08] = {
		DM_CRYPT, "Unlock a dm-crypt volume with PCRs 7 and 11", COVER,
		.op = CRYPT_ROUNDTRIP,
		.key_size = 64, .variant = PCR_DIRECT,
	},
	[0x09] = {
		DM_CRYPT, "Unlock a dm-crypt volume via SHA-384 PolicyOR recovery", COVER,
		.op = CRYPT_ROUNDTRIP,
		.key_size = 64, .variant = PCR_OR,
	},
	[0x0a] = {
		EVM, "Restore an encrypted EVM key under a trusted master", COVER,
		.op = EVM_ROUNDTRIP,
		.key_size = 32, .variant = PCR_DIRECT,
	},
	[0x0b] = {
		POLICY, "Reject an authPolicy branch with the wrong PolicyOR digest", COVER,
		.op = POLICY_RELOAD,
		.key_size = 64, .variant = PCR_OR_MISMATCH, .expected_errno = EINVAL,
	},
	[0x0c] = {
		LIFECYCLE, "Recover a sealed key after reloading trusted.ko",
		.op = MODULE_RELOAD, .payload = OWNER,
	},
	[0x0d] = {
		LIFECYCLE, "Recover a sealed key after rebinding the TPM driver",
		.op = TPM_REBIND, .payload = OWNER,
	},
};

static const char *result_name(const char *name, int code)
{
	const char *id = strrchr(name, '.');
	static char label[256];
	unsigned long index;
	int len;

	id = id ? id + 1 : name;
	index = strtoul(id, NULL, 16);
	if (!index || index >= ARRAY_SIZE(tests))
		ksft_exit_fail_msg("Unknown test %s\n", name);
	len = snprintf(label, sizeof(label), "%s %s", id, tests[index].title);
	if (len < 0 || (size_t)len >= sizeof(label))
		ksft_exit_fail_msg("Invalid title for %s\n", name);
	if (code == KSFT_FAIL && tests[index].url)
		ksft_print_msg("%s: %s\n", id, tests[index].url);
	return label;
}

/* Decorate the final KTAP result, including setup failures and timeouts. */
#define ksft_test_result_code(code, name, ...) \
	do { \
		int status = (code); \
		ksft_test_result_code(status, result_name(name, status), __VA_ARGS__); \
	} while (0)
#include "../kselftest_harness.h"
#undef ksft_test_result_code

static struct __test_metadata metadata[ARRAY_SIZE(tests)];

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
	if (n < 0) {
		TH_LOG("read session keyring: %m");
		_metadata->exit_code = KSFT_FAIL;
		return;
	}

	if (!key) {
		EXPECT_EQ(0, n);
		return;
	}

	EXPECT_EQ((long)sizeof(id), n);
	if (n != sizeof(id))
		return;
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
		check_keyring(_metadata, ring, result);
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
	TH_LOG("%s: %s", error.operation, strerror(-rc));
	if (error.cleanup_error)
		TH_LOG("%s: %s", error.cleanup, strerror(-error.cleanup_error));
	_metadata->exit_code = KSFT_FAIL;
}

static void run_test(struct __test_metadata *_metadata, struct __fixture_variant_metadata *variant)
{
	struct __user_cap_data_struct caps[_LINUX_CAPABILITY_U32S_3] = {};
	const struct test *test = &tests[_metadata - metadata];
	const char *owner = getenv("TRUSTED_KEYS_EMPTY_OWNER");
	const char *vm = getenv("TRUSTED_KEYS_TEST_VM");
	struct __user_cap_header_struct hdr = {
		.version = _LINUX_CAPABILITY_VERSION_3,
	};
	int rc;

	(void)variant;
	if (access("/dev/tpmrm0", F_OK))
		SKIP(return, "TPM 2.0 required");
	if (!test->no_owner_required && (!owner || strcmp(owner, "1")))
		SKIP(return, "set TRUSTED_KEYS_EMPTY_OWNER=1 for an empty owner auth");
	if ((test->op == MODULE_RELOAD || test->op == TPM_REBIND) &&
	    (!vm || strcmp(vm, "1")))
		SKIP(return, "set TRUSTED_KEYS_TEST_VM=1 only in a disposable VM with a vTPM");
	if (test->drop_caps && syscall(SYS_capset, &hdr, caps)) {
		TH_LOG("capset: %m");
		_metadata->exit_code = KSFT_FAIL;
		return;
	}
	rc = syscall(SYS_keyctl, KEYCTL_JOIN_SESSION_KEYRING, NULL);
	if (rc < 0 && errno == ENOSYS)
		SKIP(return, "CONFIG_KEYS required");
	if (rc < 0) {
		TH_LOG("join session keyring: %m");
		_metadata->exit_code = KSFT_FAIL;
		return;
	}
	check_key(_metadata, test, rc);
	if (syscall(SYS_keyctl, KEYCTL_CLEAR, rc)) {
		TH_LOG("clear session keyring: %m");
		_metadata->exit_code = KSFT_FAIL;
	}
}

int main(int argc, char **argv)
{
	static struct __fixture_metadata fixtures[] = {
		[PARENT] = { .name = "parent" },
		[POLICY] = { .name = "policy" },
		[LIFECYCLE] = { .name = "lifecycle" },
		[DM_CRYPT] = { .name = "dm-crypt" },
		[EVM] = { .name = "evm" },
	};
	static char ids[ARRAY_SIZE(tests)][sizeof("0x00")];
	bool list = argc == 2 && !strcmp(argv[1], "-l");
	unsigned int i;
	int arg;

	for (arg = 1; arg < argc; arg++) {
		if (!strcmp(argv[arg], "-c"))
			argv[arg] = "-f";
		else if (!strcmp(argv[arg], "-h"))
			fprintf(stderr, "\t-c keyword  run category (see -l)\n");
	}
	if (list)
		printf("ID     CATEGORY   TITLE\n");

	for (i = 0; i < ARRAY_SIZE(fixtures); i++)
		__register_fixture(&fixtures[i]);
	for (i = 1; i < ARRAY_SIZE(tests); i++) {
		const struct test *test = &tests[i];
		struct __fixture_metadata *fixture = &fixtures[test->category];
		struct __test_metadata *t = &metadata[i];

		snprintf(ids[i], sizeof(ids[i]), "0x%02x", i);
		if (list) {
			printf("%-4s   %-8s   %s\n", ids[i], fixture->name, test->title);
			continue;
		}
		t->fixture = fixture;
		t->name = ids[i];
		t->fn = run_test;
		t->termsig = -1;
		t->timeout = TEST_TIMEOUT_DEFAULT;
		__register_test(t);
	}
	return list ? KSFT_PASS : test_harness_run(argc, argv);
}
