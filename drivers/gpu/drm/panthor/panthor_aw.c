// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2026 ARM Limited. All rights reserved. */

#include <linux/platform_device.h>
#include <linux/spinlock.h>

#include <drm/drm_managed.h>
#include <drm/drm_print.h>
#include <drm/drm_drv.h>

#include "panthor_am_msg.h"
#include "panthor_aw.h"
#include "panthor_device.h"
#include "panthor_fw.h"
#include "panthor_hw.h"
#include "panthor_sched.h"

#include "panthor_trace.h"

#define WINDOW_CONTROL_BASE				0x0
#define WINDOW_CONTROL_SIZE				0x1000

#define WINDOW_STATUS					0x43c
#define   WINDOW_STATUS_IRQ_WINDOW_CONTROL		BIT(0)
#define   WINDOW_STATUS_IRQ_GPU_CONTROL			BIT(1)
#define   WINDOW_STATUS_IRQ_GPU_POWER			BIT(2)
#define   WINDOW_STATUS_IRQ_JOB_CONTROL			BIT(3)
#define   WINDOW_STATUS_IRQ_MMU_CONTROL			BIT(4)
#define   WINDOW_STATUS_WINDOW_OPEN			BIT(31)

#define WINDOW_INT_BASE					0x440
#define   WINDOW_IRQ_MESSAGE				BIT(0)
#define   WINDOW_IRQ_INVALID_ACCESS			BIT(1)
#define   WINDOW_IRQ_WINDOW_OPENING			BIT(2)
#define   WINDOW_IRQ_WINDOW_OPENED			BIT(3)
#define   WINDOW_IRQ_WINDOW_CLOSED			BIT(4)

#define WINDOW_MESSAGE_BASE				0x460

#define WINDOW_IRQ_MASK \
	(WINDOW_IRQ_MESSAGE | WINDOW_IRQ_WINDOW_OPENED | WINDOW_IRQ_WINDOW_CLOSED)

#define PANTHOR_AW_HANDSHAKE_TIMEOUT_MS			(5 * MSEC_PER_SEC)
#define PANTHOR_AW_GPU_REQUEST_TIMEOUT_MS		(5 * MSEC_PER_SEC)
#define PANTHOR_AW_STATE_TRANSITION_TIMEOUT_MS		(5 * MSEC_PER_SEC)

#define panthor_aw_wait_cond(_aw, _cond, _timeout_ms)				\
({										\
	int __ret = 0;								\
	if (!wait_event_timeout((_aw)->waitqueue, _cond,			\
				msecs_to_jiffies(_timeout_ms)))			\
		if (!(_cond))							\
			__ret = -ETIMEDOUT;					\
	__ret;									\
})

struct panthor_aw {
	/** @ptdev: Pointer to Panthor device */
	struct panthor_device *ptdev;

	/** @iomem: CPU mapping of WINDOW_CONTROL iomem region */
	void __iomem *iomem;

	/** @irq: IRQ data */
	struct panthor_irq irq;

	/** @msg: Messaging data */
	struct panthor_am_msg msg;

	/** @waitqueue: Event wait queue. Not IRQ safe */
	wait_queue_head_t waitqueue;

	/** @lock: Protects @state */
	spinlock_t lock;

	/** @state: Current state of the AW */
	atomic_t state;

	/** @wq: Scheduler workqueue to dispatch events */
	struct workqueue_struct *wq;

	/** @msg_retry_work: Work to resend messages */
	struct work_struct msg_retry_work;

	/** @post_yield_work: Work to yield the GPU */
	struct work_struct post_yield_work;
};

static bool panthor_aw_is_open(struct panthor_aw *aw)
{
	return gpu_read(aw->iomem, WINDOW_STATUS) & WINDOW_STATUS_WINDOW_OPEN;
}

static bool panthor_aw_irq_is_close_pending(struct panthor_aw *aw)
{
	return gpu_read(aw->irq.iomem, INT_RAWSTAT) & WINDOW_IRQ_WINDOW_CLOSED;
}

static void panthor_aw_state_set(struct panthor_aw *aw, enum panthor_aw_state new)
{
	atomic_set(&aw->state, new);

	wake_up_all(&aw->waitqueue);
}

