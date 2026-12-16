// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (C) 2026 Opinsys Oy */

#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "../kselftest.h"
#include "lifecycle.h"
#include "policy.h"

#define TPM "/sys/class/tpm/tpm0"
#define TRUSTED "/sys/module/trusted"

struct module_list {
	char names[32][64];
	size_t count;
};

static int require_value(const char *path, const char *value, int mismatch)
{
	FILE *file = fopen(path, "r");
	char line[32];
	int rc;

	if (!file)
		return -errno;
	if (!fgets(line, sizeof(line), file))
		rc = ferror(file) ? -errno : -ENODATA;
	else
		rc = strcmp(line, value) ? mismatch : 0;
	fclose(file);
	return rc;
}

static int require_modular_tpm(void)
{
	bool module = false, tpm = false, unload = false;
	char line[128];
	FILE *config;
	int rc;

	config = popen("if test -r /proc/config.gz; then zcat /proc/config.gz; "
		       "else cat /boot/config-$(uname -r); fi", "r");
	if (!config)
		return -errno;
	while (fgets(line, sizeof(line), config)) {
		if (!strcmp(line, "CONFIG_TRUSTED_KEYS=m\n"))
			module = true;
		if (!strcmp(line, "CONFIG_TRUSTED_KEYS_TPM=y\n"))
			tpm = true;
		if (!strcmp(line, "CONFIG_MODULE_UNLOAD=y\n"))
			unload = true;
	}
	rc = ferror(config) ? -errno : 0;
	if (pclose(config) && !rc)
		rc = -EIO;
	if (rc)
		return rc;
	return module && tpm && unload ? 0 : -EOPNOTSUPP;
}

static int load_trusted(void)
{
	int status = system("modprobe --first-time trusted source=tpm");

	if (status < 0)
		return -errno;
	return status ? -EIO : 0;
}

static int unload_module(const char *name)
{
	return syscall(SYS_delete_module, name, O_NONBLOCK) ? -errno : 0;
}

static int pending_modules(struct module_list *list)
{
	FILE *plan = popen("modprobe -n -v --first-time trusted source=tpm", "r");
	char *line = NULL, *name, *p;
	size_t size = 0;
	int rc = 0;

	if (!plan)
		return -errno;
	while (getline(&line, &size, plan) >= 0) {
		if (strncmp(line, "insmod /", 8)) {
			rc = -EOPNOTSUPP;
			break;
		}
		name = line + strlen("insmod ");
		name[strcspn(name, " \t\n")] = '\0';
		name = basename(name);
		p = strstr(name, ".ko");
		if (!p || p == name) {
			rc = -EINVAL;
			break;
		}
		*p = '\0';
		for (p = name; *p; p++)
			if (*p == '-')
				*p = '_';
		if (list->count == ARRAY_SIZE(list->names) ||
		    strlen(name) >= sizeof(list->names[0])) {
			rc = -E2BIG;
			break;
		}
		strcpy(list->names[list->count++], name);
	}
	free(line);
	if (!rc && !feof(plan))
		rc = -EIO;
	if (pclose(plan) && !rc)
		rc = -ENOENT;
	return rc;
}

static int write_device(int fd, const char *name)
{
	size_t len = strlen(name);
	ssize_t n = write(fd, name, len);

	if (n < 0)
		return -errno;
	return (size_t)n == len ? 0 : -EIO;
}

static int rebind_tpm(struct key_error *error)
{
	char path[PATH_MAX];
	int bind, unbind, rc;
	const char *name;

	error->operation = "resolve TPM device";
	if (!realpath(TPM "/device", path))
		return -errno;
	name = basename(path);
	error->operation = "open TPM driver controls";
	bind = open(TPM "/device/driver/bind", O_WRONLY | O_CLOEXEC);
	if (bind < 0)
		return -errno;
	unbind = open(TPM "/device/driver/unbind", O_WRONLY | O_CLOEXEC);
	if (unbind < 0) {
		rc = -errno;
		goto out;
	}
	error->operation = "unbind TPM driver";
	rc = write_device(unbind, name);
	close(unbind);
	if (rc)
		goto out;
	if (!access(TPM, F_OK))
		rc = -EBUSY;
	else if (errno != ENOENT)
		rc = -errno;
	rc = key_cleanup(error, rc, "bind TPM driver", write_device(bind, name));
	if (!rc && access(TPM "/device/driver", F_OK)) {
		error->operation = "find rebound TPM";
		rc = -errno;
	}
out:
	close(bind);
	return rc;
}

static int recover_key(const char *payload, bool rebind, struct key_error *error)
{
	char load[POLICY_LOAD_SIZE] = "load ";
	const size_t prefix = sizeof("load ") - 1;
	int id, rc;

	error->operation = "seal trusted key";
	id = add_key("trusted", "sealed", payload);
	if (id < 0)
		return id;
	error->operation = "read sealed key";
	rc = read_key(id, load + prefix, sizeof(load) - prefix);
	rc = key_cleanup(error, rc, "unlink sealed key", unlink_key(id));
	if (rc)
		return rc;

	error->operation = "unload trusted module";
	rc = unload_module("trusted");
	if (rc)
		return rc;
	if (rebind) {
		rc = rebind_tpm(error);
		if (rc)
			return rc;
	}
	error->operation = "reload trusted module";
	rc = load_trusted();
	if (rc)
		return rc;

	error->operation = "recover sealed key";
	id = add_key("trusted", "recovered", load);
	if (id < 0)
		return id;
	error->operation = "unlink recovered key";
	return unlink_key(id);
}

int lifecycle_roundtrip(const char *payload, bool rebind, struct key_error *error)
{
	struct module_list pending = {};
	bool was_loaded;
	int rc, ret;

	error->unavailable = true;
	error->operation = "check for unloadable TPM trusted keys";
	rc = require_modular_tpm();
	if (rc)
		return rc;
	if (rebind) {
		error->operation = "QEMU guest required for TPM rebind";
		rc = require_value("/sys/class/dmi/id/sys_vendor", "QEMU\n", -EOPNOTSUPP);
		if (rc)
			return rc;
	}
	error->operation = "check module loading";
	rc = require_value("/proc/sys/kernel/modules_disabled", "0\n", -EPERM);
	if (rc)
		return rc;
	error->operation = "check trusted module state";
	was_loaded = !access(TRUSTED, F_OK);
	if (!was_loaded && errno != ENOENT)
		return -errno;
	if (was_loaded) {
		error->operation = "check trusted module reference count";
		rc = require_value(TRUSTED "/refcnt", "0\n", -EBUSY);
		if (rc)
			return rc;
		error->operation = "trusted module required";
		if (system("modprobe --show-depends trusted >/dev/null"))
			return -ENOENT;
	} else {
		error->operation = "resolve trusted module dependencies";
		rc = pending_modules(&pending);
		if (rc || !pending.count)
			return rc ?: -ENOENT;
	}

	error->unavailable = false;
	if (!was_loaded) {
		error->operation = "load trusted module";
		rc = load_trusted();
		if (rc)
			goto out;
	}
	rc = recover_key(payload, rebind, error);
out:
	if (was_loaded && access(TRUSTED, F_OK))
		return key_cleanup(error, rc, "restore trusted module", load_trusted());
	while (pending.count) {
		ret = unload_module(pending.names[--pending.count]);
		if (ret != -ENOENT)
			rc = key_cleanup(error, rc, "unload test module", ret);
	}
	return rc;
}
