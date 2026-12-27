/* SPDX-License-Identifier: GPL-2.0 */
#ifndef XFS_DISCARD_H
#define XFS_DISCARD_H 1

struct fstrim_range;
struct xfs_mount;
struct xfs_busy_extents;
struct xfs_buftarg;

void xfs_discard_extents(struct xfs_mount *mp, struct xfs_busy_extents *busy);
int xfs_ioc_trim(struct xfs_mount *mp, struct fstrim_range __user *fstrim);
void xfs_growfs_discard_range(struct xfs_buftarg *btp, xfs_daddr_t start,
		uint64_t len);

#endif /* XFS_DISCARD_H */
