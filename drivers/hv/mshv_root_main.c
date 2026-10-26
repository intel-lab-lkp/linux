// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2024, Microsoft Corporation.
 *
 * The main part of the mshv_root module, providing APIs to create
 * and manage guest partitions.
 *
 * Authors: Microsoft Linux virtualization team
 */

#include <linux/entry-virt.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/slab.h>
#include <linux/file.h>
#include <linux/anon_inodes.h>
#include <linux/mm.h>
#include <linux/io.h>
#include <linux/cpuhotplug.h>
#include <linux/random.h>
#include <linux/sched/signal.h>
#include <linux/sort.h>
#include <asm/mshyperv.h>
#include <linux/hyperv.h>
#include <linux/notifier.h>
#include <linux/reboot.h>
#include <linux/kexec.h>
#include <linux/page-flags.h>
#include <linux/crash_dump.h>
#include <linux/panic_notifier.h>
#include <linux/vmalloc.h>
#include <linux/rseq.h>

#include "mshv_eventfd.h"
#include "mshv.h"
#include "mshv_root.h"

MODULE_AUTHOR("Microsoft");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Microsoft Hyper-V root partition VMM interface /dev/mshv");

/* HV_THREAD_COUNTER */
#if defined(CONFIG_X86_64)
#define HV_VP_COUNTER_ROOT_DISPATCH_THREAD_BLOCKED 202
#elif defined(CONFIG_ARM64)
#define HV_VP_COUNTER_ROOT_DISPATCH_THREAD_BLOCKED 95
#endif

struct mshv_root mshv_root;

enum hv_scheduler_type hv_scheduler_type;

/* Once we implement the fast extended hypercall ABI they can go away. */
static void * __percpu *root_scheduler_input;
static void * __percpu *root_scheduler_output;

static long mshv_dev_ioctl(struct file *filp, unsigned int ioctl, unsigned long arg);
static int mshv_dev_open(struct inode *inode, struct file *filp);
static int mshv_dev_release(struct inode *inode, struct file *filp);
static int mshv_vp_release(struct inode *inode, struct file *filp);
static long mshv_vp_ioctl(struct file *filp, unsigned int ioctl, unsigned long arg);
static int mshv_partition_release(struct inode *inode, struct file *filp);
static long mshv_partition_ioctl(struct file *filp, unsigned int ioctl, unsigned long arg);
static int mshv_vp_mmap(struct file *file, struct vm_area_struct *vma);
static vm_fault_t mshv_vp_fault(struct vm_fault *vmf);
static int mshv_init_async_handler(struct mshv_partition *partition);
static void mshv_async_hvcall_handler(void *data, u64 *status);
static void mshv_quarantine_partition(struct mshv_partition *partition);

static const union hv_input_vtl input_vtl_zero;
static const union hv_input_vtl input_vtl_normal = {
	.target_vtl = HV_NORMAL_VTL,
	.use_target_vtl = 1,
};

static const struct vm_operations_struct mshv_vp_vm_ops = {
	.fault = mshv_vp_fault,
};

static const struct file_operations mshv_vp_fops = {
	.owner = THIS_MODULE,
	.release = mshv_vp_release,
	.unlocked_ioctl = mshv_vp_ioctl,
	.llseek = noop_llseek,
	.mmap = mshv_vp_mmap,
};

static const struct file_operations mshv_partition_fops = {
	.owner = THIS_MODULE,
	.release = mshv_partition_release,
	.unlocked_ioctl = mshv_partition_ioctl,
	.llseek = noop_llseek,
};

static const struct file_operations mshv_dev_fops = {
	.owner = THIS_MODULE,
	.open = mshv_dev_open,
	.release = mshv_dev_release,
	.unlocked_ioctl = mshv_dev_ioctl,
	.llseek = noop_llseek,
};

static bool mshv_ready;

static struct miscdevice mshv_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mshv",
	.fops = &mshv_dev_fops,
	.mode = 0600,
};

/*
 * Only allow hypercalls that have a u64 partition id as the first member of
 * the input structure.
 * These are sorted by value.
 */
static u16 mshv_passthru_hvcalls[] = {
	HVCALL_GET_PARTITION_PROPERTY,
	HVCALL_GET_PARTITION_PROPERTY_EX,
	HVCALL_SET_PARTITION_PROPERTY,
	HVCALL_INSTALL_INTERCEPT,
	HVCALL_GET_VP_REGISTERS,
	HVCALL_SET_VP_REGISTERS,
	HVCALL_TRANSLATE_VIRTUAL_ADDRESS,
	HVCALL_CLEAR_VIRTUAL_INTERRUPT,
	HVCALL_REGISTER_INTERCEPT_RESULT,
	HVCALL_ASSERT_VIRTUAL_INTERRUPT,
	HVCALL_GET_GPA_PAGES_ACCESS_STATES,
	HVCALL_SIGNAL_EVENT_DIRECT,
	HVCALL_POST_MESSAGE_DIRECT,
	HVCALL_GET_VP_CPUID_VALUES,
};

/*
 * Only allow hypercalls that are safe to be called by the VMM with the host
 * partition as target (i.e. HV_PARTITION_ID_SELF). Carefully audit that a
 * hypercall cannot be misused by the VMM before adding it to this list.
 */
static u16 mshv_self_passthru_hvcalls[] = {
	HVCALL_GET_PARTITION_PROPERTY,
	HVCALL_GET_PARTITION_PROPERTY_EX,
};

static bool mshv_hvcall_is_async(u16 code)
{
	switch (code) {
	case HVCALL_SET_PARTITION_PROPERTY:
		return true;
	default:
		break;
	}
	return false;
}

static bool mshv_passthru_hvcall_allowed(u16 code, u64 pt_id)
{
	int i;
	int n = ARRAY_SIZE(mshv_passthru_hvcalls);
	u16 *allowed_hvcalls = mshv_passthru_hvcalls;

	if (pt_id == HV_PARTITION_ID_SELF) {
		n = ARRAY_SIZE(mshv_self_passthru_hvcalls);
		allowed_hvcalls = mshv_self_passthru_hvcalls;
	}

	for (i = 0; i < n; ++i)
		if (allowed_hvcalls[i] == code)
			return true;

	return false;
}

static int mshv_ioctl_passthru_hvcall(struct mshv_partition *partition,
				      bool partition_locked,
				      void __user *user_args)
{
	u64 status;
	int ret = 0;
	bool is_async;
	struct mshv_root_hvcall args;
	struct page *page;
	unsigned int pages_order;
	void *input_pg = NULL;
	void *output_pg = NULL;
	u16 reps_completed;
	u64 pt_id = partition ? partition->pt_id : HV_PARTITION_ID_SELF;

	if (copy_from_user(&args, user_args, sizeof(args)))
		return -EFAULT;

	if (args.status || !args.in_ptr || args.in_sz < sizeof(u64) ||
	    mshv_field_nonzero(args, rsvd) || args.in_sz > HV_HYP_PAGE_SIZE)
		return -EINVAL;

	if (args.out_ptr && (!args.out_sz || args.out_sz > HV_HYP_PAGE_SIZE))
		return -EINVAL;

	if (!mshv_passthru_hvcall_allowed(args.code, pt_id))
		return -EINVAL;

	is_async = mshv_hvcall_is_async(args.code);
	if (is_async) {
		/* async hypercalls can only be called from partition fd */
		if (!partition || !partition_locked)
			return -EINVAL;
		ret = mshv_init_async_handler(partition);
		if (ret)
			return ret;
	}

	pages_order = args.out_ptr ? 1 : 0;
	page = alloc_pages(GFP_KERNEL, pages_order);
	if (!page)
		return -ENOMEM;
	input_pg = page_address(page);

	if (args.out_ptr)
		output_pg = (char *)input_pg + PAGE_SIZE;
	else
		output_pg = NULL;

	if (copy_from_user(input_pg, (void __user *)args.in_ptr,
			   args.in_sz)) {
		ret = -EFAULT;
		goto free_pages_out;
	}

	/*
	 * NOTE: This only works because all the allowed hypercalls' input
	 * structs begin with a u64 partition_id field.
	 */
	*(u64 *)input_pg = pt_id;

	reps_completed = 0;
	do {
		if (args.reps) {
			status = hv_do_rep_hypercall_ex(args.code, args.reps,
							0, reps_completed,
							input_pg, output_pg);
			reps_completed = hv_repcomp(status);
		} else {
			status = hv_do_hypercall(args.code, input_pg, output_pg);
		}

		if (hv_result(status) == HV_STATUS_CALL_PENDING) {
			if (is_async) {
				mshv_async_hvcall_handler(partition, &status);
			} else { /* Paranoia check. This shouldn't happen! */
				ret = -EBADFD;
				goto free_pages_out;
			}
		}

		if (hv_result_success(status))
			break;

		if (!hv_result_needs_memory(status))
			ret = hv_result_to_errno(status);
		else
			ret = hv_deposit_memory(pt_id, status);
	} while (!ret);

	args.status = hv_result(status);
	args.reps = reps_completed;
	if (copy_to_user(user_args, &args, sizeof(args)))
		ret = -EFAULT;

	if (!ret && output_pg &&
	    copy_to_user((void __user *)args.out_ptr, output_pg, args.out_sz))
		ret = -EFAULT;

free_pages_out:
	free_pages((unsigned long)input_pg, pages_order);

	return ret;
}

static inline bool is_ghcb_mapping_available(void)
{
#if IS_ENABLED(CONFIG_X86_64)
	return ms_hyperv.ext_features & HV_VP_GHCB_ROOT_MAPPING_AVAILABLE;
#else
	return 0;
#endif
}

static int mshv_get_vp_registers(u32 vp_index, u64 partition_id, u16 count,
				 struct hv_register_assoc *registers)
{
	return hv_call_get_vp_registers(vp_index, partition_id,
					count, input_vtl_zero, registers);
}

static int mshv_set_vp_registers(u32 vp_index, u64 partition_id, u16 count,
				 struct hv_register_assoc *registers)
{
	return hv_call_set_vp_registers(vp_index, partition_id,
					count, input_vtl_zero, registers);
}

/*
 * Explicit guest vCPU suspend is asynchronous by nature (as it is requested by
 * dom0 vCPU for guest vCPU) and thus it can race with "intercept" suspend,
 * done by the hypervisor.
 * "Intercept" suspend leads to asynchronous message delivery to dom0 which
 * should be awaited to keep the VP loop consistent (i.e. no message pending
 * upon VP resume).
 * VP intercept suspend can't be done when the VP is explicitly suspended
 * already, and thus can be only two possible race scenarios:
 *   1. implicit suspend bit set -> explicit suspend bit set -> message sent
 *   2. implicit suspend bit set -> message sent -> explicit suspend bit set
 * Checking for implicit suspend bit set after explicit suspend request has
 * succeeded in either case allows us to reliably identify, if there is a
 * message to receive and deliver to VMM.
 */
static int
mshv_suspend_vp(const struct mshv_vp *vp, bool *message_in_flight)
{
	struct hv_register_assoc explicit_suspend = {
		.name = HV_REGISTER_EXPLICIT_SUSPEND
	};
	struct hv_register_assoc intercept_suspend = {
		.name = HV_REGISTER_INTERCEPT_SUSPEND
	};
	union hv_explicit_suspend_register *es =
		&explicit_suspend.value.explicit_suspend;
	union hv_intercept_suspend_register *is =
		&intercept_suspend.value.intercept_suspend;
	int ret;

	es->suspended = 1;

	ret = mshv_set_vp_registers(vp->vp_index, vp->vp_partition->pt_id,
				    1, &explicit_suspend);
	if (ret) {
		vp_err(vp, "Failed to explicitly suspend vCPU\n");
		return ret;
	}

	ret = mshv_get_vp_registers(vp->vp_index, vp->vp_partition->pt_id,
				    1, &intercept_suspend);
	if (ret) {
		vp_err(vp, "Failed to get intercept suspend state\n");
		return ret;
	}

	*message_in_flight = is->suspended;

	return 0;
}

/*
 * This function is used when VPs are scheduled by the hypervisor's
 * scheduler.
 *
 * Caller has to make sure the registers contain cleared
 * HV_REGISTER_INTERCEPT_SUSPEND and HV_REGISTER_EXPLICIT_SUSPEND registers
 * exactly in this order (the hypervisor clears them sequentially) to avoid
 * potential invalid clearing a newly arrived HV_REGISTER_INTERCEPT_SUSPEND
 * after VP is released from HV_REGISTER_EXPLICIT_SUSPEND in case of the
 * opposite order.
 */
static long mshv_run_vp_with_hyp_scheduler(struct mshv_vp *vp)
{
	long ret;
	struct hv_register_assoc suspend_regs[2] = {
			{ .name = HV_REGISTER_INTERCEPT_SUSPEND },
			{ .name = HV_REGISTER_EXPLICIT_SUSPEND }
	};
	size_t count = ARRAY_SIZE(suspend_regs);

	/* Resume VP execution */
	ret = mshv_set_vp_registers(vp->vp_index, vp->vp_partition->pt_id,
				    count, suspend_regs);
	if (ret) {
		vp_err(vp, "Failed to resume vp execution. %lx\n", ret);
		return ret;
	}

	ret = wait_event_interruptible(vp->run.vp_suspend_queue,
				       vp->run.kicked_by_hv == 1);
	if (ret) {
		bool message_in_flight;

		/*
		 * Otherwise the waiting was interrupted by a signal: suspend
		 * the vCPU explicitly and copy message in flight (if any).
		 */
		ret = mshv_suspend_vp(vp, &message_in_flight);
		if (ret)
			return ret;

		/* Return if no message in flight */
		if (!message_in_flight)
			return -EINTR;

		/* Wait for the message in flight. */
		wait_event(vp->run.vp_suspend_queue, vp->run.kicked_by_hv == 1);
	}

	/*
	 * Reset the flag to make the wait_event call above work
	 * next time.
	 */
	vp->run.kicked_by_hv = 0;

	return 0;
}

static int
mshv_vp_dispatch(struct mshv_vp *vp, u32 flags,
		 struct hv_output_dispatch_vp *res)
{
	struct hv_input_dispatch_vp *input;
	struct hv_output_dispatch_vp *output;
	u64 status;

	preempt_disable();
	input = *this_cpu_ptr(root_scheduler_input);
	output = *this_cpu_ptr(root_scheduler_output);

	memset(input, 0, sizeof(*input));
	memset(output, 0, sizeof(*output));

	input->partition_id = vp->vp_partition->pt_id;
	input->vp_index = vp->vp_index;
	input->time_slice = 0; /* Run forever until something happens */
	input->spec_ctrl = 0; /* TODO: set sensible flags */
	input->flags = flags;

	vp->run.flags.root_sched_dispatched = 1;
	status = hv_do_hypercall(HVCALL_DISPATCH_VP, input, output);
	vp->run.flags.root_sched_dispatched = 0;

	trace_mshv_hvcall_dispatch_vp(vp->vp_partition->pt_id,
				      vp->vp_index, flags,
				      output->dispatch_state,
				      output->dispatch_event,
#if defined(CONFIG_X86_64)
				      vp->vp_register_page->interrupt_vectors.as_uint64,
#else
				      0,
#endif
				      status);

	*res = *output;
	preempt_enable();

