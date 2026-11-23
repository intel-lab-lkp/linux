// SPDX-License-Identifier: GPL-2.0
/*
 * Block cgroup policy that assigns a per-device write stream tag.
 *
 * The user writes "MAJ:MIN <stream>" into io.stream of a cgroup. Write
 * I/O attributed to that cgroup then carries the tag via
 * bio->bi_write_stream. This covers direct writes issued by tasks in
 * the cgroup and buffered writeback owned by the cgroup (wbc_init_bio()
 * re-associates writeback bios with the writeback owner's blkcg_css).
 * Devices that support write streams (e.g. NVMe FDP) translate the tag
 * into a placement identifier so similarly-aged data ends up in the
 * same reclaim unit.
 *
 * Per-device entries are upserted, not appended: writing the same
 * MAJ:MIN twice replaces the previous value. The default state of a
 * cgroup is inherit, which adopts the parent's effective stream for
 * that device. An explicit stream of 0 is a distinct configuration
 * that pins the cgroup to the device default stream and blocks
 * inheritance. Writing "MAJ:MIN inherit" restores the default
 * inherit state.
 */

#include <linux/bio.h>
#include <linux/blk-mq.h>
#include <linux/blk_types.h>
#include <linux/blkdev.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/rcupdate.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "blk-cgroup.h"
#include "blk-iostream.h"

static struct blkcg_policy blkcg_policy_iostream;

/*
 * Per-(cgroup, device) data. The first member must embed
 * struct blkg_policy_data so the blkcg core can hand us a pd pointer
 * that round-trips through container_of().
 *
 * @stream is the whole policy state in a single word:
 *
 *	IOSTREAM_INHERIT (-1): the default state; adopt the parent's
 *			      effective stream for this device.
 *	0:		      explicit device-default placement; a real
 *			      entry that stops the inheritance walk.
 *	1..max_write_streams:  explicit stream identifier.
 *
 * Writers are serialized by the queue lock, which blkg_conf_prep()
 * holds until blkg_conf_unprep() (see iostream_write()). A lockless
 * READ_ONCE() of the single word therefore yields either the previous
 * or the new complete configuration, never a mix of both.
 */
#define IOSTREAM_INHERIT	(-1)

struct iostream_grp {
	struct blkg_policy_data	pd;
	int			stream;
	struct rcu_head		rcu;
};

static struct iostream_grp *pd_to_isg(struct blkg_policy_data *pd)
{
	return pd ? container_of(pd, struct iostream_grp, pd) : NULL;
}

static struct iostream_grp *blkg_to_isg(struct blkcg_gq *blkg)
{
	return pd_to_isg(blkg_to_pd(blkg, &blkcg_policy_iostream));
}

static struct blkg_policy_data *iostream_pd_alloc(struct gendisk *disk,
						  struct blkcg *blkcg,
						  gfp_t gfp)
{
	struct iostream_grp *isg;

	isg = kzalloc_node(sizeof(*isg), gfp, disk->node_id);
	if (!isg)
		return NULL;

	return &isg->pd;
}

static void iostream_pd_init(struct blkg_policy_data *pd)
{
	struct iostream_grp *isg = pd_to_isg(pd);

	isg->stream = IOSTREAM_INHERIT;
}

static void iostream_pd_free(struct blkg_policy_data *pd)
{
	/*
	 * blkcg_set_iostream() dereferences the pd from the bio submission
	 * path under rcu_read_lock() without holding the queue or blkcg
	 * lock, so the memory must survive an RCU grace period after it is
	 * detached from blkg->pd[]. This covers both free paths:
	 * blkcg_deactivate_policy(), which frees the pd immediately while
	 * bios may still be in flight, and blkg_free_workfn(), which only
	 * runs once the last blkg reference (including the one held by any
	 * in-flight bio) is dropped.
	 */
	kfree_rcu(pd_to_isg(pd), rcu);
}

static u64 iostream_prfill(struct seq_file *sf, struct blkg_policy_data *pd,
			   int off)
{
	struct iostream_grp *isg = pd_to_isg(pd);
	const char *dname = blkg_dev_name(pd->blkg);
	int stream;

	/*
	 * Called under rcu_read_lock() from blkcg_print_blkgs(), so the
	 * pd dereference is safe against iostream_pd_free(). Report every
	 * explicit configuration, including an explicit stream 0, so the
	 * readback reflects what was written.
	 */
	if (!dname)
		return 0;

	stream = READ_ONCE(isg->stream);
	if (stream == IOSTREAM_INHERIT)
		return 0;

	seq_printf(sf, "%s %u\n", dname, stream);
	return 0;
}

static int iostream_show(struct seq_file *sf, void *v)
{
	blkcg_print_blkgs(sf, css_to_blkcg(seq_css(sf)), iostream_prfill,
			  &blkcg_policy_iostream, 0, false);
	return 0;
}

