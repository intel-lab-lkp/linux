// SPDX-License-Identifier: GPL-2.0
/*
 * LIO backstore that hands block commands to a userspace server through
 * io_uring commands.
 *
 * Each device has a character device and a set of queues. A queue holds
 * queue_depth tags; the server owns a tag from the moment the kernel
 * completes its fetch command until it commits the result.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/idr.h>
#include <linux/io_uring/cmd.h>
#include <linux/mm.h>
#include <linux/parser.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/uio.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <scsi/scsi_proto.h>
#include <target/target_core_base.h>
#include <target/target_core_backend.h>
#include <uapi/linux/target_core_uring.h>

#define TCMUR_VERSION		"1.0"
#define TCMUR_MINORS		(1U << MINORBITS)
#define TCMUR_MAX_IO_SIZE	(4U << 20)
/* Limit one WRITE SAME to this many blocks */
#define TCMUR_MAX_WRITE_SAME_LEN	0x10000
#define TCMUR_DEF_QUEUE_DEPTH	128
#define TCMUR_DEF_BLOCK_SIZE	512
#define TCMUR_DEF_CMD_TIMEOUT	30

/* Set while the file is open, to allow one server at a time */
#define TCMUR_DEV_OPEN		0

struct tcmur_dev;

/**
 * struct tcmur_cmd - One command for the server
 * @node:	Entry in tcmur_queue.pending or in a local list
 * @se_cmd:	Target command this belongs to
 * @sgl:	Data pages of the command
 * @sgl_nents:	Number of entries in @sgl
 * @desc:	What the server is asked to do
 * @ref:	Held by the tag or the pending list, by data copies in
 *		progress and by registered buffers
 * @deadline:	When to give up waiting for the server
 * @done:	Complete this instead of @se_cmd when the last reference goes
 * @status:	SAM status to complete @se_cmd with
 */
struct tcmur_cmd {
	struct list_head	node;
	struct se_cmd		*se_cmd;
	struct scatterlist	*sgl;
	u32			sgl_nents;
	struct tcmur_io_desc	desc;
	refcount_t		ref;
	unsigned long		deadline;
	struct completion	*done;
	u8			status;
};

/**
 * struct tcmur_io - State of one tag
 * @node:	Entry in tcmur_queue.idle while @ucmd waits for a command
 * @ucmd:	Fetch command of the server
 * @cmd:	Command the server is working on
 * @owned:	The server owns the tag and has to commit it
 */
struct tcmur_io {
	struct list_head	node;
	struct io_uring_cmd	*ucmd;
	struct tcmur_cmd	*cmd;
	bool			owned;
};

/**
 * struct tcmur_queue - One command queue
 * @lock:	Protect the lists and the tags
 * @idle:	Tags with a fetch command waiting for a command
 * @pending:	Commands waiting for a tag
 * @ios:	Tags of the queue
 * @descs:	Command descriptors, indexed by tag and mapped by the server
 * @udev:	Device the queue belongs to
 */
struct tcmur_queue {
	spinlock_t		lock;
	struct list_head	idle;
	struct list_head	pending;
	struct tcmur_io		*ios;
	struct tcmur_io_desc	*descs;
	struct tcmur_dev	*udev;
} ____cacheline_aligned_in_smp;

struct tcmur_dev {
	struct se_device	se_dev;
	struct device		cdev_dev;
	struct cdev		cdev;
	int			dev_id;
	unsigned long		flags;
	bool			dead;

	u64			dev_size;
	u32			block_size;
	u16			nr_queues;
	u16			queue_depth;
	unsigned int		cmd_timeout;

	struct tcmur_queue	*queues;
	struct delayed_work	timeout_work;
};

/**
 * struct tcmur_uring_pdu - State of a parked fetch command
 * @q:		Queue of the tag
 * @io:		Tag the command fetches for
 * @res:	Result to complete the command with
 */
struct tcmur_uring_pdu {
	struct tcmur_queue	*q;
	struct tcmur_io		*io;
	int			res;
};

static struct kmem_cache *tcmur_cmd_cache;
static DEFINE_IDA(tcmur_ida);
static dev_t tcmur_devt;

static const struct class tcmur_class = {
	.name = "tcm-uring",
};

static struct tcmur_dev *TCMUR_DEV(struct se_device *dev)
{
	return container_of(dev, struct tcmur_dev, se_dev);
}

static struct tcmur_queue *tcmur_cmd_queue(struct tcmur_dev *udev,
					   struct se_cmd *se_cmd)
{
	return &udev->queues[(unsigned int)se_cmd->cpuid % udev->nr_queues];
}

static void tcmur_cmd_put(struct tcmur_cmd *tcmd)
{
	if (!refcount_dec_and_test(&tcmd->ref))
		return;

	if (tcmd->done) {
		complete(tcmd->done);
		return;
	}

	target_complete_cmd(tcmd->se_cmd, tcmd->status);
	kmem_cache_free(tcmur_cmd_cache, tcmd);
}

