// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (C) 2026 Opinsys Oy */

#include <errno.h>
#include <string.h>

#include "evm.h"

#define EVM_BLOB_SIZE 512

static int read_evm_key(const struct pcr_policy *policy, char *master_load,
			const char *load, char *blob, struct key_error *error)
{
	int master, evm, rc;

	if (policy) {
		master = seal_key("master", policy->seal, error);
	} else {
		error->operation = "reload trusted master";
		master = add_key("trusted", "master", master_load);
	}
	if (master < 0)
		return master;

	error->operation = policy ? "create EVM key" : "restore EVM key";
	evm = add_key("encrypted", "evm-key", policy ? "new trusted:master 32" : load);
	if (evm < 0) {
		error->unavailable = policy && evm == -ENODEV;
		rc = evm;
		goto unlink_master;
	}
	error->operation = policy ? "serialize EVM key" : "read restored EVM key";
	rc = read_key(evm, blob, EVM_BLOB_SIZE);
	rc = key_cleanup(error, rc, "unlink EVM key", unlink_key(evm));
	if (!rc && policy)
		rc = policy_payload(master, policy, NULL, NULL, master_load,
				    POLICY_LOAD_SIZE, error);
unlink_master:
	return key_cleanup(error, rc, "unlink trusted master", unlink_key(master));
}

int evm_roundtrip(const struct pcr_policy *policy, struct key_error *error)
{
	char load[sizeof("load ") - 1 + EVM_BLOB_SIZE] = "load ";
	char *blob = load + sizeof("load ") - 1;
	char master_load[POLICY_LOAD_SIZE];
	char restored[EVM_BLOB_SIZE];
	int rc;

	*error = (struct key_error){};
	rc = read_evm_key(policy, master_load, load, blob, error);
	if (rc)
		return rc;
	rc = read_evm_key(NULL, master_load, load, restored, error);
	if (rc)
		return rc;
	error->operation = "compare EVM key blobs";
	return strcmp(blob, restored) ? -EBADMSG : 0;
}