	if (!hv_result_success(status))
		vp_err(vp, "%s: status %s\n", __func__,
		       hv_result_to_string(status));

	return hv_result_to_errno(status);
}

static int
mshv_vp_clear_explicit_suspend(struct mshv_vp *vp)
{
	struct hv_register_assoc explicit_suspend = {
		.name = HV_REGISTER_EXPLICIT_SUSPEND,
		.value.explicit_suspend.suspended = 0,
	};
	int ret;

	ret = mshv_set_vp_registers(vp->vp_index, vp->vp_partition->pt_id,
				    1, &explicit_suspend);

	trace_mshv_vp_clear_explicit_suspend(vp->vp_partition->pt_id,
					     vp->vp_index, ret);

	if (ret)
		vp_err(vp, "Failed to unsuspend\n");

	return ret;
}

#if IS_ENABLED(CONFIG_X86_64)
static u64 mshv_vp_interrupt_pending(struct mshv_vp *vp)
{
	if (!vp->vp_register_page)
		return 0;
	return vp->vp_register_page->interrupt_vectors.as_uint64;
}
#else
static u64 mshv_vp_interrupt_pending(struct mshv_vp *vp)
{
	return 0;
}
#endif

static bool mshv_vp_dispatch_thread_blocked(struct mshv_vp *vp)
{
	struct hv_stats_page **stats = vp->vp_stats_pages;
	u64 *self_vp_cntrs = stats[HV_STATS_AREA_SELF]->data;
	u64 *parent_vp_cntrs = stats[HV_STATS_AREA_PARENT]->data;

	return parent_vp_cntrs[HV_VP_COUNTER_ROOT_DISPATCH_THREAD_BLOCKED] ||
	       self_vp_cntrs[HV_VP_COUNTER_ROOT_DISPATCH_THREAD_BLOCKED];
}

static int
mshv_vp_wait_for_hv_kick(struct mshv_vp *vp)
{
	int ret;

	ret = wait_event_interruptible(vp->run.vp_suspend_queue,
				       (vp->run.kicked_by_hv == 1 &&
					!mshv_vp_dispatch_thread_blocked(vp)) ||
				       mshv_vp_interrupt_pending(vp));
	if (ret)
		return -EINTR;

	trace_mshv_vp_wait_for_hv_kick(vp->vp_partition->pt_id,
				       vp->vp_index,
				       vp->run.kicked_by_hv,
				       mshv_vp_dispatch_thread_blocked(vp),
				       mshv_vp_interrupt_pending(vp));

	vp->run.flags.root_sched_blocked = 0;
	vp->run.kicked_by_hv = 0;

	return 0;
}

/* Must be called with interrupts enabled */
static long mshv_run_vp_with_root_scheduler(struct mshv_vp *vp)
{
	long ret;

	if (vp->run.flags.root_sched_blocked) {
		/*
		 * Dispatch state of this VP is blocked. Need to wait
		 * for the hypervisor to clear the blocked state before
		 * dispatching it.
		 */
		ret = mshv_vp_wait_for_hv_kick(vp);
		if (ret)
			return ret;
	}

	do {
		u32 flags = 0;
		struct hv_output_dispatch_vp output;

		if (__xfer_to_guest_mode_work_pending()) {
			ret = xfer_to_guest_mode_handle_work();

			trace_mshv_xfer_to_guest_mode_work(vp->vp_partition->pt_id,
							   vp->vp_index,
							   read_thread_flags(),
							   ret);

			if (ret)
				break;
		}

		if (vp->run.flags.intercept_suspend)
			flags |= HV_DISPATCH_VP_FLAG_CLEAR_INTERCEPT_SUSPEND;

		if (mshv_vp_interrupt_pending(vp))
			flags |= HV_DISPATCH_VP_FLAG_SCAN_INTERRUPT_INJECTION;

		ret = mshv_vp_dispatch(vp, flags, &output);
		if (ret)
			break;

		vp->run.flags.intercept_suspend = 0;

		if (output.dispatch_state == HV_VP_DISPATCH_STATE_BLOCKED) {
			if (output.dispatch_event ==
						HV_VP_DISPATCH_EVENT_SUSPEND) {
				/*
				 * TODO: remove the warning once VP canceling
				 *	 is supported
				 */
				WARN_ONCE(atomic64_read(&vp->run.vp_signaled_count),
					  "%s: vp#%d: unexpected explicit suspend\n",
					  __func__, vp->vp_index);
				/*
				 * Need to clear explicit suspend before
				 * dispatching.
				 * Explicit suspend is either:
				 * - set right after the first VP dispatch or
				 * - set explicitly via hypercall
				 * Since the latter case is not yet supported,
				 * simply clear it here.
				 */
				ret = mshv_vp_clear_explicit_suspend(vp);
				if (ret)
					break;

				ret = mshv_vp_wait_for_hv_kick(vp);
				if (ret)
					break;
			} else {
				vp->run.flags.root_sched_blocked = 1;
				ret = mshv_vp_wait_for_hv_kick(vp);
				if (ret)
					break;
			}
		} else {
			/* HV_VP_DISPATCH_STATE_READY */
			if (output.dispatch_event ==
						HV_VP_DISPATCH_EVENT_INTERCEPT)
				vp->run.flags.intercept_suspend = 1;
		}
	} while (!vp->run.flags.intercept_suspend);

	rseq_virt_userspace_exit();

	return ret;
}

static_assert(sizeof(struct hv_message) <= MSHV_RUN_VP_BUF_SZ,
	      "sizeof(struct hv_message) must not exceed MSHV_RUN_VP_BUF_SZ");

static struct mshv_mem_region *
mshv_partition_region_by_gfn(struct mshv_partition *partition, u64 gfn)
{
	struct mshv_mem_region *region;

	hlist_for_each_entry(region, &partition->pt_mem_regions, hnode) {
		if (gfn >= region->start_gfn &&
		    gfn < region->start_gfn + region->nr_pages)
			return region;
	}

	return NULL;
}

static struct mshv_mem_region *
mshv_partition_region_by_gfn_get(struct mshv_partition *p, u64 gfn)
{
	struct mshv_mem_region *region;

	spin_lock(&p->pt_mem_regions_lock);
	region = mshv_partition_region_by_gfn(p, gfn);
	if (!region || !mshv_region_get(region)) {
		spin_unlock(&p->pt_mem_regions_lock);
		return NULL;
	}
	spin_unlock(&p->pt_mem_regions_lock);

	return region;
}

#ifdef HV_SUPPORTS_SEV_SNP_GUESTS
static int
mshv_gpfns_to_host_pages(struct mshv_partition *partition, const u64 *gpfns,
			 u64 page_count,
			 struct mshv_host_access_page *host_pages)
{
	struct mshv_mem_region *region;
	u64 i;
	int ret = 0;

	for (i = 0; i < page_count; i++) {
		u64 offset;

		region = mshv_partition_region_by_gfn_get(partition, gpfns[i]);
		if (!region) {
			pt_err_ratelimited(partition,
					   "Failed to find region for GFN %#llx\n",
					   gpfns[i]);
			ret = -ERANGE;
			goto put_pages;
		}

		offset = gpfns[i] - region->start_gfn;
		mutex_lock(&region->mreg_mutex);
		if (region->mreg_type != MSHV_REGION_TYPE_MEM_PINNED ||
		    !region->host_access_read || offset >= region->nr_pages ||
		    !region->mreg_pages[offset]) {
			ret = -EFAULT;
			mutex_unlock(&region->mreg_mutex);
			mshv_region_put(region);
			goto put_pages;
		}

		host_pages[i].page = region->mreg_pages[offset];
		host_pages[i].region = region;
		host_pages[i].index = offset;
		mutex_unlock(&region->mreg_mutex);
		mshv_user_loop_cond_resched(i + 1);
	}
	return 0;

put_pages:
	while (i) {
		i--;
		mshv_region_put(host_pages[i].region);
		mshv_user_loop_cond_resched(page_count - i);
	}
	return ret;
}

static void mshv_host_pages_put(struct mshv_host_access_page *host_pages,
				u64 page_count)
{
	u64 i;

	for (i = 0; i < page_count; i++) {
		mshv_region_put(host_pages[i].region);
		mshv_user_loop_cond_resched(i + 1);
	}
}

static u8 mshv_host_page_state(const struct mshv_host_access_page *host_page)
{
	return mshv_region_host_access_get(host_page->region, host_page->index);
}

#endif

/**
 * mshv_handle_gpa_intercept - Handle GPA (Guest Physical Address) intercepts.
 * @vp: Pointer to the virtual processor structure.
 *
 * This function processes GPA intercepts by identifying the memory region
 * corresponding to the intercepted GPA, aligning the page offset, and
 * mapping the required pages. It ensures that the region is valid and
 * handles faults efficiently by mapping multiple pages at once.
 *
 * Return: true if the intercept was handled successfully, false otherwise.
 */
static bool mshv_handle_gpa_intercept(struct mshv_vp *vp)
{
	struct mshv_partition *p = vp->vp_partition;
	struct mshv_mem_region *region;
	bool ret = false;
	u64 gfn;
#if defined(CONFIG_X86_64)
	struct hv_x64_memory_intercept_message *msg =
		(struct hv_x64_memory_intercept_message *)
		vp->vp_intercept_msg_page->u.payload;
#elif defined(CONFIG_ARM64)
	struct hv_arm64_memory_intercept_message *msg =
		(struct hv_arm64_memory_intercept_message *)
		vp->vp_intercept_msg_page->u.payload;
#endif
	enum hv_intercept_access_type access_type =
		msg->header.intercept_access_type;

	gfn = HVPFN_DOWN(msg->guest_physical_address);

	region = mshv_partition_region_by_gfn_get(p, gfn);
	if (!region)
		goto out;

	if (access_type == HV_INTERCEPT_ACCESS_WRITE &&
	    !(region->hv_map_flags & HV_MAP_GPA_WRITABLE))
		goto put_region;

	if (access_type == HV_INTERCEPT_ACCESS_EXECUTE &&
	    !(region->hv_map_flags & HV_MAP_GPA_EXECUTABLE))
		goto put_region;

	/* Only movable memory ranges are supported for GPA intercepts */
	if (region->mreg_type == MSHV_REGION_TYPE_MEM_MOVABLE)
		ret = mshv_region_handle_gfn_fault(region, gfn);

put_region:
	mshv_region_put(region);
out:
	trace_mshv_handle_gpa_intercept(p->pt_id, vp->vp_index, gfn,
					access_type, ret);
	return ret;
}

static bool mshv_vp_handle_intercept(struct mshv_vp *vp)
{
	switch (vp->vp_intercept_msg_page->header.message_type) {
	case HVMSG_GPA_INTERCEPT:
		return mshv_handle_gpa_intercept(vp);
	}
	return false;
}

static long mshv_vp_ioctl_run_vp(struct mshv_vp *vp, void __user *ret_msg)
{
	long rc;

	trace_mshv_run_vp_entry(vp->vp_partition->pt_id, vp->vp_index);

	do {
		if (hv_scheduler_type == HV_SCHEDULER_TYPE_ROOT)
			rc = mshv_run_vp_with_root_scheduler(vp);
		else
			rc = mshv_run_vp_with_hyp_scheduler(vp);
	} while (rc == 0 && mshv_vp_handle_intercept(vp));

	trace_mshv_run_vp_exit(vp->vp_partition->pt_id, vp->vp_index,
			       vp->vp_intercept_msg_page->header.message_type,
			       rc);

	if (rc)
		return rc;

	if (copy_to_user(ret_msg, vp->vp_intercept_msg_page,
			 sizeof(struct hv_message)))
		rc = -EFAULT;

	return rc;
}

static int
mshv_vp_ioctl_get_set_state_pfn(struct mshv_vp *vp,
				struct hv_vp_state_data state_data,
				unsigned long user_pfn, size_t page_count,
				bool is_set)
{
	int completed, ret = 0;
	unsigned long check;
	struct page **pages;

	if (page_count > INT_MAX)
		return -EINVAL;
	/*
	 * Check the arithmetic for wraparound/overflow.
	 * The last page address in the buffer is:
	 * (user_pfn + (page_count - 1)) * PAGE_SIZE
	 */
	if (check_add_overflow(user_pfn, (page_count - 1), &check))
		return -EOVERFLOW;
	if (check_mul_overflow(check, PAGE_SIZE, &check))
		return -EOVERFLOW;

	/* Pin user pages so hypervisor can copy directly to them */
	pages = kzalloc_objs(struct page *, page_count);
	if (!pages)
		return -ENOMEM;

	for (completed = 0; completed < page_count; completed += ret) {
		unsigned long user_addr = (user_pfn + completed) * PAGE_SIZE;
		int remaining = page_count - completed;

		ret = pin_user_pages_fast(user_addr, remaining, FOLL_WRITE,
					  &pages[completed]);
		if (ret < 0) {
			vp_err(vp, "%s: Failed to pin user pages error %i\n",
			       __func__, ret);
			goto unpin_pages;
		}
	}

	if (is_set)
		ret = hv_call_set_vp_state(vp->vp_index,
					   vp->vp_partition->pt_id,
					   state_data, page_count, pages,
					   0, NULL);
	else
		ret = hv_call_get_vp_state(vp->vp_index,
					   vp->vp_partition->pt_id,
					   state_data, page_count, pages,
					   NULL);

unpin_pages:
	unpin_user_pages(pages, completed);
	kfree(pages);
	return ret;
}