/* Drop the reference of the tag or of the pending list and set the result */
static void tcmur_cmd_end(struct tcmur_cmd *tcmd, u8 status)
{
	tcmd->status = status;
	tcmur_cmd_put(tcmd);
}

static void tcmur_end_cmds(struct list_head *cmds, u8 status)
{
	struct tcmur_cmd *tcmd, *tmp;

	list_for_each_entry_safe(tcmd, tmp, cmds, node) {
		list_del(&tcmd->node);
		tcmur_cmd_end(tcmd, status);
	}
}

/* Hand @tcmd to the server through the tag @io */
static void tcmur_io_start(struct tcmur_queue *q, struct tcmur_io *io,
			   struct tcmur_cmd *tcmd)
{
	lockdep_assert_held(&q->lock);

	tcmd->se_cmd->priv = NULL;
	io->cmd = tcmd;
	io->owned = true;
	q->descs[io - q->ios] = tcmd->desc;
}

static void tcmur_fetch_tw_cb(struct io_tw_req tw_req, io_tw_token_t tw)
{
	struct io_uring_cmd *ucmd = io_uring_cmd_from_tw(tw_req);
	struct tcmur_uring_pdu *pdu = io_uring_cmd_to_pdu(ucmd,
						struct tcmur_uring_pdu);

	io_uring_cmd_done(ucmd, pdu->res, IO_URING_CMD_TASK_WORK_ISSUE_FLAGS);
}

static void tcmur_queue_cmd(struct tcmur_dev *udev, struct tcmur_cmd *tcmd)
{
	struct tcmur_queue *q = tcmur_cmd_queue(udev, tcmd->se_cmd);
	struct io_uring_cmd *ucmd = NULL;
	struct tcmur_io *io;

	refcount_set(&tcmd->ref, 1);
	if (udev->cmd_timeout)
		tcmd->deadline = jiffies + udev->cmd_timeout * HZ;

	spin_lock(&q->lock);
	io = list_first_entry_or_null(&q->idle, struct tcmur_io, node);
	if (io) {
		list_del(&io->node);
		ucmd = io->ucmd;
		io->ucmd = NULL;
		tcmur_io_start(q, io, tcmd);
	} else {
		tcmd->se_cmd->priv = tcmd;
		list_add_tail(&tcmd->node, &q->pending);
	}
	spin_unlock(&q->lock);

	if (ucmd)
		io_uring_cmd_complete_in_task(ucmd, tcmur_fetch_tw_cb);
	if (udev->cmd_timeout)
		schedule_delayed_work(&udev->timeout_work,
				      udev->cmd_timeout * HZ);
}

static sense_reason_t tcmur_submit(struct se_cmd *se_cmd, u32 op, u64 offset,
				   u64 len, struct scatterlist *sgl,
				   u32 sgl_nents)
{
	struct tcmur_dev *udev = TCMUR_DEV(se_cmd->se_dev);
	struct tcmur_cmd *tcmd;

	tcmd = kmem_cache_zalloc(tcmur_cmd_cache, GFP_NOIO);
	if (!tcmd)
		return TCM_LOGICAL_UNIT_COMMUNICATION_FAILURE;

	tcmd->se_cmd = se_cmd;
	tcmd->sgl = sgl;
	tcmd->sgl_nents = sgl_nents;
	tcmd->desc.op = op;
	tcmd->desc.offset = offset;
	tcmd->desc.len = len;
	if (sgl)
		tcmd->desc.data_len = se_cmd->data_length;
	if (op == TCMUR_OP_WRITE && (se_cmd->se_cmd_flags & SCF_FUA))
		tcmd->desc.flags |= TCMUR_IO_F_FUA;

	tcmur_queue_cmd(udev, tcmd);
	return 0;
}

static sense_reason_t tcmur_execute_rw(struct se_cmd *se_cmd,
				       struct scatterlist *sgl, u32 sgl_nents,
				       enum dma_data_direction dir)
{
	u32 block_size = se_cmd->se_dev->dev_attrib.block_size;

	return tcmur_submit(se_cmd, dir == DMA_FROM_DEVICE ? TCMUR_OP_READ :
							     TCMUR_OP_WRITE,
			    se_cmd->t_task_lba * block_size,
			    se_cmd->data_length, sgl, sgl_nents);
}

static sense_reason_t tcmur_execute_sync_cache(struct se_cmd *se_cmd)
{
	u32 block_size = se_cmd->se_dev->dev_attrib.block_size;

	/* Pass a zero length to flush up to the end of the device */
	return tcmur_submit(se_cmd, TCMUR_OP_FLUSH,
			    se_cmd->t_task_lba * block_size,
			    se_cmd->data_length, NULL, 0);
}

