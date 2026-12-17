// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (C) 2026 Opinsys Oy */

#include <errno.h>
#include <linux/keyctl.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "keys.h"

int add_key(const char *type, const char *name, const char *payload)
{
	int id;

	id = syscall(SYS_add_key, type, name, payload, strlen(payload), KEY_SPEC_SESSION_KEYRING);
	return id < 0 ? -errno : id;
}

int unlink_key(int id)
{
	if (syscall(SYS_keyctl, KEYCTL_UNLINK, id, KEY_SPEC_SESSION_KEYRING))
		return -errno;
	return 0;
}

int read_key(int id, char *buf, size_t size)
{
	long n;

	if (!size)
		return -EOVERFLOW;
	n = syscall(SYS_keyctl, KEYCTL_READ, id, buf, size - 1);
	if (n < 0)
		return -errno;
	if (!n || (size_t)n >= size)
		return -EOVERFLOW;
	buf[n] = '\0';
	return 0;
}