static long
mshv_vp_ioctl_get_set_state(struct mshv_vp *vp,
			    struct mshv_get_set_vp_state __user *user_args,
			    bool is_set)
{
	struct mshv_get_set_vp_state args;
	long ret = 0;
	union hv_output_get_vp_state vp_state;
	u32 data_sz;
	struct hv_vp_state_data state_data = {};

	if (copy_from_user(&args, user_args, sizeof(args)))
		return -EFAULT;

	if (args.type >= MSHV_VP_STATE_COUNT || mshv_field_nonzero(args, rsvd) ||
	    !args.buf_sz || !PAGE_ALIGNED(args.buf_sz) ||
	    !PAGE_ALIGNED(args.buf_ptr))
		return -EINVAL;

	if (!access_ok((void __user *)args.buf_ptr, args.buf_sz))
		return -EFAULT;

	switch (args.type) {
	case MSHV_VP_STATE_LAPIC:
		state_data.type = HV_GET_SET_VP_STATE_LAPIC_STATE;
		data_sz = HV_HYP_PAGE_SIZE;
		break;
	case MSHV_VP_STATE_XSAVE:
	{
		u64 data_sz_64;

		ret = hv_call_get_partition_property(vp->vp_partition->pt_id,
						     HV_PARTITION_PROPERTY_XSAVE_STATES,
						     &state_data.xsave.states.as_uint64);
		if (ret)
			return ret;

		ret = hv_call_get_partition_property(vp->vp_partition->pt_id,
						     HV_PARTITION_PROPERTY_MAX_XSAVE_DATA_SIZE,
						     &data_sz_64);
		if (ret)
			return ret;

		data_sz = (u32)data_sz_64;
		state_data.xsave.flags = 0;
		/* Always request legacy states */
		state_data.xsave.states.legacy_x87 = 1;
		state_data.xsave.states.legacy_sse = 1;
		state_data.type = HV_GET_SET_VP_STATE_XSAVE;
		break;
	}
	case MSHV_VP_STATE_SIMP:
		state_data.type = HV_GET_SET_VP_STATE_SIM_PAGE;
		data_sz = HV_HYP_PAGE_SIZE;
		break;
	case MSHV_VP_STATE_SIEFP:
		state_data.type = HV_GET_SET_VP_STATE_SIEF_PAGE;
		data_sz = HV_HYP_PAGE_SIZE;
		break;
	case MSHV_VP_STATE_SYNTHETIC_TIMERS:
		state_data.type = HV_GET_SET_VP_STATE_SYNTHETIC_TIMERS;
		data_sz = sizeof(vp_state.synthetic_timers_state);
		break;
	default:
		return -EINVAL;
	}

	if (copy_to_user(&user_args->buf_sz, &data_sz, sizeof(user_args->buf_sz)))
		return -EFAULT;

	if (data_sz > args.buf_sz)
		return -EINVAL;

	/* If the data is transmitted via pfns, delegate to helper */
	if (state_data.type & HV_GET_SET_VP_STATE_TYPE_PFN) {
		unsigned long user_pfn = PFN_DOWN(args.buf_ptr);
		size_t page_count = PFN_DOWN(args.buf_sz);

		return mshv_vp_ioctl_get_set_state_pfn(vp, state_data, user_pfn,
						       page_count, is_set);
	}

	/* Paranoia check - this shouldn't happen! */
	if (data_sz > sizeof(vp_state)) {
		vp_err(vp, "Invalid vp state data size!\n");
		return -EINVAL;
	}

	if (is_set) {
		if (copy_from_user(&vp_state, (__user void *)args.buf_ptr, data_sz))
			return -EFAULT;

		return hv_call_set_vp_state(vp->vp_index,
					    vp->vp_partition->pt_id,
					    state_data, 0, NULL,
					    sizeof(vp_state), (u8 *)&vp_state);
	}

	ret = hv_call_get_vp_state(vp->vp_index, vp->vp_partition->pt_id,
				   state_data, 0, NULL, &vp_state);
	if (ret)
		return ret;

	if (copy_to_user((void __user *)args.buf_ptr, &vp_state, data_sz))
		return -EFAULT;

	return 0;
}

static long
mshv_vp_ioctl(struct file *filp, unsigned int ioctl, unsigned long arg)
{
	struct mshv_vp *vp = filp->private_data;
	long r = -ENOTTY;

	if (mutex_lock_killable(&vp->vp_mutex))
		return -EINTR;

	switch (ioctl) {
	case MSHV_RUN_VP:
		r = mshv_vp_ioctl_run_vp(vp, (void __user *)arg);
		break;
	case MSHV_GET_VP_STATE:
		r = mshv_vp_ioctl_get_set_state(vp, (void __user *)arg, false);
		break;
	case MSHV_SET_VP_STATE:
		r = mshv_vp_ioctl_get_set_state(vp, (void __user *)arg, true);
		break;
	case MSHV_ROOT_HVCALL:
		r = mshv_ioctl_passthru_hvcall(vp->vp_partition, false,
					       (void __user *)arg);
		break;
	default:
		vp_warn(vp, "Invalid ioctl: %#x\n", ioctl);
		break;
	}
	mutex_unlock(&vp->vp_mutex);

	return r;
}

static vm_fault_t mshv_vp_fault(struct vm_fault *vmf)
{
	struct mshv_vp *vp = vmf->vma->vm_file->private_data;

	switch (vmf->vma->vm_pgoff) {
	case MSHV_VP_MMAP_OFFSET_REGISTERS:
		vmf->page = virt_to_page(vp->vp_register_page);
		break;
	case MSHV_VP_MMAP_OFFSET_INTERCEPT_MESSAGE:
		vmf->page = virt_to_page(vp->vp_intercept_msg_page);
		break;
	case MSHV_VP_MMAP_OFFSET_GHCB:
		vmf->page = virt_to_page(vp->vp_ghcb_page);
		break;
	default:
		return VM_FAULT_SIGBUS;
	}

	get_page(vmf->page);

	return 0;
}

static int mshv_vp_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct mshv_vp *vp = file->private_data;

	switch (vma->vm_pgoff) {
	case MSHV_VP_MMAP_OFFSET_REGISTERS:
		if (!vp->vp_register_page)
			return -ENODEV;
		break;
	case MSHV_VP_MMAP_OFFSET_INTERCEPT_MESSAGE:
		if (!vp->vp_intercept_msg_page)
			return -ENODEV;
		break;
	case MSHV_VP_MMAP_OFFSET_GHCB:
		if (!vp->vp_ghcb_page)
			return -ENODEV;
		break;
	default:
		return -EINVAL;
	}

	vma->vm_ops = &mshv_vp_vm_ops;
	return 0;
}

static int
mshv_vp_release(struct inode *inode, struct file *filp)
{
	struct mshv_vp *vp = filp->private_data;

	trace_mshv_vp_release(vp->vp_partition->pt_id, vp->vp_index);

	/* Rest of VP cleanup happens in destroy_partition() */
	mshv_partition_put(vp->vp_partition);
	return 0;
}

void mshv_vp_stats_unmap(u64 partition_id, u32 vp_index,
			 struct hv_stats_page *stats_pages[])
{
	union hv_stats_object_identity identity = {
		.vp.partition_id = partition_id,
		.vp.vp_index = vp_index,
	};
	int err;

	identity.vp.stats_area_type = HV_STATS_AREA_SELF;
	err = hv_unmap_stats_page(HV_STATS_OBJECT_VP,
				  stats_pages[HV_STATS_AREA_SELF],
				  &identity);
	if (err)
		pr_err("%s: failed to unmap partition %llu vp %u self stats, err: %d\n",
		       __func__, partition_id, vp_index, err);

	if (stats_pages[HV_STATS_AREA_PARENT] != stats_pages[HV_STATS_AREA_SELF]) {
		identity.vp.stats_area_type = HV_STATS_AREA_PARENT;
		err = hv_unmap_stats_page(HV_STATS_OBJECT_VP,
					  stats_pages[HV_STATS_AREA_PARENT],
					  &identity);
		if (err)
			pr_err("%s: failed to unmap partition %llu vp %u parent stats, err: %d\n",
			       __func__, partition_id, vp_index, err);
	}
}

int mshv_vp_stats_map(u64 partition_id, u32 vp_index,
		      struct hv_stats_page *stats_pages[])
{
	union hv_stats_object_identity identity = {
		.vp.partition_id = partition_id,
		.vp.vp_index = vp_index,
	};
	int err;

	identity.vp.stats_area_type = HV_STATS_AREA_SELF;
	err = hv_map_stats_page(HV_STATS_OBJECT_VP, &identity,
				&stats_pages[HV_STATS_AREA_SELF]);
	if (err) {
		pr_err("%s: failed to map partition %llu vp %u self stats, err: %d\n",
		       __func__, partition_id, vp_index, err);
		return err;
	}

	/*
	 * L1VH partition cannot access its vp stats in parent area.
	 */
	if (is_l1vh_parent(partition_id)) {
		stats_pages[HV_STATS_AREA_PARENT] = stats_pages[HV_STATS_AREA_SELF];
	} else {
		identity.vp.stats_area_type = HV_STATS_AREA_PARENT;
		err = hv_map_stats_page(HV_STATS_OBJECT_VP, &identity,
					&stats_pages[HV_STATS_AREA_PARENT]);
		if (err) {
			pr_err("%s: failed to map partition %llu vp %u parent stats, err: %d\n",
			       __func__, partition_id, vp_index, err);
			goto unmap_self;
		}
		if (!stats_pages[HV_STATS_AREA_PARENT])
			stats_pages[HV_STATS_AREA_PARENT] = stats_pages[HV_STATS_AREA_SELF];
	}

	return 0;

unmap_self:
	identity.vp.stats_area_type = HV_STATS_AREA_SELF;
	hv_unmap_stats_page(HV_STATS_OBJECT_VP,
			    stats_pages[HV_STATS_AREA_SELF],
			    &identity);
	return err;
}

static long
mshv_partition_ioctl_create_vp(struct mshv_partition *partition,
			       void __user *arg)
{
	struct mshv_create_vp args;
	struct mshv_vp *vp;
	struct page *intercept_msg_page, *register_page, *ghcb_page;
	struct hv_stats_page *stats_pages[2];
	struct file *file;
	int fd;
	long ret;

	if (copy_from_user(&args, arg, sizeof(args)))
		return -EFAULT;

	if (args.vp_index >= MSHV_MAX_VPS)
		return -EINVAL;

	if (partition->pt_vp_array[args.vp_index])
		return -EEXIST;

	ret = hv_call_create_vp(NUMA_NO_NODE, partition->pt_id, args.vp_index,
				0 /* Only valid for root partition VPs */);
	if (ret)
		return ret;

	ret = hv_map_vp_state_page(partition->pt_id, args.vp_index,
				   HV_VP_STATE_PAGE_INTERCEPT_MESSAGE,
				   input_vtl_zero, &intercept_msg_page);
	if (ret)
		goto destroy_vp;

	if (!mshv_partition_encrypted(partition)) {
		ret = hv_map_vp_state_page(partition->pt_id, args.vp_index,
					   HV_VP_STATE_PAGE_REGISTERS,
					   input_vtl_zero, &register_page);
		if (ret)
			goto unmap_intercept_message_page;
	}

	if (mshv_partition_encrypted(partition) &&
	    is_ghcb_mapping_available()) {
		ret = hv_map_vp_state_page(partition->pt_id, args.vp_index,
					   HV_VP_STATE_PAGE_GHCB,
					   input_vtl_normal, &ghcb_page);
		if (ret)
			goto unmap_register_page;
	}

	ret = mshv_vp_stats_map(partition->pt_id, args.vp_index,
				stats_pages);
	if (ret)
		goto unmap_ghcb_page;

	vp = kzalloc_obj(*vp);
	if (!vp) {
		ret = -ENOMEM;
		goto unmap_stats_pages;
	}

	vp->vp_partition = mshv_partition_get(partition);
	if (!vp->vp_partition) {
		ret = -EBADF;
		goto free_vp;
	}

	mutex_init(&vp->vp_mutex);
	init_waitqueue_head(&vp->run.vp_suspend_queue);
	atomic64_set(&vp->run.vp_signaled_count, 0);

	vp->vp_index = args.vp_index;
	vp->vp_intercept_msg_page = page_to_virt(intercept_msg_page);
	if (!mshv_partition_encrypted(partition))
		vp->vp_register_page = page_to_virt(register_page);

	if (mshv_partition_encrypted(partition) && is_ghcb_mapping_available())
		vp->vp_ghcb_page = page_to_virt(ghcb_page);

	memcpy(vp->vp_stats_pages, stats_pages, sizeof(stats_pages));

	ret = mshv_debugfs_vp_create(vp);
	if (ret)
		goto put_partition;

	fd = get_unused_fd_flags(O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		ret = fd;
		goto remove_debugfs_vp;
	}

	file = anon_inode_getfile("mshv_vp", &mshv_vp_fops, vp,
				  O_RDWR | O_CLOEXEC);
	if (IS_ERR(file)) {
		ret = PTR_ERR(file);
		goto put_unused_vp_fd;
	}

	/* already exclusive with the partition mutex for all ioctls */
	partition->pt_vp_count++;
	/*
	 * Pairs with smp_load_acquire() in mshv_try_assert_irq_fast(), which
	 * can run concurrently from an irqfd waker without holding pt_mutex.
	 * The release ensures the VP's initialising stores are visible to any
	 * reader that observes a non-NULL pointer in pt_vp_array.
	 */
	smp_store_release(&partition->pt_vp_array[args.vp_index], vp);

	/*
	 * fd_install() is the userspace-visibility commit point.  Must be the
	 * last operation that can fail or be observed.
	 */
	fd_install(fd, file);
	ret = fd;

	goto out;

put_unused_vp_fd:
	put_unused_fd(fd);
remove_debugfs_vp:
	mshv_debugfs_vp_remove(vp);
put_partition:
	mshv_partition_put(partition);
free_vp:
	kfree(vp);
unmap_stats_pages:
	mshv_vp_stats_unmap(partition->pt_id, args.vp_index, stats_pages);
unmap_ghcb_page:
	if (mshv_partition_encrypted(partition) && is_ghcb_mapping_available())
		hv_unmap_vp_state_page(partition->pt_id, args.vp_index,
				       HV_VP_STATE_PAGE_GHCB, ghcb_page,
				       input_vtl_normal);
unmap_register_page:
	if (!mshv_partition_encrypted(partition))
		hv_unmap_vp_state_page(partition->pt_id, args.vp_index,
				       HV_VP_STATE_PAGE_REGISTERS,
				       register_page, input_vtl_zero);
unmap_intercept_message_page:
	hv_unmap_vp_state_page(partition->pt_id, args.vp_index,
			       HV_VP_STATE_PAGE_INTERCEPT_MESSAGE,
			       intercept_msg_page, input_vtl_zero);
destroy_vp:
	hv_call_delete_vp(partition->pt_id, args.vp_index);
out:
	trace_mshv_create_vp(partition->pt_id, args.vp_index, ret);
	return ret;
}

static int mshv_init_async_handler(struct mshv_partition *partition)
{
	/* Partition ioctls are serialized by pt_mutex. */
	reinit_completion(&partition->async_hypercall);
	return 0;
}

static void mshv_async_hvcall_handler(void *data, u64 *status)
{
	struct mshv_partition *partition = data;

	wait_for_completion(&partition->async_hypercall);
	pt_dbg(partition, "Async hypercall completed!\n");

	*status = partition->async_hypercall_status;
}

/*
 * NB: caller checks and makes sure mem->size is page aligned
 * Returns: 0 with regionpp updated on success, or -errno
 */
static int mshv_partition_create_region(struct mshv_partition *partition,
					struct mshv_user_mem_region *mem,
					struct mshv_mem_region **regionpp,
					bool is_mmio)
{
	struct mshv_mem_region *rg;
	u64 nr_pages = HVPFN_DOWN(mem->size);

	/* Reject overlapping regions */
	spin_lock(&partition->pt_mem_regions_lock);
	hlist_for_each_entry(rg, &partition->pt_mem_regions, hnode) {
		if (mem->guest_pfn + nr_pages <= rg->start_gfn ||
		    rg->start_gfn + rg->nr_pages <= mem->guest_pfn)
			continue;
		spin_unlock(&partition->pt_mem_regions_lock);
		return -EEXIST;
	}
	spin_unlock(&partition->pt_mem_regions_lock);

	rg = mshv_region_create(mem->guest_pfn, nr_pages,
				mem->userspace_addr, mem->flags);
	if (IS_ERR(rg))
		return PTR_ERR(rg);

	if (is_mmio)
		rg->mreg_type = MSHV_REGION_TYPE_MMIO;
	else if (mshv_partition_encrypted(partition) ||
		 !mshv_region_movable_init(rg))
		rg->mreg_type = MSHV_REGION_TYPE_MEM_PINNED;
	else
		rg->mreg_type = MSHV_REGION_TYPE_MEM_MOVABLE;

	rg->partition = partition;

	*regionpp = rg;

	return 0;
}