static sense_reason_t tcmur_execute_unmap(struct se_cmd *se_cmd, sector_t lba,
					  sector_t nolb)
{
	u32 block_size = se_cmd->se_dev->dev_attrib.block_size;
	DECLARE_COMPLETION_ONSTACK(done);
	struct tcmur_cmd tcmd = {
		.se_cmd		= se_cmd,
		.done		= &done,
		.desc.op	= TCMUR_OP_UNMAP,
		.desc.offset	= lba * block_size,
		.desc.len	= nolb * block_size,
	};

	/* Wait here, as the core completes the command after all ranges */
	tcmur_queue_cmd(TCMUR_DEV(se_cmd->se_dev), &tcmd);
	wait_for_completion(&done);

	return tcmd.status ? TCM_LOGICAL_UNIT_COMMUNICATION_FAILURE : 0;
}

static sense_reason_t tcmur_execute_write_same(struct se_cmd *se_cmd)
{
	u32 block_size = se_cmd->se_dev->dev_attrib.block_size;

	return tcmur_submit(se_cmd, TCMUR_OP_WRITE_SAME,
			    se_cmd->t_task_lba * block_size,
			    (u64)sbc_get_write_same_sectors(se_cmd) * block_size,
			    se_cmd->t_data_sg, se_cmd->t_data_nents);
}

static bool tcmur_configure_unmap(struct se_device *dev)
{
	dev->dev_attrib.max_unmap_lba_count = UINT_MAX /
					      dev->dev_attrib.hw_block_size;
	dev->dev_attrib.max_unmap_block_desc_count = 1;
	dev->dev_attrib.unmap_granularity = 1;
	dev->dev_attrib.unmap_granularity_alignment = 0;
	return true;
}

static void tcmur_tmr_notify(struct se_device *dev, enum tcm_tmreq_table tmf,
			     struct list_head *aborted_cmds)
{
	struct tcmur_dev *udev = TCMUR_DEV(dev);
	struct tcmur_cmd *tcmd;
	struct tcmur_queue *q;
	struct se_cmd *se_cmd;

	/* Drop the aborted commands that no server has picked up yet */
	list_for_each_entry(se_cmd, aborted_cmds, state_list) {
		q = tcmur_cmd_queue(udev, se_cmd);

		spin_lock(&q->lock);
		tcmd = se_cmd->priv;
		if (tcmd) {
			se_cmd->priv = NULL;
			list_del(&tcmd->node);
		}
		spin_unlock(&q->lock);

		if (tcmd)
			tcmur_cmd_end(tcmd, SAM_STAT_TASK_ABORTED);
	}
}

static void tcmur_timeout_work(struct work_struct *work)
{
	struct tcmur_dev *udev = container_of(work, struct tcmur_dev,
					      timeout_work.work);
	unsigned long now = jiffies, next = 0;
	struct tcmur_cmd *tcmd, *tmp;
	struct tcmur_queue *q;
	struct tcmur_io *io;
	bool rearm = false;
	LIST_HEAD(expired);
	unsigned int i, j;

	for (i = 0; i < udev->nr_queues; i++) {
		q = &udev->queues[i];

		spin_lock(&q->lock);
		list_for_each_entry_safe(tcmd, tmp, &q->pending, node) {
			if (time_after(tcmd->deadline, now)) {
				if (!rearm || time_before(tcmd->deadline, next))
					next = tcmd->deadline;
				rearm = true;
				break;
			}
			tcmd->se_cmd->priv = NULL;
			list_move_tail(&tcmd->node, &expired);
		}
		for (j = 0; j < udev->queue_depth; j++) {
			io = &q->ios[j];
			tcmd = io->cmd;
			if (!tcmd)
				continue;
			if (time_after(tcmd->deadline, now)) {
				if (!rearm || time_before(tcmd->deadline, next))
					next = tcmd->deadline;
				rearm = true;
				continue;
			}
			/* Leave the tag to the server until it commits it */
			io->cmd = NULL;
			list_add_tail(&tcmd->node, &expired);
		}
		spin_unlock(&q->lock);
	}

	if (!list_empty(&expired))
		pr_warn_ratelimited("tcmur%d: command timed out\n",
				    udev->dev_id);
	tcmur_end_cmds(&expired, SAM_STAT_CHECK_CONDITION);

	if (rearm)
		schedule_delayed_work(&udev->timeout_work, next - now);
}

/* Take a reference on the command the server works on in (@q_id, @tag) */
static struct tcmur_cmd *tcmur_get_cmd(struct tcmur_dev *udev, u16 q_id,
				       u16 tag)
{
	struct tcmur_cmd *tcmd;
	struct tcmur_queue *q;

	if (q_id >= udev->nr_queues || tag >= udev->queue_depth)
		return NULL;

	q = &udev->queues[q_id];
	spin_lock(&q->lock);
	tcmd = q->ios[tag].cmd;
	if (tcmd)
		refcount_inc(&tcmd->ref);
	spin_unlock(&q->lock);

	return tcmd;
}