static bool panthor_aw_state_try_set(struct panthor_aw *aw,
				     enum panthor_aw_state expected,
				     enum panthor_aw_state new)
{
	int old_state = atomic_cmpxchg(&aw->state, expected, new);
	bool res = (old_state == expected);

	if (res)
		wake_up_all(&aw->waitqueue);

	return res;
}

static int panthor_aw_state_wait(struct panthor_aw *aw,
				 enum panthor_aw_state target, u32 timeout_ms)
{
	return panthor_aw_wait_cond(aw, atomic_read(&aw->state) == target, timeout_ms);
}

static int panthor_aw_state_wait_transition(struct panthor_aw *aw, u32 timeout_ms)
{
	return panthor_aw_wait_cond(
		aw,
		(atomic_read(&aw->state) == PANTHOR_AW_STATE_READY ||
		 atomic_read(&aw->state) == PANTHOR_AW_STATE_GPU_GRANTED),
		timeout_ms);
}

static void panthor_aw_post_yield_work(struct work_struct *work)
{
	struct panthor_aw *aw =
		container_of(work, struct panthor_aw, post_yield_work);
	struct panthor_device *ptdev = aw->ptdev;
	struct device *dev = ptdev->base.dev;
	int ret;

	scoped_guard(spinlock_irqsave, &aw->lock) {
		/* Something else has progressed the state to READY. */
		if (atomic_read(&aw->state) != PANTHOR_AW_STATE_SUSPEND_PENDING)
			return;
	}

	/*
	 * Ensure in-progress resume is completed and prevent future RPM suspend
	 * to keep the clocks turned on when accessing HW registers.
	 */
	pm_runtime_get_noresume(dev);
	pm_runtime_barrier(dev);

	ret = panthor_device_suspend_hw_components(ptdev);
	if (ret)
		dev_warn(dev, "Failed to suspend hardware components.");

	scoped_guard(spinlock_irqsave, &aw->lock)
		panthor_aw_state_set(aw, PANTHOR_AW_STATE_READY);

	/*
	 * schedule an immediate tick to re-evaluate if there is any additional
	 * work. This will request access to the GPU again and if the driver has
	 * gone idle, it will yield GPU access via the runtime suspend path.
	 */
	panthor_sched_resume(ptdev);

	pm_runtime_put_autosuspend(dev);
}

static bool panthor_aw_schedule_post_yield_work(struct panthor_aw *aw)
{
	lockdep_assert_held(&aw->lock);

	if (panthor_aw_state_try_set(aw, PANTHOR_AW_STATE_GPU_GRANTED,
				     PANTHOR_AW_STATE_SUSPEND_PENDING)) {
		queue_work(aw->wq, &aw->post_yield_work);
		return true;
	}

	return false;
}

static void panthor_aw_msg_retry_work(struct work_struct *work)
{
	struct panthor_aw *aw =
		container_of(work, struct panthor_aw, msg_retry_work);
	struct panthor_am_msg *msg = &aw->msg;
	int ret;

	ret = panthor_am_msg_retry(msg);
	if (ret == -EINVAL)
		drm_warn(&aw->ptdev->base, "Send FIFO unexpectedly empty");

	if (ret == -EBUSY || ret == -EAGAIN)
		queue_work(aw->wq, &aw->msg_retry_work);
}

static void panthor_aw_send_msg(struct panthor_aw *aw, u64 message)
{
	struct panthor_device *ptdev = aw->ptdev;
	int ret;

	ret = panthor_am_msg_send(&aw->msg, message);
	if (ret == -ENOSPC)
		drm_err(&ptdev->base, "Send FIFO is full");

	if (ret == -EBUSY) {
		drm_dbg(&ptdev->base, "Pending messages, scheduling retry work");
		queue_work(aw->wq, &aw->msg_retry_work);
	}
}