/**
 * mshv_prepare_pinned_region - Pin and map memory regions
 * @region: Pointer to the memory region structure
 *
 * This function processes memory regions that are explicitly marked as pinned.
 * Pinned regions are preallocated, mapped upfront, and do not rely on fault-based
 * population. The function ensures the region is properly populated, handles
 * encryption requirements for SNP partitions if applicable, maps the region,
 * and performs necessary sharing or eviction operations based on the mapping
 * result.
 *
 * Return: 0 on success, negative error code on failure.
 */
static int mshv_prepare_pinned_region(struct mshv_mem_region *region)
{
	struct mshv_partition *partition = region->partition;
	int ret;

	ret = mshv_region_pin(region);
	if (ret) {
		pt_err(partition, "Failed to pin memory region: %d\n", ret);
		return ret;
	}

	if (mshv_partition_encrypted(partition)) {
		int recovery_ret;

		ret = mshv_region_host_access_init(region);
		if (ret)
			goto invalidate_region;

		ret = mshv_region_check_duplicate_pfns(region);
		if (ret) {
			if (ret == -EEXIST)
				pt_err_ratelimited(partition,
						   "Duplicate pinned PFN\n");
			else
				pt_err_ratelimited(partition,
						   "Pinned PFN audit failed: %d\n",
						   ret);
			goto invalidate_region;
		}

		ret = mshv_region_unshare(region);
		if (ret) {
			pt_err_ratelimited(partition,
					   "Failed to release host access at GFN %#llx: %d\n",
					   region->start_gfn, ret);
			recovery_ret = mshv_region_share(region);
			if (recovery_ret ||
			    !mshv_region_host_access_is_baseline(region)) {
				pt_err(partition,
				       "Failed to recover exact host access at GFN %#llx: %d; retaining region\n",
				       region->start_gfn, recovery_ret);
				return ret;
			}
			goto invalidate_region;
		}
	}

	ret = mshv_region_map(region);
	if (!ret)
		return 0;

	/* A partial map must be removed before host access is reacquired. */
	if (region->mapping_may_exist) {
		int cleanup_ret = mshv_region_unmap(region);

		if (cleanup_ret || region->mapping_may_exist) {
			pt_err(partition,
			       "Failed to clean up mapping at GFN %#llx after map failure: %d; retaining region\n",
			       region->start_gfn, cleanup_ret);
			return ret;
		}
	}

	if (mshv_partition_encrypted(partition) &&
	    !mshv_region_host_access_is_baseline(region)) {
		int recovery_ret = mshv_region_share(region);

		if (recovery_ret ||
		    !mshv_region_host_access_is_baseline(region)) {
			pt_err(partition,
			       "Failed to recover exact host access after map failure at GFN %#llx: %d; retaining region\n",
			       region->start_gfn, recovery_ret);
			return ret;
		}
	}

invalidate_region:
	kvfree(region->host_access_read);
	region->host_access_read = NULL;
	region->host_access_write = NULL;
	region->host_access_exclusive = NULL;
	region->host_access_uncertain = NULL;
	mshv_region_invalidate(region);
	return ret;
}

/*
 * This maps two things: guest RAM and for pci passthru mmio space.
 *
 * mmio:
 *  - vfio overloads vm_pgoff to store the mmio start pfn/spa.
 *  - Two things need to happen for mapping mmio range:
 *	1. mapped in the uaddr so VMM can access it.
 *	2. mapped in the hwpt (gfn <-> mmio phys addr) so guest can access it.
 *
 *   This function takes care of the second. The first one is managed by vfio,
 *   and hence is taken care of via vfio_pci_mmap_fault().
 */
static long
mshv_map_user_memory(struct mshv_partition *partition,
		     struct mshv_user_mem_region *mem)
{
	struct mshv_mem_region *region;
	struct vm_area_struct *vma;
	bool is_mmio;
	ulong mmio_pfn;
	long ret;

	if (mem->flags & BIT(MSHV_SET_MEM_BIT_UNMAP) ||
	    !access_ok((const void __user *)mem->userspace_addr, mem->size))
		return -EINVAL;

	mmap_read_lock(current->mm);
	vma = vma_lookup(current->mm, mem->userspace_addr);
	is_mmio = vma ? !!(vma->vm_flags & (VM_IO | VM_PFNMAP)) : 0;
	mmio_pfn = is_mmio ? vma->vm_pgoff : 0;
	mmap_read_unlock(current->mm);

	if (!vma)
		return -EINVAL;

	ret = mshv_partition_create_region(partition, mem, &region,
					   is_mmio);
	if (ret)
		return ret;

	switch (region->mreg_type) {
	case MSHV_REGION_TYPE_MEM_PINNED:
		ret = mshv_prepare_pinned_region(region);
		break;
	case MSHV_REGION_TYPE_MEM_MOVABLE:
		/*
		 * For movable memory regions, remap with no access to let
		 * the hypervisor track dirty pages, enabling pre-copy live
		 * migration. The notifier is already registered, so serialize
		 * this initial map with notifier, fault, and unmap operations.
		 */
		mutex_lock(&region->mreg_mutex);
		ret = hv_call_map_gpa_pages(partition->pt_id,
					    region->start_gfn,
					    region->nr_pages,
					    HV_MAP_GPA_NO_ACCESS, NULL,
					    &region->mapping_may_exist);
		mutex_unlock(&region->mreg_mutex);
		break;
	case MSHV_REGION_TYPE_MMIO:
		ret = hv_call_map_mmio_pages(partition->pt_id,
					     region->start_gfn,
					     mmio_pfn,
					     region->nr_pages,
					     &region->mapping_may_exist);
		break;
	}

	trace_mshv_map_user_memory(partition->pt_id, region->start_uaddr,
				   region->start_gfn, region->nr_pages,
				   region->hv_map_flags, ret);

	if (ret)
		goto errout;

	spin_lock(&partition->pt_mem_regions_lock);
	hlist_add_head(&region->hnode, &partition->pt_mem_regions);
	spin_unlock(&partition->pt_mem_regions_lock);

	return 0;

errout:
	if (region->mreg_type == MSHV_REGION_TYPE_MEM_MOVABLE) {
		bool mapping_may_exist;

		mutex_lock(&region->mreg_mutex);
		mapping_may_exist = region->mapping_may_exist;
		mutex_unlock(&region->mreg_mutex);
		if (!mapping_may_exist)
			goto put_region;
	} else if (!region->mapping_may_exist &&
		   mshv_region_host_access_is_baseline(region)) {
		goto put_region;
	}

	spin_lock(&partition->pt_mem_regions_lock);
	hlist_add_head(&region->hnode, &partition->pt_mem_regions);
	spin_unlock(&partition->pt_mem_regions_lock);
	pt_err(partition,
	       "Retaining region with uncertain ownership at GFN %#llx\n",
	       region->start_gfn);
	mshv_quarantine_partition(partition);
	return ret;

put_region:
	mshv_region_put(region);
	return ret;
}

/* Called for unmapping both the guest ram and the mmio space */
static long
mshv_unmap_user_memory(struct mshv_partition *partition,
		       struct mshv_user_mem_region *mem)
{
	struct mshv_mem_region *region;
	long ret;

	if (!(mem->flags & BIT(MSHV_SET_MEM_BIT_UNMAP)))
		return -EINVAL;
	if (partition->pt_initialized && mshv_partition_encrypted(partition))
		return -EBUSY;

	/*
	 * The list owns one reference. Take a temporary reference and detach
	 * under the lookup lock before waiting for existing remappers. This
	 * prevents a zero-ref region from being reinserted on unmap failure.
	 */
	spin_lock(&partition->pt_mem_regions_lock);
	region = mshv_partition_region_by_gfn(partition, mem->guest_pfn);
	if (!region || !mshv_region_get(region)) {
		spin_unlock(&partition->pt_mem_regions_lock);
		return -ENOENT;
	}

	if (region->start_uaddr != mem->userspace_addr ||
	    region->start_gfn != mem->guest_pfn ||
	    region->nr_pages != HVPFN_DOWN(mem->size)) {
		spin_unlock(&partition->pt_mem_regions_lock);
		mshv_region_put(region);
		return -EINVAL;
	}

	WRITE_ONCE(region->faults_blocked, true);
	hlist_del_init(&region->hnode);
	spin_unlock(&partition->pt_mem_regions_lock);

	/* Drain admitted faults, then serialize against the notifier remap. */
	down_write(&region->mreg_fault_lock);
	mutex_lock(&region->mreg_mutex);
	ret = mshv_region_unmap(region);
	if (ret)
		goto restore_region;

	if (!mshv_region_host_access_is_baseline(region)) {
		ret = mshv_region_share(region);
		if (ret || !mshv_region_host_access_is_baseline(region)) {
			pt_err_ratelimited(partition,
					   "Failed to restore host access at GFN %#llx: %ld\n",
					   region->start_gfn, ret);
			mshv_quarantine_partition(partition);
			goto retain_blocked;
		}
	}

	mutex_unlock(&region->mreg_mutex);
	up_write(&region->mreg_fault_lock);

	if (region->mreg_type == MSHV_REGION_TYPE_MEM_MOVABLE)
		mshv_region_movable_fini(region);

	/* Drop the detached list ownership and the temporary reference. */
	mshv_region_put(region);
	mshv_region_put(region);
	return 0;

restore_region:
	/* Restore lookup visibility before allowing remappers to proceed. */
	spin_lock(&partition->pt_mem_regions_lock);
	hlist_add_head(&region->hnode, &partition->pt_mem_regions);
	WRITE_ONCE(region->faults_blocked, false);
	spin_unlock(&partition->pt_mem_regions_lock);
	mutex_unlock(&region->mreg_mutex);
	up_write(&region->mreg_fault_lock);
	mshv_region_put(region);
	return ret;

retain_blocked:
	/*
	 * Keep list ownership for quarantined teardown, but forbid remapping.
	 */
	spin_lock(&partition->pt_mem_regions_lock);
	hlist_add_head(&region->hnode, &partition->pt_mem_regions);
	spin_unlock(&partition->pt_mem_regions_lock);
	mutex_unlock(&region->mreg_mutex);
	up_write(&region->mreg_fault_lock);
	mshv_region_put(region);
	return ret;
}

static long
mshv_partition_ioctl_set_memory(struct mshv_partition *partition,
				struct mshv_user_mem_region __user *user_mem)
{
	struct mshv_user_mem_region mem;

	if (copy_from_user(&mem, user_mem, sizeof(mem)))
		return -EFAULT;

	if (!mem.size ||
	    !PAGE_ALIGNED(mem.size) ||
	    !PAGE_ALIGNED(mem.userspace_addr) ||
	    (mem.flags & ~MSHV_SET_MEM_FLAGS_MASK) ||
	    mshv_field_nonzero(mem, rsvd))
		return -EINVAL;

	if (mem.flags & BIT(MSHV_SET_MEM_BIT_UNMAP))
		return mshv_unmap_user_memory(partition, &mem);

	return mshv_map_user_memory(partition, &mem);
}

static long
mshv_partition_ioctl_ioeventfd(struct mshv_partition *partition,
			       void __user *user_args)
{
	struct mshv_user_ioeventfd args;

	if (copy_from_user(&args, user_args, sizeof(args)))
		return -EFAULT;

	return mshv_set_unset_ioeventfd(partition, &args);
}

static long
mshv_partition_ioctl_irqfd(struct mshv_partition *partition,
			   void __user *user_args)
{
	struct mshv_user_irqfd args;

	if (copy_from_user(&args, user_args, sizeof(args)))
		return -EFAULT;

	return mshv_set_unset_irqfd(partition, &args);
}

static long
mshv_partition_ioctl_get_gpap_access_bitmap(struct mshv_partition *partition,
					    void __user *user_args)
{
	struct mshv_gpap_access_bitmap args;
	union hv_gpa_page_access_state *states;
	long ret, i;
	union hv_gpa_page_access_state_flags hv_flags = {};
	u8 hv_type_mask;
	ulong bitmap_buf_sz, states_buf_sz;
	int written = 0;

	if (copy_from_user(&args, user_args, sizeof(args)))
		return -EFAULT;

	if (args.access_type >= MSHV_GPAP_ACCESS_TYPE_COUNT ||
	    args.access_op >= MSHV_GPAP_ACCESS_OP_COUNT ||
	    mshv_field_nonzero(args, rsvd) || !args.page_count ||
	    !args.bitmap_ptr)
		return -EINVAL;

	if (check_mul_overflow(args.page_count, sizeof(*states), &states_buf_sz))
		return -E2BIG;

	/* Num bytes needed to store bitmap; one bit per page rounded up */
	bitmap_buf_sz = DIV_ROUND_UP(args.page_count, 8);

	/* Sanity check */
	if (bitmap_buf_sz > states_buf_sz)
		return -EBADFD;

	switch (args.access_type) {
	case MSHV_GPAP_ACCESS_TYPE_ACCESSED:
		hv_type_mask = 1;
		if (args.access_op == MSHV_GPAP_ACCESS_OP_CLEAR) {
			hv_flags.clear_accessed = 1;
			/* not accessed implies not dirty */
			hv_flags.clear_dirty = 1;
		} else { /* MSHV_GPAP_ACCESS_OP_SET */
			hv_flags.set_accessed = 1;
		}
		break;
	case MSHV_GPAP_ACCESS_TYPE_DIRTY:
		hv_type_mask = 2;
		if (args.access_op == MSHV_GPAP_ACCESS_OP_CLEAR) {
			hv_flags.clear_dirty = 1;
		} else { /* MSHV_GPAP_ACCESS_OP_SET */
			hv_flags.set_dirty = 1;
			/* dirty implies accessed */
			hv_flags.set_accessed = 1;
		}
		break;
	}

	states = vzalloc(states_buf_sz);
	if (!states)
		return -ENOMEM;

	ret = hv_call_get_gpa_access_states(partition->pt_id, args.page_count,
					    args.gpap_base, hv_flags, &written,
					    states);
	if (ret)
		goto free_return;

	/*
	 * Overwrite states buffer with bitmap - the bits in hv_type_mask
	 * correspond to bitfields in hv_gpa_page_access_state
	 */
	for (i = 0; i < written; ++i)
		__assign_bit(i, (ulong *)states,
			     states[i].as_uint8 & hv_type_mask);

	/* zero the unused bits in the last byte(s) of the returned bitmap */
	for (i = written; i < bitmap_buf_sz * 8; ++i)
		__clear_bit(i, (ulong *)states);

	if (copy_to_user((void __user *)args.bitmap_ptr, states, bitmap_buf_sz))
		ret = -EFAULT;

free_return:
	vfree(states);
	return ret;
}

static long
mshv_partition_ioctl_set_msi_routing(struct mshv_partition *partition,
				     void __user *user_args)
{
	struct mshv_user_irq_entry *entries = NULL;
	struct mshv_user_irq_table args;
	long ret;

	if (copy_from_user(&args, user_args, sizeof(args)))
		return -EFAULT;

	if (args.nr > MSHV_MAX_GUEST_IRQS ||
	    mshv_field_nonzero(args, rsvd))
		return -EINVAL;

	if (args.nr) {
		struct mshv_user_irq_table __user *urouting = user_args;

		entries = vmemdup_user(urouting->entries,
				       array_size(sizeof(*entries),
						  args.nr));
		if (IS_ERR(entries))
			return PTR_ERR(entries);
	}
	ret = mshv_update_routing_table(partition, entries, args.nr);
	kvfree(entries);

	return ret;
}