static void tcmur_cancel_fetch(struct io_uring_cmd *ucmd,
			       unsigned int issue_flags)
{
	struct tcmur_uring_pdu *pdu = io_uring_cmd_to_pdu(ucmd,
						struct tcmur_uring_pdu);
	struct tcmur_queue *q = pdu->q;
	struct tcmur_io *io = pdu->io;
	bool found = false;

	spin_lock(&q->lock);
	if (io->ucmd == ucmd) {
		list_del(&io->node);
		io->ucmd = NULL;
		found = true;
	}
	spin_unlock(&q->lock);

	if (found)
		io_uring_cmd_done(ucmd, -ECANCELED, issue_flags);
}

static int tcmur_fetch(struct tcmur_queue *q, struct tcmur_io *io,
		       struct io_uring_cmd *ucmd, unsigned int issue_flags)
{
	struct tcmur_uring_pdu *pdu = io_uring_cmd_to_pdu(ucmd,
						struct tcmur_uring_pdu);
	struct tcmur_cmd *tcmd;
	int ret = 0;

	spin_lock(&q->lock);
	if (q->udev->dead) {
		ret = -ENODEV;
	} else if (io->ucmd || io->owned) {
		ret = -EBUSY;
	} else if (!list_empty(&q->pending)) {
		tcmd = list_first_entry(&q->pending, struct tcmur_cmd, node);
		list_del(&tcmd->node);
		tcmur_io_start(q, io, tcmd);
	} else {
		pdu->q = q;
		pdu->io = io;
		pdu->res = 0;
		io->ucmd = ucmd;
		list_add(&io->node, &q->idle);
		ret = -EIOCBQUEUED;
	}
	spin_unlock(&q->lock);

	if (ret == -EIOCBQUEUED)
		io_uring_cmd_mark_cancelable(ucmd, issue_flags);
	return ret;
}

static int tcmur_commit(struct tcmur_queue *q, struct tcmur_io *io, int result)
{
	struct tcmur_cmd *tcmd;

	spin_lock(&q->lock);
	if (!io->owned) {
		spin_unlock(&q->lock);
		return -EINVAL;
	}
	tcmd = io->cmd;
	io->cmd = NULL;
	io->owned = false;
	spin_unlock(&q->lock);

	/* Skip a command that timed out already */
	if (tcmd)
		tcmur_cmd_end(tcmd, result ? SAM_STAT_CHECK_CONDITION :
					     SAM_STAT_GOOD);
	return 0;
}

static void tcmur_buf_release(void *priv)
{
	tcmur_cmd_put(priv);
}

static int tcmur_register_buf(struct tcmur_dev *udev, u16 q_id, u16 tag,
			      struct io_uring_cmd *ucmd, unsigned int index,
			      unsigned int issue_flags)
{
	struct tcmur_cmd *tcmd = tcmur_get_cmd(udev, q_id, tag);
	unsigned int len, n = 0;
	struct scatterlist *sg;
	struct bio_vec *bvs;
	int ret = -EINVAL;
	u32 left;
	int i;

	if (!tcmd)
		return -EINVAL;
	if (!tcmd->desc.data_len)
		goto put_cmd;

	bvs = kmalloc_array(tcmd->sgl_nents, sizeof(*bvs), GFP_KERNEL);
	if (!bvs) {
		ret = -ENOMEM;
		goto put_cmd;
	}

	left = tcmd->desc.data_len;
	for_each_sg(tcmd->sgl, sg, tcmd->sgl_nents, i) {
		len = min(sg->length, left);
		bvec_set_page(&bvs[n++], sg_page(sg), len, sg->offset);
		left -= len;
		if (!left)
			break;
	}

	/* Keep the command reference until the buffer is released */
	ret = io_buffer_register_bvec(ucmd, bvs, n, tcmur_buf_release, tcmd,
				      tcmd->desc.op == TCMUR_OP_READ ?
				      IO_BUF_DEST : IO_BUF_SOURCE,
				      index, issue_flags);
	kfree(bvs);
	if (!ret)
		return 0;
put_cmd:
	tcmur_cmd_put(tcmd);
	return ret;
}

static int tcmur_ch_uring_cmd_local(struct io_uring_cmd *ucmd,
				    unsigned int issue_flags)
{
	const struct tcmur_io_cmd *ioc = io_uring_sqe_cmd(ucmd->sqe,
							  struct tcmur_io_cmd);
	struct tcmur_dev *udev = ucmd->file->private_data;
	u16 q_id = READ_ONCE(ioc->q_id);
	u16 tag = READ_ONCE(ioc->tag);
	struct tcmur_queue *q;
	struct tcmur_io *io;
	int ret;

	if (q_id >= udev->nr_queues || tag >= udev->queue_depth)
		return -EINVAL;

	q = &udev->queues[q_id];
	io = &q->ios[tag];

	switch (ucmd->cmd_op) {
	case TCMUR_IO_FETCH:
		return tcmur_fetch(q, io, ucmd, issue_flags);
	case TCMUR_IO_COMMIT_AND_FETCH:
		ret = tcmur_commit(q, io, READ_ONCE(ioc->result));
		if (ret)
			return ret;
		return tcmur_fetch(q, io, ucmd, issue_flags);
	case TCMUR_IO_REGISTER_BUF:
		return tcmur_register_buf(udev, q_id, tag, ucmd,
					  READ_ONCE(ioc->addr), issue_flags);
	case TCMUR_IO_UNREGISTER_BUF:
		return io_buffer_unregister(ucmd, READ_ONCE(ioc->addr),
					    issue_flags);
	default:
		return -EOPNOTSUPP;
	}
}

