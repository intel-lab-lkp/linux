/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_OFD_SEALS_H
#define _UAPI_LINUX_OFD_SEALS_H

/*
 * Seals on an open file description, see
 * Documentation/userspace-api/ofd-seals.rst.
 *
 * fcntl(fd, F_ADD_SEALS, F_SEAL_OFD | seals) adds F_OFD_SEAL_* seals to the
 * open file and returns all of its seals.  With no seals it only reads them.
 *
 * Without F_SEAL_OFD, F_ADD_SEALS adds F_SEAL_* seals to the inode of a memfd,
 * which have nothing to do with these.
 */
#define F_SEAL_OFD		0x80000000U

/* every seal that the running kernel has for this kind of file */
#define F_OFD_SEAL_ALL		0x0001
/* the file cannot be opened again through /proc/pid/fd or an empty path */
#define F_OFD_SEAL_REOPEN	0x0002
/* the file status flags except for O_NONBLOCK, the owner and the signal stay */
#define F_OFD_SEAL_FLAGS	0x0004
/* no ioctl() except for a few harmless ones */
#define F_OFD_SEAL_IOCTL	0x0008
/* a socket cannot be bound, connected or made to listen */
#define F_OFD_SEAL_ADDR		0x0010
/* the options of a socket cannot be changed */
#define F_OFD_SEAL_SOCKOPT	0x0020
/* no fchmod(), fchown(), fsetxattr() and the like */
#define F_OFD_SEAL_META		0x0040
/* no more seals can be added */
#define F_OFD_SEAL_SEAL		0x0080
/* a lookup that starts at this directory stays beneath it */
#define F_OFD_SEAL_BENEATH	0x0100

#endif /* _UAPI_LINUX_OFD_SEALS_H */