static ssize_t iostream_write(struct kernfs_open_file *of, char *buf,
			      size_t nbytes, loff_t off)
{
	struct blkcg *blkcg = css_to_blkcg(of_css(of));
	struct blkg_conf_ctx ctx;
	struct iostream_grp *isg;
	char *body;
	unsigned int v;
	char dummy;
	int ret;

	blkg_conf_init(&ctx, buf);

	ret = blkg_conf_open_bdev(&ctx);
	if (ret)
		goto out_finish;

	/*
	 * The policy is activated lazily on first use of io.stream for a
	 * given disk, mirroring blk-throttle's blk_throtl_init() pattern.
	 * Devices that do not support write streams are rejected up front.
	 */
	if (!bdev_max_write_streams(ctx.bdev)) {
		ret = -EOPNOTSUPP;
		goto close_bdev;
	}

	if (!blkcg_policy_enabled(ctx.bdev->bd_queue, &blkcg_policy_iostream)) {
		ret = blkcg_activate_policy(ctx.bdev->bd_disk,
					    &blkcg_policy_iostream);
		if (ret)
			goto close_bdev;
	}

	ret = blkg_conf_prep(blkcg, &blkcg_policy_iostream, &ctx);
	if (ret)
		goto close_bdev;

	isg = blkg_to_isg(ctx.blkg);
	body = strim(ctx.body);
	ret = -EINVAL;

	if (body[0] && !strncasecmp(body, "inherit", 7) && body[7] == '\0') {
		/* restore the default inherit state */
		WRITE_ONCE(isg->stream, IOSTREAM_INHERIT);
		ret = 0;
	} else if (sscanf(body, "%u %c", &v, &dummy) == 1 &&
		   v <= bdev_max_write_streams(ctx.bdev) &&
		   v <= U8_MAX && v != WRITE_STREAM_NONE) {
		/*
		 * bi_write_stream is a u8 that reserves 255
		 * (WRITE_STREAM_NONE) as the "unset" sentinel, hence the
		 * U8_MAX bound and the WRITE_STREAM_NONE exclusion: a
		 * device advertising more than 254 streams cannot have
		 * its stream 255 selected through this interface. The
		 * single-word @stream state and its locking are
		 * described at struct iostream_grp.
		 */
		WRITE_ONCE(isg->stream, (int)v);
		ret = 0;
	}

	blkg_conf_unprep(&ctx);

close_bdev:
	blkg_conf_close_bdev(&ctx);
out_finish:
	return ret ?: nbytes;
}

/**
 * blkcg_set_iostream - apply the cgroup's per-device write stream to a bio
 * @bio: the bio about to be submitted
 *
 * Called from bio_set_ioprio() in the submit_bio() path with
 * bio->bi_blkg already attached (see bio_associate_blkg() in
 * bio_init/bio_reset). All write bios funnel through this hook: direct
 * I/O issued by tasks in the cgroup and buffered writeback owned by
 * the cgroup (wbc_init_bio() associates writeback bios with the
 * writeback owner's blkcg_css, which requires CONFIG_CGROUP_WRITEBACK).
 * Reads are naturally skipped by the op_is_write() filter. Devices
 * that do not advertise write streams are skipped.
 *
 * Inheritance: the walk visits the bio's blkg and its ancestors and
 * stops at the first one with an explicit entry for this device. A
 * cgroup in the default inherit state (no entry) adopts the parent's
 * effective stream; an explicit 0 is a real entry that stops the walk
 * and pins the bio to the device default stream.
 *
 * Precedence: if the bio already carries a concrete bi_write_stream
 * (i.e. anything other than WRITE_STREAM_NONE, e.g. set by an io_uring
 * per-I/O write attribute), leave it alone — the more specific source
 * wins. The cgroup value only fills in a bio that expressed no stream.
 * A residual WRITE_STREAM_NONE (no issuer stream and no cgroup stream)
 * is resolved to the device-default 0 later in the submit path
 * (submit_bio_noacct_nocheck()), so the driver never sees the sentinel.
 *
 * Locking: the blkg and its ->parent chain are stable for the lifetime
 * of the bio's blkg reference (blkg_tryget_closest(), blkg_get(parent)
 * at creation), but the per-device policy data is not: it can be freed
 * by blkcg_deactivate_policy() while a bio is still in flight. The pd
 * is therefore only dereferenced inside an RCU read-side critical
 * section, pairing with the kfree_rcu() in iostream_pd_free(). The
 * enabled check is repeated inside the RCU section so the walk cannot
 * race past policy deactivation. See struct iostream_grp for the
 * locking of the single-word policy state.
 */
void blkcg_set_iostream(struct bio *bio)
{
	struct blkcg_gq *blkg = bio->bi_blkg;
	int stream = IOSTREAM_INHERIT;

	if (!op_is_write(bio->bi_opf))
		return;
	if (bio->bi_write_stream != WRITE_STREAM_NONE)
		return;
	if (!bdev_max_write_streams(bio->bi_bdev))
		return;

	rcu_read_lock();
	if (blkcg_policy_enabled(blkg->q, &blkcg_policy_iostream)) {
		/*
		 * Walk up to find the first ancestor with an explicit
		 * entry for this device, including an explicit 0.
		 */
		while (blkg) {
			struct iostream_grp *isg = blkg_to_isg(blkg);
			int s;

			if (!isg)
				break;
			s = READ_ONCE(isg->stream);
			if (s != IOSTREAM_INHERIT) {
				stream = s;
				break;
			}
			blkg = blkg->parent;
		}
	}
	rcu_read_unlock();

	if (stream != IOSTREAM_INHERIT)
		bio->bi_write_stream = stream;
}

static struct cftype iostream_files[] = {
	{
		.name		= "stream",
		.flags		= CFTYPE_NOT_ON_ROOT,
		.seq_show	= iostream_show,
		.write		= iostream_write,
	},
	{ } /* sentinel */
};

static struct blkcg_policy blkcg_policy_iostream = {
	.dfl_cftypes	= iostream_files,

	.pd_alloc_fn	= iostream_pd_alloc,
	.pd_init_fn	= iostream_pd_init,
	.pd_free_fn	= iostream_pd_free,
};

static int __init iostream_init(void)
{
	return blkcg_policy_register(&blkcg_policy_iostream);
}

static void __exit iostream_exit(void)
{
	blkcg_policy_unregister(&blkcg_policy_iostream);
}

module_init(iostream_init);
module_exit(iostream_exit);