static void tcmur_ch_uring_cmd_tw_cb(struct io_tw_req tw_req, io_tw_token_t tw)
{
	unsigned int issue_flags = IO_URING_CMD_TASK_WORK_ISSUE_FLAGS;
	struct io_uring_cmd *ucmd = io_uring_cmd_from_tw(tw_req);
	int ret = -ECANCELED;

	if (!tw.cancel)
		ret = tcmur_ch_uring_cmd_local(ucmd, issue_flags);
	if (ret != -EIOCBQUEUED)
		io_uring_cmd_done(ucmd, ret, issue_flags);
}

static int tcmur_ch_uring_cmd(struct io_uring_cmd *ucmd,
			      unsigned int issue_flags)
{
	if (unlikely(issue_flags & IO_URING_F_CANCEL)) {
		tcmur_cancel_fetch(ucmd, issue_flags);
		return 0;
	}

	/* Run in the submitting task, where fetch commands are completed */
	if (unlikely(issue_flags & IO_URING_F_UNLOCKED)) {
		io_uring_cmd_complete_in_task(ucmd, tcmur_ch_uring_cmd_tw_cb);
		return -EIOCBQUEUED;
	}

	return tcmur_ch_uring_cmd_local(ucmd, issue_flags);
}

/* Copy between the data pages of a command and the buffer of the server */
static ssize_t tcmur_ch_copy(struct kiocb *iocb, struct iov_iter *iter,
			     bool to_cmd)
{
	struct tcmur_dev *udev = iocb->ki_filp->private_data;
	u32 off = iocb->ki_pos & TCMUR_BUF_OFF_MASK;
	u16 tag = iocb->ki_pos >> TCMUR_BUF_TAG_SHIFT;
	u16 q_id = iocb->ki_pos >> TCMUR_BUF_QID_SHIFT;
	size_t count, n, copied;
	struct tcmur_cmd *tcmd;
	struct scatterlist *sg;
	ssize_t done = 0;
	int i;

	tcmd = tcmur_get_cmd(udev, q_id, tag);
	if (!tcmd)
		return -EINVAL;

	if (to_cmd != (tcmd->desc.op == TCMUR_OP_READ) ||
	    off > tcmd->desc.data_len) {
		done = -EINVAL;
		goto put_cmd;
	}

	count = min(iov_iter_count(iter), tcmd->desc.data_len - off);
	for_each_sg(tcmd->sgl, sg, tcmd->sgl_nents, i) {
		if (!count)
			break;
		if (off >= sg->length) {
			off -= sg->length;
			continue;
		}

		n = min(sg->length - off, count);
		if (to_cmd)
			copied = copy_page_from_iter(sg_page(sg),
						     sg->offset + off, n, iter);
		else
			copied = copy_page_to_iter(sg_page(sg),
						   sg->offset + off, n, iter);
		done += copied;
		count -= copied;
		if (copied != n)
			break;
		off = 0;
	}
	if (!done && count)
		done = -EFAULT;
put_cmd:
	tcmur_cmd_put(tcmd);
	return done;
}

static ssize_t tcmur_ch_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	return tcmur_ch_copy(iocb, to, false);
}

static ssize_t tcmur_ch_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	return tcmur_ch_copy(iocb, from, true);
}

static size_t tcmur_desc_area_size(struct tcmur_dev *udev)
{
	return PAGE_ALIGN(udev->queue_depth * sizeof(struct tcmur_io_desc));
}

static int tcmur_ch_mmap(struct file *filp, struct vm_area_struct *vma)
{
	struct tcmur_dev *udev = filp->private_data;
	u64 off = (u64)vma->vm_pgoff << PAGE_SHIFT;
	u32 rem;
	u64 q_id = div_u64_rem(off, TCMUR_DESC_AREA_SIZE, &rem);

	if (rem || q_id >= udev->nr_queues ||
	    vma->vm_end - vma->vm_start != tcmur_desc_area_size(udev))
		return -EINVAL;

	/* Refuse writable mappings, as only the kernel writes descriptors */
	if (vma->vm_flags & VM_WRITE)
		return -EPERM;
	vm_flags_clear(vma, VM_MAYWRITE);

	return remap_vmalloc_range(vma, udev->queues[q_id].descs, 0);
}

