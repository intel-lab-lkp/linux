/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ROOT_DEV_H_
#define _ROOT_DEV_H_

#include <linux/major.h>
#include <linux/types.h>
#include <linux/kdev_t.h>

enum {
	Root_NFS = MKDEV(UNNAMED_MAJOR, 255),
	Root_CIFS = MKDEV(UNNAMED_MAJOR, 254),
	Root_Generic = MKDEV(UNNAMED_MAJOR, 253),
	Root_RAM0 = MKDEV(RAMDISK_MAJOR, 0),
};

extern dev_t ROOT_DEV;

/*
 * Milliseconds to wait for the root device, from the rootwait= parameter.
 * Negative means wait indefinitely, zero means do not wait.
 */
extern int root_wait;

/*
 * True if @dev is the device the root filesystem is being mounted from, or
 * was mounted from.  The root mount names the device /dev/root, which is
 * created for it alone, so a filesystem can tell the root mount from any
 * other it is asked to do.
 */
bool is_root_dev(dev_t dev);

#endif