static long
mshv_partition_ioctl_initialize(struct mshv_partition *partition)
{
	long ret;

	if (partition->pt_initialized)
		return 0;

	ret = hv_call_initialize_partition(partition->pt_id);
	if (ret)
		goto withdraw_mem;

	ret = mshv_debugfs_partition_create(partition);
	if (ret)
		goto finalize_partition;

	partition->pt_initialized = true;

	return 0;

finalize_partition:
	hv_call_finalize_partition(partition->pt_id);
withdraw_mem:
	hv_call_withdraw_memory(U64_MAX, NUMA_NO_NODE, partition->pt_id);

	return ret;
}

#ifdef HV_SUPPORTS_SEV_SNP_GUESTS
static int set_sev_control_register(struct mshv_vp *vp,
				    u64 enable_encrypted_state,
				    u64 vmsa_gpa_page_number)
{
	struct hv_register_assoc sev_control = {
		.name = HV_X64_REGISTER_SEV_CONTROL,
	};

	sev_control.value.sev_control.enable_encrypted_state =
		enable_encrypted_state;
	sev_control.value.sev_control.vmsa_gpa_page_number =
		vmsa_gpa_page_number;

	return mshv_set_vp_registers(vp->vp_index, vp->vp_partition->pt_id,
					 1, &sev_control);
}

static long
mshv_partition_ioctl_sev_snp_ap_create(struct mshv_partition *partition,
				       void __user *user_args)
{
	struct hv_register_assoc internal_activity = {
		.name = HV_REGISTER_INTERNAL_ACTIVITY_STATE,
		.value.internal_activity.as_uint64 = 0,
	};
	struct mshv_sev_snp_ap_create req;
	struct mshv_vp *vp;
	long ret;

	if (copy_from_user(&req, user_args, sizeof(req)))
		return -EFAULT;

	if (req.vp_id >= MSHV_MAX_VPS ||
	    !IS_ALIGNED(req.vmsa_gpa, MSHV_HV_PAGE_SIZE))
		return -EINVAL;

	vp = partition->pt_vp_array[req.vp_id];
	if (!vp)
		return -EINVAL;

	ret = set_sev_control_register(vp, 1, HVPFN_DOWN(req.vmsa_gpa));
	if (ret) {
		vp_err(vp, "Failed to set SEV control register\n");
		return ret;
	}

	ret = mshv_set_vp_registers(vp->vp_index, vp->vp_partition->pt_id, 1,
				    &internal_activity);
	if (ret)
		vp_err(vp, "Failed to set internal activity\n");

	return ret;
}

static int mshv_u64_cmp(const void *lhs, const void *rhs)
{
	u64 a = *(const u64 *)lhs;
	u64 b = *(const u64 *)rhs;

	return (a > b) - (a < b);
}

static bool
mshv_host_pages_are_valid_2m(const u64 *gpfns,
			     const struct mshv_host_access_page *host_pages,
			     u64 page_count)
{
	const u64 pages_per_large_page =
		1ULL << (HV_HYP_LARGE_PAGE_SHIFT - HV_HYP_PAGE_SHIFT);
	u64 i, j;

	if (!IS_ALIGNED(page_count, pages_per_large_page))
		return false;

	for (i = 0; i < page_count; i += pages_per_large_page) {
		u64 base_pfn = page_to_pfn(host_pages[i].page);

		if (!IS_ALIGNED(gpfns[i], pages_per_large_page) ||
		    !IS_ALIGNED(base_pfn, pages_per_large_page))
			return false;
		for (j = 1; j < pages_per_large_page; j++) {
			if (gpfns[i + j] != gpfns[i] + j ||
			    page_to_pfn(host_pages[i + j].page) != base_pfn + j)
				return false;
			mshv_user_loop_cond_resched(i + j + 1);
		}
	}
	return true;
}

int mshv_validate_modify_gpa_page_count(u64 page_count)
{
	if (!page_count)
		return -EINVAL;
	if (page_count > MSHV_MODIFY_GPA_HOST_ACCESS_MAX_PAGES)
		return -E2BIG;
	return 0;
}

bool mshv_u64_array_has_duplicates(u64 *values, u64 count)
{
	u64 i;

	sort_nonatomic(values, count, sizeof(*values), mshv_u64_cmp, NULL);
	for (i = 1; i < count; i++) {
		if (values[i - 1] == values[i])
			return true;
		mshv_user_loop_cond_resched(i + 1);
	}
	return false;
}

static long
mshv_partition_ioctl_modify_gpa_host_access(struct mshv_partition *partition,
					    void __user *user_args)
{
	struct mshv_modify_gpa_host_access args;
	struct mshv_host_access_page *host_pages = NULL;
	struct page **pages = NULL;
	u64 __user *guest_gpas;
	u64 *duplicates = NULL;
	u64 *gpfns = NULL;
	u64 input_completed;
	u64 offset = 0;
	u32 host_access = 0;
	u32 flags = 0;
	bool acquire;
	long ret = 0;
	u64 i;

	if (copy_from_user(&args, user_args, sizeof(args)))
		return -EFAULT;

	input_completed = args.completed;
	args.completed = 0;
	ret = mshv_validate_modify_gpa_page_count(args.page_count);
	if (ret)
		goto out;
	if ((args.flags & ~MSHV_GPA_HOST_ACCESS_FLAGS_MASK) ||
	    mshv_field_nonzero(args, rsvd) || input_completed ||
	    !args.guest_gpas) {
		ret = -EINVAL;
		goto out;
	}

	guest_gpas = u64_to_user_ptr(args.guest_gpas);
	gpfns = vmemdup_array_user(guest_gpas, args.page_count,
				   sizeof(*gpfns));
	if (IS_ERR(gpfns)) {
		ret = PTR_ERR(gpfns);
		gpfns = NULL;
		goto out;
	}
	host_pages = kvmalloc_array(args.page_count, sizeof(*host_pages),
				    GFP_KERNEL);
	duplicates = kvmalloc_array(args.page_count, sizeof(*duplicates),
				    GFP_KERNEL);
	pages = kvmalloc_array(MSHV_USER_PAGE_BATCH_SIZE, sizeof(*pages),
			       GFP_KERNEL);
	if (!host_pages || !duplicates || !pages) {
		ret = -ENOMEM;
		goto out;
	}

	for (i = 0; i < args.page_count; i++) {
		if (!IS_ALIGNED(gpfns[i], MSHV_HV_PAGE_SIZE)) {
			ret = -EINVAL;
			goto out;
		}
		gpfns[i] = HVPFN_DOWN(gpfns[i]);
		duplicates[i] = gpfns[i];
		mshv_user_loop_cond_resched(i + 1);
	}
	if (mshv_u64_array_has_duplicates(duplicates, args.page_count)) {
		ret = -EINVAL;
		goto out;
	}

	ret = mshv_gpfns_to_host_pages(partition, gpfns, args.page_count,
				       host_pages);
	if (ret)
		goto out;

	for (i = 0; i < args.page_count; i++) {
		duplicates[i] = page_to_pfn(host_pages[i].page);
		mshv_user_loop_cond_resched(i + 1);
	}
	if (mshv_u64_array_has_duplicates(duplicates, args.page_count)) {
		ret = -EINVAL;
		goto out_put_pages;
	}

	if (args.flags & BIT(MSHV_GPA_HOST_ACCESS_BIT_LARGE_PAGE)) {
		if (!mshv_host_pages_are_valid_2m(gpfns, host_pages,
						  args.page_count)) {
			ret = -EINVAL;
			goto out_put_pages;
		}
		flags |= HV_MODIFY_SPA_PAGE_HOST_ACCESS_LARGE_PAGE;
	}
	if (args.flags & BIT(MSHV_GPA_HOST_ACCESS_BIT_READABLE))
		host_access |= HV_MAP_GPA_READABLE;
	if (args.flags & BIT(MSHV_GPA_HOST_ACCESS_BIT_WRITABLE))
		host_access |= HV_MAP_GPA_WRITABLE;
	acquire = args.flags & BIT(MSHV_GPA_HOST_ACCESS_BIT_ACQUIRE);

	while (offset < args.page_count) {
		struct mshv_host_access_result result = {};
		u64 count = min_t(u64, args.page_count - offset,
				  MSHV_USER_PAGE_BATCH_SIZE);

		for (i = 0; i < count; i++)
			pages[i] = host_pages[offset + i].page;

		mshv_modify_host_access(partition->pt_id, pages, count,
					host_access, flags, acquire, &result);
		ret = mshv_apply_host_access(host_pages + offset, count,
					     host_access, flags, &result);
		if (result.uncertain)
			mshv_quarantine_partition(partition);
		offset += result.completed;
		if (ret)
			break;
		cond_resched();
	}

out_put_pages:
	mshv_host_pages_put(host_pages, args.page_count);
out:
	args.completed = offset;
	if (copy_to_user(user_args, &args, sizeof(args))) {
		if (offset)
			mshv_quarantine_partition(partition);
		ret = -EFAULT;
	}
	kvfree(pages);
	kvfree(duplicates);
	kvfree(host_pages);
	kvfree(gpfns);
	return ret;
}

static long
mshv_partition_ioctl_import_isolated_pages(struct mshv_partition *partition,
					   void __user *user_args)
{
	struct mshv_import_isolated_pages args;
	u64 __user *guest_pfns;
	u64 *pages = NULL;
	u64 input_completed;
	u64 offset = 0;
	long ret = 0;

	if (copy_from_user(&args, user_args, sizeof(args)))
		return -EFAULT;

	input_completed = args.completed;
	args.completed = 0;
	if (args.page_type >= MSHV_ISOLATED_PAGE_COUNT ||
	    args.page_size >= MSHV_ISOLATED_PAGE_SIZE_COUNT ||
	    mshv_field_nonzero(args, rsvd) || input_completed ||
	    !args.page_count || !args.guest_pfns) {
		ret = -EINVAL;
		goto out;
	}

	guest_pfns = u64_to_user_ptr(args.guest_pfns);
	pages = kvmalloc_array(MSHV_USER_PAGE_BATCH_SIZE, sizeof(*pages),
			       GFP_KERNEL);
	if (!pages) {
		ret = -ENOMEM;
		goto out;
	}

	while (offset < args.page_count) {
		u64 count = min_t(u64, args.page_count - offset,
				  MSHV_USER_PAGE_BATCH_SIZE);
		u64 completed = 0;

		if (fatal_signal_pending(current)) {
			ret = -EINTR;
			break;
		}

		if (copy_from_user(pages, guest_pfns + offset,
				   array_size(count, sizeof(*pages)))) {
			ret = -EFAULT;
			break;
		}
		if (args.page_size == MSHV_ISOLATED_PAGE_SIZE_2MB) {
			u64 i;

			for (i = 0; i < count; i++) {
				if (!IS_ALIGNED(pages[i],
						1ULL <<
						(HV_HYP_LARGE_PAGE_SHIFT -
						 HV_HYP_PAGE_SHIFT))) {
					ret = -EINVAL;
					goto out;
				}
				mshv_user_loop_cond_resched(i + 1);
			}
		}

		ret = mshv_init_async_handler(partition);
		if (ret)
			break;

		ret = hv_call_import_isolated_pages(partition->pt_id, pages,
						    count, &completed,
						    args.page_type,
						    args.page_size,
						    mshv_async_hvcall_handler,
						    partition);
		if (completed > count) {
			ret = -EPROTO;
			completed = 0;
		}
		offset += completed;
		if (ret) {
			if (ret == -EPROTO)
				mshv_quarantine_partition(partition);
			break;
		}
		if (completed != count) {
			ret = -EPROTO;
			mshv_quarantine_partition(partition);
			break;
		}
		cond_resched();
	}

out:
	args.completed = offset;
	if (copy_to_user(user_args, &args, sizeof(args))) {
		if (offset)
			mshv_quarantine_partition(partition);
		ret = -EFAULT;
	}
	kvfree(pages);
	return ret;
}

static void
mshv_copy_snp_id_auth_info(struct hv_snp_id_auth_info *dst,
			   const struct mshv_snp_id_auth_info *src)
{
	dst->id_key_algorithm = src->id_key_algorithm;
	dst->auth_key_algorithm = src->auth_key_algorithm;
	memcpy(dst->reserved0, src->reserved0, sizeof(dst->reserved0));
	memcpy(dst->id_block_signature, src->id_block_signature,
	       sizeof(dst->id_block_signature));
	memcpy(dst->id_key, src->id_key, sizeof(dst->id_key));
	memcpy(dst->reserved1, src->reserved1, sizeof(dst->reserved1));
	memcpy(dst->id_key_signature, src->id_key_signature,
	       sizeof(dst->id_key_signature));
	memcpy(dst->author_key, src->author_key, sizeof(dst->author_key));
}

static long
mshv_partition_ioctl_complete_isolated_import(struct mshv_partition *partition,
					      void __user *user_args)
{
	union hv_partition_complete_isolated_import_data *import_data;
	struct mshv_psp_launch_finish_data *psp;
	struct mshv_complete_isolated_import args;
	long ret;

	if (copy_from_user(&args, user_args, sizeof(args)))
		return -EFAULT;
	if (!args.psp_parameters)
		return -EINVAL;

	psp = memdup_user(u64_to_user_ptr(args.psp_parameters), sizeof(*psp));
	if (IS_ERR(psp))
		return PTR_ERR(psp);
	if (memchr_inv(psp->reserved, 0, sizeof(psp->reserved))) {
		ret = -EINVAL;
		goto out;
	}

	import_data = kvzalloc(sizeof(*import_data), GFP_KERNEL);
	if (!import_data) {
		ret = -ENOMEM;
		goto out;
	}

	memcpy(import_data->psp_parameters.id_block.launch_digest,
	       psp->id_block.launch_digest,
	       sizeof(psp->id_block.launch_digest));
	memcpy(import_data->psp_parameters.id_block.family_id,
	       psp->id_block.family_id, sizeof(psp->id_block.family_id));
	memcpy(import_data->psp_parameters.id_block.image_id,
	       psp->id_block.image_id, sizeof(psp->id_block.image_id));
	import_data->psp_parameters.id_block.version = psp->id_block.version;
	import_data->psp_parameters.id_block.guest_svn =
		psp->id_block.guest_svn;
	import_data->psp_parameters.id_block.policy.as_uint64 =
		psp->id_block.policy;
	mshv_copy_snp_id_auth_info(&import_data->psp_parameters.id_auth_info,
				   &psp->id_auth_info);
	memcpy(import_data->psp_parameters.host_data, psp->host_data,
	       sizeof(psp->host_data));
	import_data->psp_parameters.id_block_enabled = psp->id_block_enabled;
	import_data->psp_parameters.author_key_enabled =
		psp->author_key_enabled;

	ret = mshv_init_async_handler(partition);
	if (!ret)
		ret = hv_call_complete_isolated_import(partition->pt_id,
						       import_data,
						       mshv_async_hvcall_handler,
						       partition);
	if (!ret)
		partition->import_completed = true;

	kvfree(import_data);
out:
	kfree(psp);
	return ret;
}

static u32 mshv_host_access_to_hv(u8 state)
{
	u32 access = 0;

	if (state & MSHV_HOST_ACCESS_READ)
		access |= HV_MAP_GPA_READABLE;
	if (state & MSHV_HOST_ACCESS_WRITE)
		access |= HV_MAP_GPA_WRITABLE;
	return access;
}

