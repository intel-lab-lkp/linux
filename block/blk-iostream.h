/* SPDX-License-Identifier: GPL-2.0 */

#ifndef _BLK_IOSTREAM_H_
#define _BLK_IOSTREAM_H_

#include <linux/kconfig.h>

struct bio;

#ifdef CONFIG_BLK_CGROUP_IOSTREAM
void blkcg_set_iostream(struct bio *bio);
#else
static inline void blkcg_set_iostream(struct bio *bio)
{
}
#endif

#endif /* _BLK_IOSTREAM_H_ */