static void panthor_aw_handshake_handle(struct panthor_aw *aw, u64 message)
{
	struct panthor_device *ptdev = aw->ptdev;
	bool acked = AM_MSG_ACK_GET(message);
	u8 version = AM_MSG_VERSION_GET(message);
	u8 reply_version = AM_MSG_CURRENT_VERSION;
	int ret;

	ret = panthor_am_msg_version_validate(&aw->msg, version, acked,
					      &reply_version);
	if (ret == -EOPNOTSUPP)
		drm_warn(&ptdev->base,
			 "Msg protocol version less than minimum supported (%u < %u)",
			 version, AM_MSG_MIN_SUPPORTED_VERSION);

	if (!acked) {
		u64 reply = VM_ARB_INIT_MAKE(1, reply_version);

		panthor_aw_send_msg(aw, reply);

		guard(spinlock_irqsave)(&aw->lock);

		/*
		 * If state is GPU_REQUEST, arbiter previously completed
		 * handshake, New INIT could mean that the arbiter was restarted
		 * and we need to resend GPU_REQUEST.
		 */
		if (atomic_read(&aw->state) == PANTHOR_AW_STATE_GPU_REQUEST) {
			panthor_aw_send_msg(aw, VM_ARB_GPU_REQUEST);
			return;
		}
	}

	scoped_guard(spinlock_irqsave, &aw->lock)
		panthor_aw_state_try_set(aw, PANTHOR_AW_STATE_INIT,
					 PANTHOR_AW_STATE_READY);
}

static void panthor_aw_handshake_init(struct panthor_aw *aw)
{
	u64 message = VM_ARB_INIT_MAKE(0, AM_MSG_CURRENT_VERSION);

	panthor_aw_send_msg(aw, message);
}

static void panthor_aw_handle_message(struct panthor_aw *aw)
{
	struct panthor_device *ptdev = aw->ptdev;
	const u64 message = panthor_am_msg_read(&aw->msg);
	const u8 msg_id = AM_MSG_ID_GET(message);

	/* currently only support ARB_VM_INIT */
	if (msg_id == ARB_VM_INIT)
		panthor_aw_handshake_handle(aw, message);
	else
		drm_warn(&ptdev->base, "Unsupported msg id (0x%x)", msg_id);
}

static void panthor_aw_handle_window_closed(struct panthor_aw *aw)
{
	struct panthor_device *ptdev = aw->ptdev;

	guard(spinlock_irqsave)(&aw->lock);

	if (panthor_aw_is_open(aw))
		return;

	switch (atomic_read(&aw->state)) {
	case PANTHOR_AW_STATE_RESET_ACTIVE:
		/* Ignore this WINDOW_CLOSED as part of reset operation. */
		return;
	case PANTHOR_AW_STATE_GPU_GRANTED:
		panthor_aw_schedule_post_yield_work(aw);
		break;
	case PANTHOR_AW_STATE_GPU_REQUEST:
		/*
		 * Window may have been closed immediately after opening.
		 * Setting state back to READY will prevent WINDOW_OPENED from
		 * mistakenly transitioning the state to GRANTED.
		 */
	case PANTHOR_AW_STATE_YIELDING:
		/* Triggered from messaged-based yield. Unblock its wait */
		panthor_aw_state_set(aw, PANTHOR_AW_STATE_READY);
		break;
	default:
		drm_warn(&ptdev->base, "Unexpected WINDOW_CLOSED received");
		break;
	}
}

static void panthor_aw_handle_window_opened(struct panthor_aw *aw)
{
	guard(spinlock_irqsave)(&aw->lock);

	if (!panthor_aw_is_open(aw))
		return;

	switch (atomic_read(&aw->state)) {
	case PANTHOR_AW_STATE_RESET_ACTIVE:
		/* Ignore this WINDOW_OPENED as part of reset operation. */
		return;
	case PANTHOR_AW_STATE_GPU_GRANTED:
	case PANTHOR_AW_STATE_SUSPEND_PENDING:
	case PANTHOR_AW_STATE_INIT:
		break;
	case PANTHOR_AW_STATE_GPU_REQUEST:
		panthor_aw_state_set(aw, PANTHOR_AW_STATE_GPU_GRANTED);
		break;
	default:
		panthor_aw_state_set(aw, PANTHOR_AW_STATE_YIELDING);
		panthor_aw_send_msg(aw, VM_ARB_GPU_STOPPED);
	}
}