static long tcmur_ch_ioctl(struct file *filp, unsigned int cmd,
			   unsigned long arg)
{
	struct tcmur_dev *udev = filp->private_data;
	struct tcmur_dev_info info = {
		.dev_size	= udev->dev_size,
		.block_size	= udev->block_size,
		.max_io_size	= TCMUR_MAX_IO_SIZE,
		.nr_queues	= udev->nr_queues,
		.queue_depth	= udev->queue_depth,
	};

	if (cmd != TCMUR_GET_DEV_INFO)
		return -ENOTTY;

	if (copy_to_user((void __user *)arg, &info, sizeof(info)))
		return -EFAULT;
	return 0;
}

static int tcmur_ch_open(struct inode *inode, struct file *filp)
{
	struct tcmur_dev *udev = container_of(inode->i_cdev, struct tcmur_dev,
					      cdev);

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (test_and_set_bit(TCMUR_DEV_OPEN, &udev->flags))
		return -EBUSY;

	filp->private_data = udev;
	return 0;
}

static int tcmur_ch_release(struct inode *inode, struct file *filp)
{
	struct tcmur_dev *udev = filp->private_data;
	struct tcmur_queue *q;
	struct tcmur_io *io;
	LIST_HEAD(failed);
	unsigned int i, j;

	/* Fail the commands that the server did not commit */
	for (i = 0; i < udev->nr_queues; i++) {
		q = &udev->queues[i];

		spin_lock(&q->lock);
		for (j = 0; j < udev->queue_depth; j++) {
			io = &q->ios[j];
			io->owned = false;
			if (!io->cmd)
				continue;
			list_add_tail(&io->cmd->node, &failed);
			io->cmd = NULL;
		}
		spin_unlock(&q->lock);
	}
	tcmur_end_cmds(&failed, SAM_STAT_CHECK_CONDITION);

	clear_bit(TCMUR_DEV_OPEN, &udev->flags);
	return 0;
}

static const struct file_operations tcmur_ch_fops = {
	.owner		= THIS_MODULE,
	.open		= tcmur_ch_open,
	.release	= tcmur_ch_release,
	.read_iter	= tcmur_ch_read_iter,
	.write_iter	= tcmur_ch_write_iter,
	.uring_cmd	= tcmur_ch_uring_cmd,
	.mmap		= tcmur_ch_mmap,
	.unlocked_ioctl	= tcmur_ch_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
};

static void tcmur_free_queues(struct tcmur_dev *udev)
{
	unsigned int i;

	if (!udev->queues)
		return;

	for (i = 0; i < udev->nr_queues; i++) {
		vfree(udev->queues[i].descs);
		kvfree(udev->queues[i].ios);
	}
	kvfree(udev->queues);
	udev->queues = NULL;
}

static int tcmur_alloc_queues(struct tcmur_dev *udev)
{
	struct tcmur_queue *q;
	unsigned int i;

	udev->queues = kvcalloc(udev->nr_queues, sizeof(*udev->queues),
				GFP_KERNEL);
	if (!udev->queues)
		return -ENOMEM;

	for (i = 0; i < udev->nr_queues; i++) {
		q = &udev->queues[i];

		spin_lock_init(&q->lock);
		INIT_LIST_HEAD(&q->idle);
		INIT_LIST_HEAD(&q->pending);
		q->udev = udev;
		q->ios = kvcalloc(udev->queue_depth, sizeof(*q->ios),
				  GFP_KERNEL);
		q->descs = vmalloc_user(tcmur_desc_area_size(udev));
		if (!q->ios || !q->descs) {
			tcmur_free_queues(udev);
			return -ENOMEM;
		}
	}
	return 0;
}

static void tcmur_dev_call_rcu(struct rcu_head *p)
{
	struct se_device *dev = container_of(p, struct se_device, rcu_head);

	kfree(TCMUR_DEV(dev));
}

static void tcmur_cdev_release(struct device *dev)
{
	struct tcmur_dev *udev = container_of(dev, struct tcmur_dev, cdev_dev);

	tcmur_free_queues(udev);
	if (udev->dev_id >= 0)
		ida_free(&tcmur_ida, udev->dev_id);
	call_rcu(&udev->se_dev.rcu_head, tcmur_dev_call_rcu);
}

static int tcmur_attach_hba(struct se_hba *hba, u32 host_id)
{
	return 0;
}

static void tcmur_detach_hba(struct se_hba *hba)
{
}

static struct se_device *tcmur_alloc_device(struct se_hba *hba,
					    const char *name)
{
	struct tcmur_dev *udev;

	udev = kzalloc_obj(*udev);
	if (!udev)
		return NULL;

	udev->dev_id = -1;
	udev->nr_queues = 1;
	udev->queue_depth = TCMUR_DEF_QUEUE_DEPTH;
	udev->block_size = TCMUR_DEF_BLOCK_SIZE;
	udev->cmd_timeout = TCMUR_DEF_CMD_TIMEOUT;
	INIT_DELAYED_WORK(&udev->timeout_work, tcmur_timeout_work);

	device_initialize(&udev->cdev_dev);
	udev->cdev_dev.class = &tcmur_class;
	udev->cdev_dev.release = tcmur_cdev_release;

	return &udev->se_dev;
}