static int
mshv_restore_psp_pages(struct mshv_partition *partition,
		       struct mshv_host_access_page *host_pages,
		       const u8 *original, const u8 *transitioned,
		       u64 transitioned_count)
{
	int first_error = 0;
	u64 i;

	for (i = 0; i < transitioned_count; i++) {
		struct mshv_host_access_page *host_page =
			&host_pages[transitioned[i]];
		struct mshv_host_access_result result = {};
		struct page *page = host_page->page;
		u32 current_access =
			mshv_host_access_to_hv(mshv_host_page_state(host_page));
		u32 original_access =
			mshv_host_access_to_hv(original[transitioned[i]]);
		bool acquire;
		int ret;

		if (current_access == original_access)
			continue;
		/* Restore permissions without changing the saved ownership. */
		acquire = !!(original_access & ~current_access);

		mshv_modify_host_access(partition->pt_id, &page, 1,
					original_access, 0, acquire, &result);
		ret = mshv_apply_host_access(host_page, 1, original_access, 0,
					     &result);
		if (ret && !first_error)
			first_error = ret;
	}
	return first_error;
}

static long
mshv_partition_ioctl_issue_psp_guest_request(struct mshv_partition *partition,
					     void __user *user_args)
{
	struct mshv_issue_psp_guest_request req;
	struct mshv_host_access_page host_pages[2];
	struct page *transition_pages[2];
	u8 transitioned[2];
	u8 original[2];
	struct mshv_host_access_result result = {};
	u64 transitioned_count = 0;
	u64 gpfns[2];
	long ret;
	u64 i;

	if (copy_from_user(&req, user_args, sizeof(req)))
		return -EFAULT;
	if (!IS_ALIGNED(req.req_gpa, MSHV_HV_PAGE_SIZE) ||
	    !IS_ALIGNED(req.rsp_gpa, MSHV_HV_PAGE_SIZE) ||
	    req.req_gpa == req.rsp_gpa) {
		pt_err_ratelimited(partition,
				   "Invalid PSP request GPAs %#llx/%#llx\n",
				   req.req_gpa, req.rsp_gpa);
		return -EINVAL;
	}

	gpfns[0] = HVPFN_DOWN(req.req_gpa);
	gpfns[1] = HVPFN_DOWN(req.rsp_gpa);
	ret = mshv_gpfns_to_host_pages(partition, gpfns,
				       ARRAY_SIZE(gpfns), host_pages);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(host_pages); i++) {
		struct mshv_host_access_page *host_page = &host_pages[i];

		original[i] = mshv_host_page_state(host_page);
		if (original[i] & MSHV_HOST_ACCESS_UNCERTAIN) {
			ret = -EIO;
			mshv_quarantine_partition(partition);
			goto out_put_pages;
		}
		if (!(original[i] &
		      (MSHV_HOST_ACCESS_READ | MSHV_HOST_ACCESS_WRITE)))
			continue;
		transitioned[transitioned_count] = i;
		transition_pages[transitioned_count] = host_pages[i].page;
		transitioned_count++;
	}

	if (transitioned_count) {
		struct mshv_host_access_page transition_host_pages[2];

		for (i = 0; i < transitioned_count; i++)
			transition_host_pages[i] = host_pages[transitioned[i]];

		mshv_modify_host_access(partition->pt_id, transition_pages,
					transitioned_count, 0, 0, false,
					&result);
		ret = mshv_apply_host_access(transition_host_pages,
					     transitioned_count, 0, 0, &result);
		if (result.uncertain)
			mshv_quarantine_partition(partition);
		transitioned_count = result.completed;
		if (ret)
			goto restore_host_access;
	}

	ret = mshv_init_async_handler(partition);
	if (ret)
		goto restore_host_access;

	ret = hv_call_issue_psp_guest_request(partition->pt_id, gpfns[0],
					      gpfns[1],
					      mshv_async_hvcall_handler,
					      partition);
	if (!ret) {
		/*
		 * The guest consumes the encrypted response while these pages
		 * stay host-none; explicit access changes or teardown restore
		 * them later.
		 */
		goto out_put_pages;
	}

restore_host_access:
	{
		int restore_ret;

		restore_ret = mshv_restore_psp_pages(partition, host_pages,
						     original, transitioned,
						     transitioned_count);
		if (restore_ret) {
			pt_err(partition,
			       "Failed to restore exact PSP page access: %d\n",
			       restore_ret);
			mshv_quarantine_partition(partition);
			if (!ret)
				ret = restore_ret;
		}
	}
out_put_pages:
	mshv_host_pages_put(host_pages, ARRAY_SIZE(host_pages));
	return ret;
}

static long mshv_partition_snp_ioctl(unsigned int ioctl,
				     struct mshv_partition *partition,
				     unsigned long arg)
{
	void __user *uarg = (void __user *)arg;

	if (!mshv_partition_encrypted(partition)) {
		pt_err(partition,
		       "Ioctl(%u) not supported for non SEV-SNP partition\n",
		       ioctl);
		return -EOPNOTSUPP;
	}

	switch (ioctl) {
	case MSHV_MODIFY_GPA_HOST_ACCESS:
		return mshv_partition_ioctl_modify_gpa_host_access(partition,
								   uarg);
	case MSHV_IMPORT_ISOLATED_PAGES:
		return mshv_partition_ioctl_import_isolated_pages(partition,
								  uarg);
	case MSHV_COMPLETE_ISOLATED_IMPORT:
		return mshv_partition_ioctl_complete_isolated_import(partition,
								     uarg);
	case MSHV_ISSUE_PSP_GUEST_REQUEST:
		return mshv_partition_ioctl_issue_psp_guest_request(partition,
								    uarg);
	case MSHV_SEV_SNP_AP_CREATE:
		return mshv_partition_ioctl_sev_snp_ap_create(partition, uarg);
	default:
		return -ENOTTY;
	}
}
#endif

static long
mshv_partition_ioctl(struct file *filp, unsigned int ioctl, unsigned long arg)
{
	struct mshv_partition *partition = filp->private_data;
	long ret;
	void __user *uarg = (void __user *)arg;

	if (mutex_lock_killable(&partition->pt_mutex))
		return -EINTR;

	if (partition->teardown_quarantined) {
		ret = -EIO;
		goto out;
	}

	switch (ioctl) {
	case MSHV_INITIALIZE_PARTITION:
		ret = mshv_partition_ioctl_initialize(partition);
		break;
	case MSHV_SET_GUEST_MEMORY:
		ret = mshv_partition_ioctl_set_memory(partition, uarg);
		break;
	case MSHV_CREATE_VP:
		ret = mshv_partition_ioctl_create_vp(partition, uarg);
		break;
	case MSHV_IRQFD:
		ret = mshv_partition_ioctl_irqfd(partition, uarg);
		break;
	case MSHV_IOEVENTFD:
		ret = mshv_partition_ioctl_ioeventfd(partition, uarg);
		break;
	case MSHV_SET_MSI_ROUTING:
		ret = mshv_partition_ioctl_set_msi_routing(partition, uarg);
		break;
	case MSHV_GET_GPAP_ACCESS_BITMAP:
		ret = mshv_partition_ioctl_get_gpap_access_bitmap(partition,
								  uarg);
		break;
	case MSHV_ROOT_HVCALL:
		ret = mshv_ioctl_passthru_hvcall(partition, true, uarg);
		break;
#ifdef HV_SUPPORTS_SEV_SNP_GUESTS
	case MSHV_MODIFY_GPA_HOST_ACCESS:
	case MSHV_IMPORT_ISOLATED_PAGES:
	case MSHV_COMPLETE_ISOLATED_IMPORT:
	case MSHV_ISSUE_PSP_GUEST_REQUEST:
	case MSHV_SEV_SNP_AP_CREATE:
		ret = mshv_partition_snp_ioctl(ioctl, partition, arg);
		break;
#endif
	default:
		ret = -ENOTTY;
	}

out:
	mutex_unlock(&partition->pt_mutex);
	return ret;
}

static int
disable_vp_dispatch(struct mshv_vp *vp)
{
	int ret;
	struct hv_register_assoc dispatch_suspend = {
		.name = HV_REGISTER_DISPATCH_SUSPEND,
		.value.dispatch_suspend.suspended = 1,
	};

	ret = mshv_set_vp_registers(vp->vp_index, vp->vp_partition->pt_id,
				    1, &dispatch_suspend);
	if (ret)
		vp_err(vp, "failed to suspend\n");

	trace_mshv_disable_vp_dispatch(vp->vp_partition->pt_id,
				       vp->vp_index, ret);

	return ret;
}

static int
get_vp_signaled_count(struct mshv_vp *vp, u64 *count)
{
	int ret;
	struct hv_register_assoc root_signal_count = {
		.name = HV_REGISTER_VP_ROOT_SIGNAL_COUNT,
	};

	ret = mshv_get_vp_registers(vp->vp_index, vp->vp_partition->pt_id,
				    1, &root_signal_count);

	if (ret) {
		vp_err(vp, "Failed to get root signal count");
		*count = 0;
		return ret;
	}

	*count = root_signal_count.value.reg64;

	return ret;
}

static void
drain_vp_signals(struct mshv_vp *vp)
{
	u64 hv_signal_count;
	u64 vp_signal_count;

	get_vp_signaled_count(vp, &hv_signal_count);

	vp_signal_count = atomic64_read(&vp->run.vp_signaled_count);

	/*
	 * There should be at most 1 outstanding notification, but be extra
	 * careful anyway.
	 */
	while (hv_signal_count != vp_signal_count) {
		WARN_ON(hv_signal_count - vp_signal_count != 1);

		if (wait_event_interruptible(vp->run.vp_suspend_queue,
					     vp->run.kicked_by_hv == 1))
			break;
		vp->run.kicked_by_hv = 0;
		vp_signal_count = atomic64_read(&vp->run.vp_signaled_count);
	}

	trace_mshv_drain_vp_signals(vp->vp_partition->pt_id, vp->vp_index);
}

static void drain_all_vps(const struct mshv_partition *partition)
{
	int i;
	struct mshv_vp *vp;

	/*
	 * VPs are reachable from ISR. It is safe to not take the partition
	 * lock because nobody else can enter this function and drop the
	 * partition from the list.
	 */
	for (i = 0; i < MSHV_MAX_VPS; i++) {
		vp = partition->pt_vp_array[i];
		if (!vp)
			continue;
		/*
		 * Disable dispatching of the VP in the hypervisor. After this
		 * the hypervisor guarantees it won't generate any signals for
		 * the VP and the hypervisor's VP signal count won't change.
		 */
		disable_vp_dispatch(vp);
		drain_vp_signals(vp);
	}
}

static void
remove_partition(struct mshv_partition *partition)
{
	spin_lock(&mshv_root.pt_ht_lock);
	hlist_del_rcu(&partition->pt_hnode);
	spin_unlock(&mshv_root.pt_ht_lock);

	synchronize_rcu();
}

#ifdef HV_SUPPORTS_SEV_SNP_GUESTS
static int destroy_snp_partition_state(struct mshv_partition *partition)
{
	struct hv_register_assoc explicit_suspend = {
		.name = HV_REGISTER_EXPLICIT_SUSPEND,
		.value.explicit_suspend.suspended = 1,
	};
	struct mshv_vp *vp;
	int i, ret;

	for (i = 0; i < MSHV_MAX_VPS; i++) {
		vp = partition->pt_vp_array[i];
		if (!vp)
			continue;

		ret = mshv_set_vp_registers(vp->vp_index,
					    vp->vp_partition->pt_id, 1,
					    &explicit_suspend);
		if (ret) {
			vp_err(vp, "Failed to set explicit suspend\n");
			return ret;
		}

		ret = set_sev_control_register(vp, 0, 0);
		if (ret) {
			vp_err(vp, "Failed to clear SEV control register\n");
			return ret;
		}
	}

	if (partition->import_completed) {
		union hv_partition_isolation_control isolation_control = {};

		ret = mshv_init_async_handler(partition);
		if (ret)
			return ret;

		ret = hv_call_set_partition_property(partition->pt_id,
						     HV_PARTITION_PROPERTY_ISOLATION_CONTROL,
						     isolation_control.as_uint64,
						     mshv_async_hvcall_handler,
						     partition);
		if (ret) {
			pt_err(partition, "Failed to clear runnable bit\n");
			return ret;
		}
	}

	ret = mshv_init_async_handler(partition);
	if (ret)
		return ret;

	ret = hv_call_set_partition_property(partition->pt_id,
					     HV_PARTITION_PROPERTY_ISOLATION_STATE,
					     HV_PARTITION_ISOLATION_INSECURE_DIRTY,
					     mshv_async_hvcall_handler,
					     partition);
	if (ret)
		pt_err(partition,
		       "Failed to set isolation state to INSECURE_DIRTY\n");

	return ret;
}
#endif

static void mshv_quarantine_partition(struct mshv_partition *partition)
{
	if (partition->teardown_quarantined)
		return;

	/* Retain the partition, pinned pages, and cleanup code indefinitely. */
	__module_get(THIS_MODULE);
	partition->teardown_quarantined = true;
}

int mshv_run_snp_teardown(const struct mshv_snp_teardown_ops *ops, void *data,
			  enum mshv_snp_teardown_phase *failed_phase)
{
	int ret;

	*failed_phase = MSHV_SNP_TEARDOWN_UNMAP;
	ret = ops->unmap(data);
	if (ret)
		return ret;

	*failed_phase = MSHV_SNP_TEARDOWN_ISOLATION;
	ret = ops->isolation(data);
	if (ret)
		return ret;

	*failed_phase = MSHV_SNP_TEARDOWN_RESTORE;
	return ops->restore(data);
}

static int mshv_partition_unmap_regions(void *data)
{
	struct mshv_partition *partition = data;
	struct mshv_mem_region *region;

	hlist_for_each_entry(region, &partition->pt_mem_regions, hnode) {
		bool was_blocked;
		int ret;

		/* Stop new lookup users before draining in-flight remappers. */
		spin_lock(&partition->pt_mem_regions_lock);
		was_blocked = READ_ONCE(region->faults_blocked);
		WRITE_ONCE(region->faults_blocked, true);
		spin_unlock(&partition->pt_mem_regions_lock);

		down_write(&region->mreg_fault_lock);
		mutex_lock(&region->mreg_mutex);
		ret = mshv_region_unmap(region);
		if (ret) {
			spin_lock(&partition->pt_mem_regions_lock);
			WRITE_ONCE(region->faults_blocked, was_blocked);
			spin_unlock(&partition->pt_mem_regions_lock);
			mutex_unlock(&region->mreg_mutex);
			up_write(&region->mreg_fault_lock);
			pt_err(partition,
			       "Failed to unmap region at GFN %#llx: %d\n",
			       region->start_gfn, ret);
			return ret;
		}
		mutex_unlock(&region->mreg_mutex);
		up_write(&region->mreg_fault_lock);

		if (region->mreg_type == MSHV_REGION_TYPE_MEM_MOVABLE)
			mshv_region_movable_fini(region);
	}

	return 0;
}