static irqreturn_t panthor_aw_irq_raw_hander(int irq, void *data)
{
	struct panthor_irq *pirq = data;
	struct panthor_device *ptdev = pirq->ptdev;
	struct panthor_aw *aw = ptdev->aw;
	u32 status;

	scoped_guard(spinlock_irqsave, &pirq->lock) {
		if (pirq->state != PANTHOR_IRQ_STATE_ACTIVE)
			return IRQ_NONE;
	}

	status = gpu_read(pirq->iomem, INT_STAT);
	if (!status)
		return IRQ_NONE;

	if (status & WINDOW_IRQ_MESSAGE)
		panthor_aw_handle_message(aw);

	if (status & WINDOW_IRQ_WINDOW_CLOSED)
		panthor_aw_handle_window_closed(aw);

	if (status & WINDOW_IRQ_WINDOW_OPENED)
		panthor_aw_handle_window_opened(aw);

	panthor_fw_notify_waitqueue(ptdev);
	gpu_write(pirq->iomem, INT_CLEAR, status);

	return IRQ_HANDLED;
}

static void panthor_aw_irq_suspend(struct panthor_irq *pirq)
{
	panthor_irq_suspend(pirq);
}

static void panthor_aw_irq_resume(struct panthor_irq *pirq)
{
	guard(spinlock_irqsave)(&pirq->lock);

	pirq->state = PANTHOR_IRQ_STATE_ACTIVE;
	gpu_write(pirq->iomem, INT_MASK, pirq->mask);
}

static int panthor_request_aw_irq(struct panthor_device *ptdev,
				  struct panthor_irq *pirq, int irq,
				  void __iomem *iomem)
{
	pirq->ptdev = ptdev;
	pirq->irq = irq;
	pirq->mask = 0;
	pirq->iomem = iomem;
	spin_lock_init(&pirq->lock);
	pirq->state = PANTHOR_IRQ_STATE_SUSPENDED;

	gpu_write(pirq->iomem, INT_MASK, 0);
	return devm_request_irq(ptdev->base.dev, irq, panthor_aw_irq_raw_hander,
				IRQF_SHARED, "panthor-aw", pirq);
}

static int panthor_aw_request(struct panthor_aw *aw)
{
	enum panthor_aw_state state;
	u32 timeout_ms;
	int ret;

again:
	scoped_guard(spinlock_irqsave, &aw->lock) {
		state = atomic_read(&aw->state);

		switch (state) {
		case PANTHOR_AW_STATE_GPU_GRANTED:
			return 0;
		case PANTHOR_AW_STATE_RESET_ACTIVE:
		case PANTHOR_AW_STATE_SUSPEND_PENDING:
			return -EAGAIN;
		case PANTHOR_AW_STATE_INIT:
			panthor_aw_handshake_init(aw);
			timeout_ms = PANTHOR_AW_HANDSHAKE_TIMEOUT_MS;
			break;
		case PANTHOR_AW_STATE_READY:
			if (!panthor_am_msg_supported(&aw->msg)) {
				drm_err(&aw->ptdev->base,
					"unsupported protocol version 0x%x. MIN: 0x%x CUR: 0x%x",
					aw->msg.version,
					AM_MSG_MIN_SUPPORTED_VERSION,
					AM_MSG_CURRENT_VERSION);
				return -EOPNOTSUPP;
			}

			panthor_aw_state_set(aw, PANTHOR_AW_STATE_GPU_REQUEST);
			panthor_aw_send_msg(aw, VM_ARB_GPU_REQUEST);
			fallthrough;
		case PANTHOR_AW_STATE_GPU_REQUEST:
			timeout_ms = PANTHOR_AW_GPU_REQUEST_TIMEOUT_MS;
			break;
		case PANTHOR_AW_STATE_YIELDING:
			if (!panthor_aw_is_open(aw) &&
			    !panthor_aw_irq_is_close_pending(aw)) {
				panthor_aw_state_set(aw, PANTHOR_AW_STATE_READY);
				goto again;
			}
			timeout_ms = PANTHOR_AW_STATE_TRANSITION_TIMEOUT_MS;
			break;
		}

		state = atomic_read(&aw->state);
	}

	ret = panthor_aw_wait_cond(aw, atomic_read(&aw->state) != state, timeout_ms);
	if (ret) {
		scoped_guard(spinlock_irqsave, &aw->lock) {
			switch (atomic_read(&aw->state)) {
			case PANTHOR_AW_STATE_GPU_GRANTED:
				return 0;
			case PANTHOR_AW_STATE_GPU_REQUEST:
				panthor_aw_state_set(aw, PANTHOR_AW_STATE_READY);
				break;
			default:
				break;
			}
		}

		return ret;
	}

	goto again;
}