static int tcmur_configure_device(struct se_device *dev)
{
	struct tcmur_dev *udev = TCMUR_DEV(dev);
	int ret;

	if (!udev->dev_size || (udev->dev_size & (udev->block_size - 1))) {
		pr_err("dev_size must be a multiple of the block size\n");
		return -EINVAL;
	}

	ret = tcmur_alloc_queues(udev);
	if (ret)
		return ret;

	ret = ida_alloc_max(&tcmur_ida, TCMUR_MINORS - 1, GFP_KERNEL);
	if (ret < 0)
		goto free_queues;
	udev->dev_id = ret;

	dev->dev_attrib.hw_block_size = udev->block_size;
	dev->dev_attrib.hw_max_sectors = TCMUR_MAX_IO_SIZE / udev->block_size;
	dev->dev_attrib.hw_queue_depth = udev->nr_queues * udev->queue_depth;
	dev->dev_attrib.max_write_same_len = TCMUR_MAX_WRITE_SAME_LEN;
	dev->dev_attrib.is_nonrot = 1;

	udev->cdev_dev.devt = MKDEV(MAJOR(tcmur_devt), udev->dev_id);
	ret = dev_set_name(&udev->cdev_dev, "tcmur%d", udev->dev_id);
	if (ret)
		goto free_id;

	cdev_init(&udev->cdev, &tcmur_ch_fops);
	udev->cdev.owner = THIS_MODULE;
	ret = cdev_device_add(&udev->cdev, &udev->cdev_dev);
	if (ret)
		goto free_id;

	return 0;

free_id:
	ida_free(&tcmur_ida, udev->dev_id);
	udev->dev_id = -1;
free_queues:
	tcmur_free_queues(udev);
	return ret;
}

static void tcmur_destroy_device(struct se_device *dev)
{
	struct tcmur_dev *udev = TCMUR_DEV(dev);
	struct tcmur_uring_pdu *pdu;
	struct io_uring_cmd *ucmd;
	struct tcmur_queue *q;
	struct tcmur_io *io;
	unsigned int i;

	cdev_device_del(&udev->cdev, &udev->cdev_dev);

	/*
	 * Tell the server that the device is gone. Complete the fetch
	 * commands from task work, like tcmur_queue_cmd() does.
	 */
	for (i = 0; i < udev->nr_queues; i++) {
		q = &udev->queues[i];

		spin_lock(&q->lock);
		udev->dead = true;
		while (!list_empty(&q->idle)) {
			io = list_first_entry(&q->idle, struct tcmur_io, node);
			list_del(&io->node);
			ucmd = io->ucmd;
			io->ucmd = NULL;
			pdu = io_uring_cmd_to_pdu(ucmd, struct tcmur_uring_pdu);
			pdu->res = -ENODEV;
			io_uring_cmd_complete_in_task(ucmd, tcmur_fetch_tw_cb);
		}
		spin_unlock(&q->lock);
	}

	cancel_delayed_work_sync(&udev->timeout_work);
}

static void tcmur_free_device(struct se_device *dev)
{
	put_device(&TCMUR_DEV(dev)->cdev_dev);
}

enum {
	Opt_dev_size, Opt_block_size, Opt_nr_queues, Opt_queue_depth,
	Opt_cmd_time_out, Opt_err,
};

static const match_table_t tcmur_tokens = {
	{ Opt_dev_size,		"dev_size=%s" },
	{ Opt_block_size,	"block_size=%u" },
	{ Opt_nr_queues,	"nr_queues=%u" },
	{ Opt_queue_depth,	"queue_depth=%u" },
	{ Opt_cmd_time_out,	"cmd_time_out=%u" },
	{ Opt_err,		NULL }
};