#ifdef HV_SUPPORTS_SEV_SNP_GUESTS
static int mshv_partition_destroy_isolation(void *data)
{
	struct mshv_partition *partition = data;

	if (!partition->pt_initialized)
		return 0;
	return destroy_snp_partition_state(partition);
}

static int mshv_partition_restore_host_access(void *data)
{
	struct mshv_partition *partition = data;
	struct mshv_mem_region *region;
	int ret;

	hlist_for_each_entry(region, &partition->pt_mem_regions, hnode) {
		if (mshv_region_host_access_is_baseline(region))
			continue;
		ret = mshv_region_share(region);
		if (ret || !mshv_region_host_access_is_baseline(region)) {
			pt_err(partition,
			       "Failed to restore host access at GFN %#llx: %d\n",
			       region->start_gfn, ret);
			return ret ?: -EUCLEAN;
		}
	}
	return 0;
}

static const struct mshv_snp_teardown_ops mshv_snp_teardown_ops = {
	.unmap = mshv_partition_unmap_regions,
	.isolation = mshv_partition_destroy_isolation,
	.restore = mshv_partition_restore_host_access,
};
#endif

/*
 * Tear down a partition and remove it from the list.
 * Partition's refcount must be 0
 */
static void destroy_partition(struct mshv_partition *partition)
{
	struct mshv_vp *vp;
	struct mshv_mem_region *region;
	struct hlist_node *n;
	bool memory_torn_down = false;
	int ret;
	int i;

	if (refcount_read(&partition->pt_ref_count)) {
		pt_err(partition,
		       "Attempt to destroy partition but refcount > 0\n");
		return;
	}

	trace_mshv_destroy_partition(partition->pt_id);

#ifdef HV_SUPPORTS_SEV_SNP_GUESTS
	if (mshv_partition_encrypted(partition)) {
		enum mshv_snp_teardown_phase failed_phase;

		ret = mshv_run_snp_teardown(&mshv_snp_teardown_ops, partition,
					    &failed_phase);
		if (ret) {
			if (failed_phase == MSHV_SNP_TEARDOWN_ISOLATION)
				pt_err(partition,
				       "Failed to destroy SNP isolation: %d\n",
				       ret);
			mshv_quarantine_partition(partition);
			return;
		}
		memory_torn_down = true;
	}
#endif
	if (!memory_torn_down) {
		ret = mshv_partition_unmap_regions(partition);
		if (ret) {
			mshv_quarantine_partition(partition);
			return;
		}
	}

	if (partition->pt_initialized) {
		/*
		 * We only need to drain signals for root scheduler. This should be
		 * done before removing the partition from the partition list.
		 */
		if (hv_scheduler_type == HV_SCHEDULER_TYPE_ROOT)
			drain_all_vps(partition);

		remove_partition(partition);

		/* Remove vps */
		for (i = 0; i < MSHV_MAX_VPS; ++i) {
			vp = partition->pt_vp_array[i];
			if (!vp)
				continue;

			mshv_debugfs_vp_remove(vp);
			mshv_vp_stats_unmap(partition->pt_id, vp->vp_index,
					    vp->vp_stats_pages);

			if (vp->vp_register_page) {
				(void)hv_unmap_vp_state_page(partition->pt_id,
							     vp->vp_index,
							     HV_VP_STATE_PAGE_REGISTERS,
							     virt_to_page(vp->vp_register_page),
							     input_vtl_zero);
				vp->vp_register_page = NULL;
			}

			(void)hv_unmap_vp_state_page(partition->pt_id,
						     vp->vp_index,
						     HV_VP_STATE_PAGE_INTERCEPT_MESSAGE,
						     virt_to_page(vp->vp_intercept_msg_page),
						     input_vtl_zero);
			vp->vp_intercept_msg_page = NULL;

			if (vp->vp_ghcb_page) {
				(void)hv_unmap_vp_state_page(partition->pt_id,
							     vp->vp_index,
							     HV_VP_STATE_PAGE_GHCB,
							     virt_to_page(vp->vp_ghcb_page),
							     input_vtl_normal);
				vp->vp_ghcb_page = NULL;
			}

			kfree(vp);

			partition->pt_vp_array[i] = NULL;
		}

		mshv_debugfs_partition_remove(partition);

		/* Deallocates and unmaps everything including vcpus, GPA mappings etc */
		hv_call_finalize_partition(partition->pt_id);

		partition->pt_initialized = false;
	} else {
		remove_partition(partition);
	}

	hlist_for_each_entry_safe(region, n, &partition->pt_mem_regions,
				  hnode) {
		hlist_del_init(&region->hnode);
		mshv_region_put(region);
	}

	/* Withdraw and free all pages we deposited */
	hv_call_withdraw_memory(U64_MAX, NUMA_NO_NODE, partition->pt_id);
	hv_call_delete_partition(partition->pt_id);

	mshv_free_routing_table(partition);
	if (partition->teardown_quarantined)
		module_put(THIS_MODULE);
	kfree(partition);
}

struct
mshv_partition *mshv_partition_get(struct mshv_partition *partition)
{
	if (refcount_inc_not_zero(&partition->pt_ref_count))
		return partition;
	return NULL;
}

struct
mshv_partition *mshv_partition_find(u64 partition_id)
	__must_hold(RCU)
{
	struct mshv_partition *p;

	hash_for_each_possible_rcu(mshv_root.pt_htable, p, pt_hnode,
				   partition_id)
		if (p->pt_id == partition_id)
			return p;

	return NULL;
}

void
mshv_partition_put(struct mshv_partition *partition)
{
	if (refcount_dec_and_test(&partition->pt_ref_count))
		destroy_partition(partition);
}

static int
mshv_partition_release(struct inode *inode, struct file *filp)
{
	struct mshv_partition *partition = filp->private_data;

	trace_mshv_partition_release(partition->pt_id);

	mshv_eventfd_release(partition);

	cleanup_srcu_struct(&partition->pt_irq_srcu);

	mshv_partition_put(partition);

	return 0;
}

static int
add_partition(struct mshv_partition *partition)
{
	spin_lock(&mshv_root.pt_ht_lock);

	hash_add_rcu(mshv_root.pt_htable, &partition->pt_hnode,
		     partition->pt_id);

	spin_unlock(&mshv_root.pt_ht_lock);

	return 0;
}

static_assert(MSHV_NUM_CPU_FEATURES_BANKS ==
	      HV_PARTITION_PROCESSOR_FEATURES_BANKS);

static long mshv_ioctl_process_pt_flags(void __user *user_arg, u64 *pt_flags,
					struct hv_partition_creation_properties *cr_props,
					union hv_partition_isolation_properties *isol_props)
{
	int i;
	struct mshv_create_partition_v2 args;
	union hv_partition_processor_features *disabled_procs;
	union hv_partition_processor_xsave_features *disabled_xsave;

	/* First, copy v1 struct in case user is on previous versions */
	if (copy_from_user(&args, user_arg,
			   sizeof(struct mshv_create_partition)))
		return -EFAULT;

	if ((args.pt_flags & ~MSHV_PT_FLAGS_MASK) ||
	    args.pt_isolation >= MSHV_PT_ISOLATION_COUNT)
		return -EINVAL;

	memset(cr_props, 0, sizeof(*cr_props));
	memset(isol_props, 0, sizeof(*isol_props));
	disabled_procs = &cr_props->disabled_processor_features;
	disabled_xsave = &cr_props->disabled_processor_xsave_features;

#if IS_ENABLED(CONFIG_X86_64)
	/* Disable all processor features first. */
	for (i = 0; i < HV_PARTITION_PROCESSOR_FEATURES_BANKS; i++)
		disabled_procs->as_uint64[i] = U64_MAX;

	/* Enable default features that are known to be supported. */
	disabled_procs->sse3_support = 0;
	disabled_procs->lahf_sahf_support = 0;
	disabled_procs->ssse3_support = 0;
	disabled_procs->sse4_1_support = 0;
	disabled_procs->sse4_2_support = 0;
	disabled_procs->sse4a_support = 0;
	disabled_procs->xop_support = 0;
	disabled_procs->pop_cnt_support = 0;
	disabled_procs->cmpxchg16b_support = 0;
	disabled_procs->altmovcr8_support = 0;
	disabled_procs->lzcnt_support = 0;
	disabled_procs->mis_align_sse_support = 0;
	disabled_procs->mmx_ext_support = 0;
	disabled_procs->amd3dnow_support = 0;
	disabled_procs->extended_amd3dnow_support = 0;
	disabled_procs->page_1gb_support = 0;
	disabled_procs->aes_support = 0;
	disabled_procs->pclmulqdq_support = 0;
	disabled_procs->pcid_support = 0;
	disabled_procs->fma4_support = 0;
	disabled_procs->f16c_support = 0;
	disabled_procs->rd_rand_support = 0;
	disabled_procs->rd_wr_fs_gs_support = 0;
	disabled_procs->smep_support = 0;
	disabled_procs->enhanced_fast_string_support = 0;
	disabled_procs->bmi1_support = 0;
	disabled_procs->bmi2_support = 0;
	disabled_procs->hle_support_deprecated = 0;
	disabled_procs->rtm_support_deprecated = 0;
	disabled_procs->movbe_support = 0;
	disabled_procs->npiep1_support = 0;
	disabled_procs->dep_x87_fpu_save_support = 0;
	disabled_procs->rd_seed_support = 0;
	disabled_procs->adx_support = 0;
	disabled_procs->intel_prefetch_support = 0;
	disabled_procs->smap_support = 0;
	disabled_procs->hle_support = 0;
	disabled_procs->rtm_support = 0;
	disabled_procs->rdtscp_support = 0;
	disabled_procs->clflushopt_support = 0;
	disabled_procs->invpcid_support = 0;
	disabled_procs->ibrs_support = 0;
	disabled_procs->stibp_support = 0;
	disabled_procs->ibpb_support = 0;
	disabled_procs->unrestricted_guest_support = 0;
	disabled_procs->mdd_support = 0;
	disabled_procs->fast_short_rep_mov_support = 0;
	disabled_procs->l1dcache_flush_support = 0;
	disabled_procs->rdcl_no_support = 0;
	disabled_procs->ibrs_all_support = 0;
	disabled_procs->skip_l1df_support = 0;
	disabled_procs->ssb_no_support = 0;
	disabled_procs->rsb_a_no_support = 0;
	disabled_procs->virt_spec_ctrl_support = 0;
	disabled_procs->rd_pid_support = 0;
	disabled_procs->umip_support = 0;
	disabled_procs->mbs_no_support = 0;
	disabled_procs->mb_clear_support = 0;
	disabled_procs->taa_no_support = 0;
	disabled_procs->tsx_ctrl_support = 0;
	disabled_procs->tsc_invariant_support = 0;
	disabled_procs->rdpru_support = 0;
	disabled_procs->mbec_support = 0;
	disabled_procs->psfd_support = 0;
	disabled_procs->cet_ss_support = 0;
	disabled_procs->cet_ibt_support = 0;
	disabled_procs->vmx_exception_inject_support = 0;
	if (args.pt_flags & BIT(MSHV_PT_BIT_NESTED_VIRTUALIZATION))
		disabled_procs->nested_virt_support = 0;
	disabled_procs->fb_clear_support = 0;
	disabled_procs->gds_no_support = 0;
	disabled_procs->bhi_no_support = 0;
	disabled_procs->bhi_dis_support = 0;
	disabled_procs->btc_no_support = 0;
	disabled_procs->mitigation_ctrl_support = 0;
	disabled_procs->rfds_no_support = 0;
	disabled_procs->rfds_clear_support = 0;

	disabled_xsave->as_uint64 = U64_MAX;
	disabled_xsave->xsave_support = 0;
	disabled_xsave->xsaveopt_support = 0;
	disabled_xsave->avx_support = 0;
	disabled_xsave->xsave_comp_support = 0;
	disabled_xsave->xsave_supervisor_support = 0;
#endif

	/* Check if user provided newer struct with feature fields */
	if (args.pt_flags & BIT_ULL(MSHV_PT_BIT_CPU_AND_XSAVE_FEATURES)) {
		u64 pt_flags = args.pt_flags;
		u64 pt_isolation = args.pt_isolation;

		if (copy_from_user(&args, user_arg, sizeof(args)))
			return -EFAULT;

		if (args.pt_flags != pt_flags ||
		    args.pt_isolation != pt_isolation)
			return -EAGAIN;
		if ((args.pt_flags & ~MSHV_PT_FLAGS_MASK) ||
		    args.pt_isolation >= MSHV_PT_ISOLATION_COUNT)
			return -EINVAL;

		if (args.pt_num_cpu_fbanks > MSHV_NUM_CPU_FEATURES_BANKS ||
		    mshv_field_nonzero(args, pt_rsvd) ||
		    mshv_field_nonzero(args, pt_rsvd1))
			return -EINVAL;

		for (i = 0; i < args.pt_num_cpu_fbanks; i++)
			disabled_procs->as_uint64[i] = args.pt_cpu_fbanks[i];

#if IS_ENABLED(CONFIG_X86_64)
		disabled_xsave->as_uint64 = args.pt_disabled_xsave;
#else
		/*
		 * In practice this field is ignored on arm64, but safer to
		 * zero it in case it is ever used.
		 */
		disabled_xsave->as_uint64 = 0;

		if (mshv_field_nonzero(args, pt_rsvd2))
			return -EINVAL;
#endif
	}

	/* Only support EXO partitions */
	*pt_flags = HV_PARTITION_CREATION_FLAG_EXO_PARTITION |
		    HV_PARTITION_CREATION_FLAG_INTERCEPT_MESSAGE_PAGE_ENABLED;

	if (args.pt_flags & BIT_ULL(MSHV_PT_BIT_LAPIC))
		*pt_flags |= HV_PARTITION_CREATION_FLAG_LAPIC_ENABLED;
	if (args.pt_flags & BIT_ULL(MSHV_PT_BIT_X2APIC))
		*pt_flags |= HV_PARTITION_CREATION_FLAG_X2APIC_CAPABLE;
	if (args.pt_flags & BIT_ULL(MSHV_PT_BIT_GPA_SUPER_PAGES))
		*pt_flags |= HV_PARTITION_CREATION_FLAG_GPA_SUPER_PAGES_ENABLED;
	if (args.pt_flags & BIT(MSHV_PT_BIT_NESTED_VIRTUALIZATION))
		*pt_flags |= HV_PARTITION_CREATION_FLAG_NESTED_VIRTUALIZATION_CAPABLE;
	if (args.pt_flags & BIT(MSHV_PT_BIT_SMT_ENABLED_GUEST))
		*pt_flags |= HV_PARTITION_CREATION_FLAG_SMT_ENABLED_GUEST;

	isol_props->as_uint64 = 0;

	switch (args.pt_isolation) {
	case MSHV_PT_ISOLATION_NONE:
		isol_props->isolation_type = HV_PARTITION_ISOLATION_TYPE_NONE;
		break;
	case MSHV_PT_ISOLATION_SNP:
		isol_props->isolation_type = HV_PARTITION_ISOLATION_TYPE_SNP;
		break;
	}

	return 0;
}