static int __panthor_aw_suspend(struct panthor_aw *aw)
{
	scoped_guard(spinlock_irqsave, &aw->lock) {
		switch (atomic_read(&aw->state)) {
		case PANTHOR_AW_STATE_READY:
			return 0;
		case PANTHOR_AW_STATE_SUSPEND_PENDING:
			return 0;
		case PANTHOR_AW_STATE_GPU_GRANTED:
			panthor_aw_state_set(aw, PANTHOR_AW_STATE_YIELDING);
			panthor_aw_send_msg(aw, VM_ARB_GPU_STOPPED);
			break;
		default:
			break;
		}
	}

	return panthor_aw_state_wait(aw, PANTHOR_AW_STATE_READY,
				     PANTHOR_AW_STATE_TRANSITION_TIMEOUT_MS);
}

int panthor_aw_init(struct panthor_device *ptdev)
{
	struct panthor_aw *aw;
	int irq;
	int ret;

	if (!panthor_hw_has_gpu_discover(ptdev))
		return 0;

	aw = drmm_kzalloc(&ptdev->base, sizeof(*aw), GFP_KERNEL);
	if (!aw)
		return -ENOMEM;

	aw->wq = drmm_alloc_ordered_workqueue(&ptdev->base, "panthor-aw-wq", 0);
	if (IS_ERR(aw->wq))
		return PTR_ERR(aw->wq);

	aw->ptdev = ptdev;
	aw->iomem = ptdev->iomem;

	INIT_WORK(&aw->msg_retry_work, panthor_aw_msg_retry_work);
	INIT_WORK(&aw->post_yield_work, panthor_aw_post_yield_work);

	init_waitqueue_head(&aw->waitqueue);
	spin_lock_init(&aw->lock);
	atomic_set(&aw->state, PANTHOR_AW_STATE_INIT);

	panthor_am_msg_init(&aw->msg, aw->iomem + WINDOW_MESSAGE_BASE);

	ptdev->aw = aw;

	irq = platform_get_irq_byname(to_platform_device(ptdev->base.dev), "gpu");
	if (irq < 0)
		return irq;

	ret = panthor_request_aw_irq(ptdev, &aw->irq, irq, aw->iomem + WINDOW_INT_BASE);
	if (ret)
		return ret;

	panthor_irq_enable_events(&aw->irq, WINDOW_IRQ_MASK);
	panthor_aw_irq_resume(&aw->irq);

	ret = panthor_aw_request(aw);
	if (ret)
		panthor_aw_unplug(ptdev);

	return ret;
}

void panthor_aw_cancel(struct panthor_device *ptdev)
{
	struct panthor_aw *aw = ptdev->aw;

	if (!aw)
		return;

	disable_work_sync(&aw->post_yield_work);
}

void panthor_aw_unplug(struct panthor_device *ptdev)
{
	struct panthor_aw *aw = ptdev->aw;

	if (!aw)
		return;

	if (!IS_ENABLED(CONFIG_PM) || pm_runtime_active(ptdev->base.dev)) {
		__panthor_aw_suspend(aw);
		panthor_aw_irq_suspend(&aw->irq);
	}

	disable_work_sync(&aw->msg_retry_work);
	panthor_aw_cancel(ptdev);
}

