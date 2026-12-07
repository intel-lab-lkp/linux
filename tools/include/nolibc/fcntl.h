/* SPDX-License-Identifier: LGPL-2.1 OR MIT */
/*
 * fcntl definition for NOLIBC
 * Copyright (C) 2017-2021 Willy Tarreau <w@1wt.eu>
 */

/* make sure to include all global symbols */
#include "nolibc.h"

#ifndef _NOLIBC_FCNTL_H
#define _NOLIBC_FCNTL_H

#include "arch.h"
#include "types.h"
#include "sys.h"

#define __nolibc_open_flags(_flags) ((_flags) | O_LARGEFILE)

#define __nolibc_open_mode(_flags)							\
({											\
	mode_t _mode;									\
	va_list args;									\
											\
	va_start(args, (_flags));							\
	_mode = va_arg(args, mode_t);							\
	va_end(args);									\
											\
	_mode;										\
})

/*
 * int openat(int dirfd, const char *path, int flags[, mode_t mode]);
 */

static __attribute__((unused))
int _sys_openat(int dirfd, const char *path, int flags, mode_t mode)
{
	return __nolibc_syscall4(__NR_openat, dirfd, path, flags, mode);
}

static __attribute__((unused))
int openat(int dirfd, const char *path, int flags, ...)
{
	return __sysret(_sys_openat(dirfd, path, __nolibc_open_flags(flags),
						 __nolibc_open_mode(flags)));
}

/*
 * int open(const char *path, int flags[, mode_t mode]);
 */

static __attribute__((unused))
int _sys_open(const char *path, int flags, mode_t mode)
{
	return __nolibc_syscall4(__NR_openat, AT_FDCWD, path, flags, mode);
}

static __attribute__((unused))
int open(const char *path, int flags, ...)
{
	return __sysret(_sys_open(path, __nolibc_open_flags(flags), __nolibc_open_mode(flags)));
}

/*
 * int creat(const char *path, mode_t mode);
 */

static __attribute__((unused))
int creat(const char *path, mode_t mode)
{
	return open(path, O_CREAT | O_WRONLY | O_TRUNC, mode);
}

/*
 * int fcntl(int fd, int cmd, ...);
 */

static __attribute__((unused))
int _sys_fcntl(int fd, int cmd, unsigned long arg)
{
#if defined(__NR_fcntl64) && __BITS_PER_LONG != 64
	switch (cmd) {
	case F_GETLK:
		cmd = F_GETLK64;
		break;
	case F_SETLK:
		cmd = F_SETLK64;
		break;
	case F_SETLKW:
		cmd = F_SETLKW64;
		break;
	}

	return __nolibc_syscall3(__NR_fcntl64, fd, cmd, arg);

#else
	__nolibc_static_assert(sizeof(struct flock) == sizeof(struct __nolibc_kernel_flock));
	__nolibc_static_assert(offsetof(struct flock, l_start) ==
			       offsetof(struct __nolibc_kernel_flock, l_start));
	__nolibc_static_assert(offsetof(struct flock, l_len) ==
			       offsetof(struct __nolibc_kernel_flock, l_len));
	__nolibc_static_assert(offsetof(struct flock, l_pid) ==
			       offsetof(struct __nolibc_kernel_flock, l_pid));

	return __nolibc_syscall3(__NR_fcntl, fd, cmd, arg);
#endif
}

static __attribute__((unused))
int fcntl(int fd, int cmd, ...)
{
	unsigned long arg;
	va_list args;

	va_start(args, cmd);
	arg = va_arg(args, unsigned long);
	va_end(args);

	return __sysret(_sys_fcntl(fd, cmd, arg));
}

#endif /* _NOLIBC_FCNTL_H */
