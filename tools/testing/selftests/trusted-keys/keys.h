/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (C) 2026 Opinsys Oy */

#ifndef TRUSTED_KEYS_KEYS_H
#define TRUSTED_KEYS_KEYS_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>

struct key_error {
	const char *operation;
	const char *cleanup;
	int cleanup_error;
	bool unavailable;
};

static inline int key_cleanup(struct key_error *error, int rc, const char *operation, int ret)
{
	if (!ret)
		return rc;
	if (!rc) {
		error->operation = operation;
		return ret;
	}
	if (!error->cleanup_error) {
		error->cleanup = operation;
		error->cleanup_error = ret;
	}
	return rc;
}

int add_key(const char *type, const char *name, const char *payload);
int unlink_key(int id);
int read_key(int id, char *buf, size_t size);

static inline int seal_key(const char *name, const char *payload, struct key_error *error)
{
	int id;

	error->operation = "seal trusted key";
	id = add_key("trusted", name, payload);
	error->unavailable = id == -ENODEV || id == -ENOKEY;
	return id;
}

#endif