int panthor_aw_resume(struct panthor_device *ptdev)
{
	struct panthor_aw *aw = ptdev->aw;
	int ret;

	/* resume hw components directly if AW is not supported */
	if (!aw)
		return panthor_device_resume_hw_components(ptdev);

	panthor_aw_irq_resume(&aw->irq);
	if (atomic_read(&ptdev->pm.state) == PANTHOR_DEVICE_PM_STATE_RESUMING)
		enable_and_queue_work(aw->wq, &aw->msg_retry_work);

again:
	ret = panthor_aw_request(aw);
	if (ret)
		goto err_out;

	ret = panthor_device_resume_hw_components(ptdev);
	if (ret) {
		/* Yield GPU access if HW components failed to resume */
		__panthor_aw_suspend(aw);
		goto err_out;
	}

	switch (atomic_read(&aw->state)) {
	case PANTHOR_AW_STATE_SUSPEND_PENDING:
		/*
		 * WINDOW_CLOSED won the race. Suspend components before the
		 * caller can disable clocks. post_yield_work will transition
		 * state to READY after this PM transition completes.
		 */
		panthor_device_suspend_hw_components(ptdev);
		ret = -EAGAIN;
		break;
	case PANTHOR_AW_STATE_GPU_GRANTED:
		return 0;
	default:
		goto again;
	}

err_out:
	if (atomic_read(&ptdev->pm.state) == PANTHOR_DEVICE_PM_STATE_RESUMING) {
		panthor_aw_irq_suspend(&aw->irq);
		disable_work_sync(&aw->msg_retry_work);
	}

	return ret;
}

int panthor_aw_suspend(struct panthor_device *ptdev)
{
	struct panthor_aw *aw = ptdev->aw;
	int ret = 0;

	/* suspend hw components directly if AW is not supported */
	if (!aw)
		return panthor_device_suspend_hw_components(ptdev);

	ret = panthor_device_suspend_hw_components(ptdev);
	if (ret)
		goto out_irq_suspend;

	ret = __panthor_aw_suspend(aw);

out_irq_suspend:
	panthor_aw_irq_suspend(&aw->irq);
	disable_work_sync(&aw->msg_retry_work);
	return ret;
}

int panthor_aw_wait_transition_complete(struct panthor_device *ptdev)
{
	/*
	 * This is only called from panthor_device_resume_and_get. If the error
	 * condition with which this is called changes in the future, the return
	 * value needs reconsidering.
	 */
	if (!ptdev->aw)
		return -EAGAIN;

	return panthor_aw_state_wait_transition(
		ptdev->aw, PANTHOR_AW_STATE_TRANSITION_TIMEOUT_MS);
}

int panthor_aw_ensure_gpu_access(struct panthor_device *ptdev)
{
	int ret;

	if (!ptdev->aw)
		return 0;

again:
	ret = panthor_aw_resume(ptdev);
	if (ret != -EAGAIN)
		return ret;

	ret = panthor_aw_state_wait_transition(
		ptdev->aw, PANTHOR_AW_STATE_TRANSITION_TIMEOUT_MS);
	if (ret)
		return ret;

	goto again;
}

bool panthor_aw_has_gpu_access(struct panthor_device *ptdev)
{
	if (!ptdev->aw)
		return true;

	switch (atomic_read(&ptdev->aw->state)) {
	case PANTHOR_AW_STATE_GPU_GRANTED:
		return true;
	case PANTHOR_AW_STATE_RESET_ACTIVE:
		return panthor_aw_is_open(ptdev->aw);
	default:
		break;
	}

	return false;
}

int panthor_aw_pre_reset(struct panthor_device *ptdev)
{
	struct panthor_aw *aw = ptdev->aw;

	if (!aw)
		return 0;

	guard(spinlock_irqsave)(&aw->lock);

	if (!panthor_aw_state_try_set(ptdev->aw, PANTHOR_AW_STATE_GPU_GRANTED,
				      PANTHOR_AW_STATE_RESET_ACTIVE))
		return -EAGAIN;

	return 0;
}

void panthor_aw_post_reset(struct panthor_device *ptdev)
{
	struct panthor_aw *aw = ptdev->aw;

	if (!aw)
		return;

	guard(spinlock_irqsave)(&aw->lock);

	panthor_aw_state_try_set(aw, PANTHOR_AW_STATE_RESET_ACTIVE,
				 PANTHOR_AW_STATE_GPU_GRANTED);

	if (!panthor_aw_is_open(aw))
		panthor_aw_schedule_post_yield_work(aw);
}