static ssize_t tcmur_set_configfs_dev_params(struct se_device *dev,
					     const char *page, ssize_t count)
{
	struct tcmur_dev *udev = TCMUR_DEV(dev);
	substring_t args[MAX_OPT_ARGS];
	char *orig, *ptr, *opts;
	int ret = 0, token, val;
	u64 size;

	if (target_dev_configured(dev))
		return -EBUSY;

	opts = kstrdup(page, GFP_KERNEL);
	if (!opts)
		return -ENOMEM;
	orig = opts;

	while (!ret && (ptr = strsep(&opts, ",\n")) != NULL) {
		if (!*ptr)
			continue;

		token = match_token(ptr, tcmur_tokens, args);
		if (token == Opt_dev_size) {
			ret = match_u64(&args[0], &size);
			if (!ret)
				udev->dev_size = size;
			continue;
		}
		if (token == Opt_err || match_int(&args[0], &val) || val < 0) {
			ret = -EINVAL;
			break;
		}

		switch (token) {
		case Opt_block_size:
			if (val < 512 || val > PAGE_SIZE || !is_power_of_2(val))
				ret = -EINVAL;
			else
				udev->block_size = val;
			break;
		case Opt_nr_queues:
			if (!val || val > TCMUR_MAX_NR_QUEUES)
				ret = -EINVAL;
			else
				udev->nr_queues = val;
			break;
		case Opt_queue_depth:
			if (!val || val > TCMUR_MAX_QUEUE_DEPTH)
				ret = -EINVAL;
			else
				udev->queue_depth = val;
			break;
		case Opt_cmd_time_out:
			udev->cmd_timeout = val;
			break;
		}
	}

	kfree(orig);
	return ret ? ret : count;
}

static ssize_t tcmur_show_configfs_dev_params(struct se_device *dev, char *b)
{
	struct tcmur_dev *udev = TCMUR_DEV(dev);
	ssize_t bl = 0;

	if (udev->dev_id >= 0)
		bl += sprintf(b + bl, "Device: /dev/tcmur%d ", udev->dev_id);
	bl += sprintf(b + bl, "Size: %llu Block size: %u", udev->dev_size,
		      udev->block_size);
	bl += sprintf(b + bl, " Queues: %u Queue depth: %u", udev->nr_queues,
		      udev->queue_depth);
	bl += sprintf(b + bl, " Command timeout: %u", udev->cmd_timeout);
	bl += sprintf(b + bl, "\n");
	return bl;
}

static sector_t tcmur_get_blocks(struct se_device *dev)
{
	struct tcmur_dev *udev = TCMUR_DEV(dev);

	return div_u64(udev->dev_size, dev->dev_attrib.block_size) - 1;
}

static struct exec_cmd_ops tcmur_exec_cmd_ops = {
	.execute_rw		= tcmur_execute_rw,
	.execute_sync_cache	= tcmur_execute_sync_cache,
	.execute_unmap		= tcmur_execute_unmap,
	.execute_write_same	= tcmur_execute_write_same,
};

static sense_reason_t tcmur_parse_cdb(struct se_cmd *se_cmd)
{
	return sbc_parse_cdb(se_cmd, &tcmur_exec_cmd_ops);
}

static const struct target_backend_ops tcmur_ops = {
	.name			= "uring",
	.inquiry_prod		= "URING",
	.inquiry_rev		= TCMUR_VERSION,
	.owner			= THIS_MODULE,
	.attach_hba		= tcmur_attach_hba,
	.detach_hba		= tcmur_detach_hba,
	.alloc_device		= tcmur_alloc_device,
	.configure_device	= tcmur_configure_device,
	.destroy_device		= tcmur_destroy_device,
	.free_device		= tcmur_free_device,
	.configure_unmap	= tcmur_configure_unmap,
	.parse_cdb		= tcmur_parse_cdb,
	.tmr_notify		= tcmur_tmr_notify,
	.set_configfs_dev_params = tcmur_set_configfs_dev_params,
	.show_configfs_dev_params = tcmur_show_configfs_dev_params,
	.get_device_type	= sbc_get_device_type,
	.get_blocks		= tcmur_get_blocks,
	.tb_dev_attrib_attrs	= sbc_attrib_attrs,
};

static int __init tcmur_module_init(void)
{
	int ret;

	tcmur_cmd_cache = KMEM_CACHE(tcmur_cmd, 0);
	if (!tcmur_cmd_cache)
		return -ENOMEM;

	ret = alloc_chrdev_region(&tcmur_devt, 0, TCMUR_MINORS, "tcm-uring");
	if (ret)
		goto destroy_cache;

	ret = class_register(&tcmur_class);
	if (ret)
		goto unregister_chrdev;

	ret = transport_backend_register(&tcmur_ops);
	if (ret)
		goto unregister_class;

	return 0;

unregister_class:
	class_unregister(&tcmur_class);
unregister_chrdev:
	unregister_chrdev_region(tcmur_devt, TCMUR_MINORS);
destroy_cache:
	kmem_cache_destroy(tcmur_cmd_cache);
	return ret;
}

static void __exit tcmur_module_exit(void)
{
	target_backend_unregister(&tcmur_ops);
	class_unregister(&tcmur_class);
	unregister_chrdev_region(tcmur_devt, TCMUR_MINORS);
	/* Wait for the devices that tcmur_cdev_release() frees with RCU */
	rcu_barrier();
	kmem_cache_destroy(tcmur_cmd_cache);
}

module_init(tcmur_module_init);
module_exit(tcmur_module_exit);

MODULE_DESCRIPTION("TCM io_uring subsystem plugin");
MODULE_AUTHOR("Qiliang Yuan <qiliang.yuan@linux.dev>");
MODULE_LICENSE("GPL");