static long
mshv_ioctl_create_partition(void __user *user_arg, struct device *module_dev)
{
	u64 creation_flags;
	struct hv_partition_creation_properties creation_properties;
	union hv_partition_isolation_properties isolation_properties;
	struct mshv_partition *partition;
	u64 pt_id = -1;
	long ret;

	ret = mshv_ioctl_process_pt_flags(user_arg, &creation_flags,
					  &creation_properties,
					  &isolation_properties);
	if (ret)
		return ret;

	partition = kzalloc_obj(*partition);
	if (!partition)
		return -ENOMEM;

	partition->pt_module_dev = module_dev;
	partition->isolation_type = isolation_properties.isolation_type;

	refcount_set(&partition->pt_ref_count, 1);

	mutex_init(&partition->pt_mutex);

	mutex_init(&partition->pt_irq_lock);

	init_completion(&partition->async_hypercall);
	INIT_HLIST_HEAD(&partition->irq_ack_notifier_list);

	INIT_HLIST_HEAD(&partition->pt_devices);

	spin_lock_init(&partition->pt_mem_regions_lock);
	INIT_HLIST_HEAD(&partition->pt_mem_regions);

	mshv_eventfd_init(partition);

	ret = init_srcu_struct(&partition->pt_irq_srcu);
	if (ret)
		goto free_partition;

	ret = hv_call_create_partition(creation_flags,
				       creation_properties,
				       isolation_properties,
				       &pt_id);
	if (ret)
		goto cleanup_irq_srcu;

	partition->pt_id = pt_id;

	ret = add_partition(partition);
	if (ret)
		goto delete_partition;

	ret = mshv_init_async_handler(partition);
	if (ret)
		goto remove_partition;

	ret = FD_ADD(O_CLOEXEC, anon_inode_getfile("mshv_partition",
						   &mshv_partition_fops,
						   partition, O_RDWR));
	if (ret < 0)
		goto remove_partition;

	goto out;

remove_partition:
	remove_partition(partition);
delete_partition:
	hv_call_delete_partition(partition->pt_id);
cleanup_irq_srcu:
	cleanup_srcu_struct(&partition->pt_irq_srcu);
free_partition:
	kfree(partition);
out:
	trace_mshv_create_partition(pt_id, ret);
	return ret;
}

static long mshv_dev_ioctl(struct file *filp, unsigned int ioctl,
			   unsigned long arg)
{
	struct miscdevice *misc = filp->private_data;

	switch (ioctl) {
	case MSHV_CREATE_PARTITION:
		return mshv_ioctl_create_partition((void __user *)arg,
						misc->this_device);
	case MSHV_ROOT_HVCALL:
		return mshv_ioctl_passthru_hvcall(NULL, false,
					(void __user *)arg);
	}

	return -ENOTTY;
}

static int
mshv_dev_open(struct inode *inode, struct file *filp)
{
	/* Pairs with init's release after all device state is ready. */
	return smp_load_acquire(&mshv_ready) ? 0 : -EAGAIN;
}

static int
mshv_dev_release(struct inode *inode, struct file *filp)
{
	return 0;
}

static int mshv_root_sched_online;

static const char *scheduler_type_to_string(enum hv_scheduler_type type)
{
	switch (type) {
	case HV_SCHEDULER_TYPE_LP:
		return "classic scheduler without SMT";
	case HV_SCHEDULER_TYPE_LP_SMT:
		return "classic scheduler with SMT";
	case HV_SCHEDULER_TYPE_CORE_SMT:
		return "core scheduler";
	case HV_SCHEDULER_TYPE_ROOT:
		return "root scheduler";
	default:
		return "unknown scheduler";
	};
}

static int __init l1vh_retrieve_scheduler_type(enum hv_scheduler_type *out)
{
	u64 integrated_sched_enabled;
	int ret;

	*out = HV_SCHEDULER_TYPE_CORE_SMT;

	if (!mshv_root.vmm_caps.vmm_enable_integrated_scheduler)
		return 0;

	ret = hv_call_get_partition_property_ex(HV_PARTITION_ID_SELF,
						HV_PARTITION_PROPERTY_INTEGRATED_SCHEDULER_ENABLED,
						0, &integrated_sched_enabled,
						sizeof(integrated_sched_enabled));
	if (ret)
		return ret;

	if (integrated_sched_enabled)
		*out = HV_SCHEDULER_TYPE_ROOT;

	return 0;
}

/* TODO move this to hv_common.c when needed outside */
static int __init hv_retrieve_scheduler_type(enum hv_scheduler_type *out)
{
	struct hv_input_get_system_property *input;
	struct hv_output_get_system_property *output;
	unsigned long flags;
	u64 status;

	local_irq_save(flags);
	input = *this_cpu_ptr(hyperv_pcpu_input_arg);
	output = *this_cpu_ptr(hyperv_pcpu_output_arg);

	memset(input, 0, sizeof(*input));
	memset(output, 0, sizeof(*output));
	input->property_id = HV_SYSTEM_PROPERTY_SCHEDULER_TYPE;

	status = hv_do_hypercall(HVCALL_GET_SYSTEM_PROPERTY, input, output);
	if (!hv_result_success(status)) {
		local_irq_restore(flags);
		pr_err("%s: %s\n", __func__, hv_result_to_string(status));
		return hv_result_to_errno(status);
	}

	*out = output->scheduler_type;
	local_irq_restore(flags);

	return 0;
}

/* Retrieve and stash the supported scheduler type */
static int __init mshv_retrieve_scheduler_type(struct device *dev)
{
	int ret;

	if (hv_l1vh_partition())
		ret = l1vh_retrieve_scheduler_type(&hv_scheduler_type);
	else
		ret = hv_retrieve_scheduler_type(&hv_scheduler_type);
	if (ret)
		return ret;

	dev_info(dev, "Hypervisor using %s\n",
		 scheduler_type_to_string(hv_scheduler_type));

	switch (hv_scheduler_type) {
	case HV_SCHEDULER_TYPE_CORE_SMT:
	case HV_SCHEDULER_TYPE_LP_SMT:
	case HV_SCHEDULER_TYPE_ROOT:
	case HV_SCHEDULER_TYPE_LP:
		/* Supported scheduler, nothing to do */
		break;
	default:
		dev_err(dev, "unsupported scheduler 0x%x, bailing.\n",
			hv_scheduler_type);
		return -EOPNOTSUPP;
	}

	return 0;
}

static int mshv_root_scheduler_init(unsigned int cpu)
{
	void **inputarg, **outputarg, *p;

	inputarg = (void **)this_cpu_ptr(root_scheduler_input);
	outputarg = (void **)this_cpu_ptr(root_scheduler_output);

	/* Allocate two consecutive pages. One for input, one for output. */
	p = kmalloc_array(2, HV_HYP_PAGE_SIZE, GFP_KERNEL);
	if (!p)
		return -ENOMEM;

	*inputarg = p;
	*outputarg = (char *)p + HV_HYP_PAGE_SIZE;

	return 0;
}

static int mshv_root_scheduler_cleanup(unsigned int cpu)
{
	void *p, **inputarg, **outputarg;

	inputarg = (void **)this_cpu_ptr(root_scheduler_input);
	outputarg = (void **)this_cpu_ptr(root_scheduler_output);

	p = *inputarg;

	*inputarg = NULL;
	*outputarg = NULL;

	kfree(p);

	return 0;
}

/* Must be called after retrieving the scheduler type */
#ifdef CONFIG_X86_64
static const char *hv_snp_status_to_string(enum hv_snp_status status)
{
	switch (status) {
	case HV_SNP_STATUS_NONE:
		return "not available";
	case HV_SNP_STATUS_AVAILABLE:
		return "available";
	case HV_SNP_STATUS_INCOMPATIBLE:
		return "incompatible";
	case HV_SNP_STATUS_PSP_UNAVAILABLE:
		return "PSP unavailable";
	case HV_SNP_STATUS_PSP_INIT_FAILED:
		return "PSP init failed";
	case HV_SNP_STATUS_PSP_BAD_FW_VERSION:
		return "bad PSP firmware version";
	case HV_SNP_STATUS_BAD_CONFIGURATION:
		return "bad configuration";
	case HV_SNP_STATUS_PSP_FW_UPDATE_IN_PROGRESS:
		return "PSP firmware update in progress";
	case HV_SNP_STATUS_PSP_RB_INIT_FAILED:
		return "PSP ring buffer init failed";
	case HV_SNP_STATUS_PSP_PLATFORM_STATUS_FAILED:
		return "PSP platform status failed";
	case HV_SNP_STATUS_PSP_INIT_LATE_FAILED:
		return "PSP late init failed";
	default:
		return "unknown";
	}
}

static void mshv_print_max_sev_snp_partitions(struct device *dev)
{
	struct hv_input_get_system_property *input;
	struct hv_output_get_system_property *output;
	unsigned long flags;
	u64 snp_partition_count = 0;
	u64 status;

	local_irq_save(flags);
	input = *this_cpu_ptr(hyperv_pcpu_input_arg);
	output = *this_cpu_ptr(hyperv_pcpu_output_arg);

	memset(input, 0, sizeof(*input));
	input->property_id = HV_DYNAMIC_PROCESSOR_FEATURE_PROPERTY;
	input->hv_processor_feature =
		HV_X64_DYNAMIC_PROCESSOR_FEATURE_MAX_ENCRYPTED_PARTITIONS;

	status = hv_do_hypercall(HVCALL_GET_SYSTEM_PROPERTY, input, output);
	if (hv_result_success(status))
		snp_partition_count = output->hv_processor_feature_value;
	local_irq_restore(flags);
	if (!hv_result_success(status)) {
		dev_warn(dev, "Failed to get max SNP partitions: %s\n",
			 hv_result_to_string(status));
		return;
	}

	dev_info(dev, "Maximum supported SEV-SNP partitions are: %llu\n",
		 snp_partition_count);
}

static void __init mshv_check_sev_snp_support(struct device *dev)
{
	struct hv_input_get_system_property *input;
	struct hv_output_get_system_property *output;
	unsigned long flags;
	enum hv_snp_status snp_status = HV_SNP_STATUS_NONE;
	u64 status;

	local_irq_save(flags);
	input = *this_cpu_ptr(hyperv_pcpu_input_arg);
	output = *this_cpu_ptr(hyperv_pcpu_output_arg);

	memset(input, 0, sizeof(*input));
	input->property_id = HV_DYNAMIC_PROCESSOR_FEATURE_PROPERTY;
	input->hv_processor_feature =
		HV_X64_DYNAMIC_PROCESSOR_FEATURE_SNP_STATUS;

	status = hv_do_hypercall(HVCALL_GET_SYSTEM_PROPERTY, input, output);
	if (hv_result_success(status))
		snp_status = output->hv_processor_feature_value;
	local_irq_restore(flags);
	if (!hv_result_success(status)) {
		/* L1VH parents reject this property query. */
		dev_info(dev, "SEV-SNP support is not available\n");
		return;
	}

	dev_info(dev, "SEV-SNP support status: %s (%u)\n",
		 hv_snp_status_to_string(snp_status), snp_status);

	if (snp_status == HV_SNP_STATUS_AVAILABLE)
		mshv_print_max_sev_snp_partitions(dev);
}
#else
static void __init mshv_check_sev_snp_support(struct device *dev) {}
#endif

static int
root_scheduler_init(struct device *dev)
{
	int ret;

	if (hv_scheduler_type != HV_SCHEDULER_TYPE_ROOT)
		return 0;

	root_scheduler_input = alloc_percpu(void *);
	root_scheduler_output = alloc_percpu(void *);

	if (!root_scheduler_input || !root_scheduler_output) {
		dev_err(dev, "Failed to allocate root scheduler buffers\n");
		ret = -ENOMEM;
		goto out;
	}

	ret = cpuhp_setup_state(CPUHP_AP_ONLINE_DYN, "mshv_root_sched",
				mshv_root_scheduler_init,
				mshv_root_scheduler_cleanup);

	if (ret < 0) {
		dev_err(dev, "Failed to setup root scheduler state: %i\n", ret);
		goto out;
	}

	mshv_root_sched_online = ret;

	return 0;

out:
	free_percpu(root_scheduler_input);
	free_percpu(root_scheduler_output);
	return ret;
}

static void
root_scheduler_deinit(void)
{
	if (hv_scheduler_type != HV_SCHEDULER_TYPE_ROOT)
		return;

	cpuhp_remove_state(mshv_root_sched_online);
	free_percpu(root_scheduler_input);
	free_percpu(root_scheduler_output);
}

static int __init mshv_init_vmm_caps(struct device *dev)
{
	int ret;

	ret = hv_call_get_partition_property_ex(HV_PARTITION_ID_SELF,
						HV_PARTITION_PROPERTY_VMM_CAPABILITIES,
						0, &mshv_root.vmm_caps,
						sizeof(mshv_root.vmm_caps));
	if (ret && hv_l1vh_partition()) {
		dev_err(dev, "Failed to get VMM capabilities: %d\n", ret);
		return ret;
	}

	dev_dbg(dev, "vmm_caps = %#llx\n", mshv_root.vmm_caps.as_uint64[0]);

	return 0;
}

static int __init mshv_parent_partition_init(void)
{
	int ret;
	struct device *dev;
	union hv_hypervisor_version_info version_info;

	if (!hv_parent_partition() || is_kdump_kernel())
		return -ENODEV;

	if (hv_get_hypervisor_version(&version_info))
		return -ENODEV;

	ret = misc_register(&mshv_dev);
	if (ret)
		return ret;

	dev = mshv_dev.this_device;

	if (version_info.build_number < MSHV_HV_MIN_VERSION ||
	    version_info.build_number > MSHV_HV_MAX_VERSION) {
		dev_err(dev, "Running on unvalidated Hyper-V version\n");
		dev_err(dev, "Versions: current: %u  min: %u  max: %u\n",
			version_info.build_number, MSHV_HV_MIN_VERSION,
			MSHV_HV_MAX_VERSION);
	}

	ret = mshv_synic_init(dev);
	if (ret)
		goto device_deregister;

	ret = mshv_init_vmm_caps(dev);
	if (ret)
		goto synic_cleanup;

	ret = mshv_retrieve_scheduler_type(dev);
	if (ret)
		goto synic_cleanup;

	mshv_check_sev_snp_support(dev);

	ret = root_scheduler_init(dev);
	if (ret)
		goto synic_cleanup;

	ret = mshv_debugfs_init();
	if (ret)
		goto deinit_root_scheduler;

	ret = mshv_irqfd_wq_init();
	if (ret)
		goto exit_debugfs;

	spin_lock_init(&mshv_root.pt_ht_lock);
	hash_init(mshv_root.pt_htable);

	hv_setup_mshv_handler(mshv_isr);
	/* Publish all initialized state before accepting device opens. */
	smp_store_release(&mshv_ready, true);

	return 0;

exit_debugfs:
	mshv_debugfs_exit();
deinit_root_scheduler:
	root_scheduler_deinit();
synic_cleanup:
	mshv_synic_exit();
device_deregister:
	misc_deregister(&mshv_dev);
	return ret;
}

static void __exit mshv_parent_partition_exit(void)
{
	WRITE_ONCE(mshv_ready, false);
	hv_setup_mshv_handler(NULL);
	mshv_port_table_fini();
	mshv_debugfs_exit();
	misc_deregister(&mshv_dev);
	mshv_irqfd_wq_cleanup();
	root_scheduler_deinit();
	mshv_synic_exit();
}

module_init(mshv_parent_partition_init);
module_exit(mshv_parent_partition_exit);
