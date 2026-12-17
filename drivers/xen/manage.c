// SPDX-License-Identifier: GPL-2.0-only
/*
 * Handle extern requests for shutdown, reboot and sysrq
 */

#define pr_fmt(fmt) "xen:" KBUILD_MODNAME ": " fmt

#include <linux/kernel.h>
#include <linux/err.h>
#include <linux/slab.h>
#include <linux/reboot.h>
#include <linux/sysrq.h>
#include <linux/stop_machine.h>
#include <linux/suspend.h>
#include <linux/freezer.h>
#include <linux/syscore_ops.h>
#include <linux/export.h>
#include <linux/jiffies.h>
#include <linux/platform_device.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

#include <xen/xen.h>
#include <xen/xenbus.h>
#include <xen/grant_table.h>
#include <xen/events.h>
#include <xen/hvc-console.h>
#include <xen/page.h>
#include <xen/xen-ops.h>

#include <asm/xen/hypercall.h>
#include <asm/xen/hypervisor.h>

enum shutdown_state {
	SHUTDOWN_INVALID = -1,
	SHUTDOWN_POWEROFF = 0,
	SHUTDOWN_SUSPEND = 2,
	/* Code 3 is SHUTDOWN_CRASH, which we don't use because the domain can only
	   report a crash, not be instructed to crash!
	   HALT is the same as POWEROFF, as far as we're concerned.  The tools use
	   the distinction when we return the reason code to them.  */
	 SHUTDOWN_HALT = 4,
};

/* Ignore multiple shutdown requests. */
static enum shutdown_state shutting_down = SHUTDOWN_INVALID;

struct suspend_info {
	int cancelled;
};

static RAW_NOTIFIER_HEAD(xen_resume_notifier);

void xen_resume_notifier_register(struct notifier_block *nb)
{
	raw_notifier_chain_register(&xen_resume_notifier, nb);
}
EXPORT_SYMBOL_GPL(xen_resume_notifier_register);

#ifdef CONFIG_HIBERNATE_CALLBACKS
static int xen_suspend(void *data)
{
	struct suspend_info *si = data;
	int err;

	BUG_ON(!irqs_disabled());

	err = syscore_suspend();
	if (err) {
		pr_err("%s: system core suspend failed: %d\n", __func__, err);
		return err;
	}

	gnttab_suspend();
	xen_manage_runstate_time(-1);
	xen_arch_pre_suspend();

	si->cancelled = HYPERVISOR_suspend(xen_pv_domain()
                                           ? virt_to_gfn(xen_start_info)
                                           : 0);

	xen_arch_post_suspend(si->cancelled);
	xen_manage_runstate_time(si->cancelled ? 1 : 0);
	gnttab_resume();

	if (!si->cancelled) {
		xen_irq_resume();
		xen_timer_resume();
	}

	syscore_resume();

	return 0;
}

static void do_suspend(void)
{
	int err;
	struct suspend_info si;

	shutting_down = SHUTDOWN_SUSPEND;

	if (!mutex_trylock(&system_transition_mutex))
	{
		pr_err("%s: failed to take system_transition_mutex\n", __func__);
		goto out;
	}

	err = freeze_processes();
	if (err) {
		pr_err("%s: freeze processes failed %d\n", __func__, err);
		goto out_unlock;
	}

	err = freeze_kernel_threads();
	if (err) {
		pr_err("%s: freeze kernel threads failed %d\n", __func__, err);
		goto out_thaw;
	}

	err = dpm_suspend_start(PMSG_FREEZE);
	if (err) {
		pr_err("%s: dpm_suspend_start %d\n", __func__, err);
		goto out_resume_end;
	}

	printk(KERN_DEBUG "suspending xenstore...\n");
	xs_suspend();

	err = dpm_suspend_end(PMSG_FREEZE);
	if (err) {
		pr_err("dpm_suspend_end failed: %d\n", err);
		si.cancelled = 0;
		goto out_resume;
	}

	xen_arch_suspend();

	si.cancelled = 1;

	err = stop_machine(xen_suspend, &si, cpumask_of(0));

	/* Resume console as early as possible. */
	if (!si.cancelled)
		xen_console_resume();

	raw_notifier_call_chain(&xen_resume_notifier, 0, NULL);

	xen_arch_resume();

	dpm_resume_start(si.cancelled ? PMSG_THAW : PMSG_RESTORE);

	if (err) {
		pr_err("failed to start xen_suspend: %d\n", err);
		si.cancelled = 1;
	}

out_resume:
	if (!si.cancelled)
		xs_resume();
	else
		xs_suspend_cancel();

out_resume_end:
	dpm_resume_end(si.cancelled ? PMSG_THAW : PMSG_RESTORE);

out_thaw:
	thaw_processes();
out_unlock:
	mutex_unlock(&system_transition_mutex);
out:
	shutting_down = SHUTDOWN_INVALID;
}
#endif	/* CONFIG_HIBERNATE_CALLBACKS */

struct shutdown_handler {
#define SHUTDOWN_CMD_SIZE 11
	const char command[SHUTDOWN_CMD_SIZE];
	bool flag;
	void (*cb)(void);
};

/*
 * Optional delegation of toolstack initiated poweroff/reboot requests to
 * userspace.  When enabled via sysfs, a KOBJ_CHANGE uevent carrying
 * XEN_SHUTDOWN=poweroff or XEN_SHUTDOWN=reboot is emitted on the
 * xen-shutdown platform device instead of running the orderly shutdown
 * helpers.  A fallback timer performs the orderly shutdown if userspace has
 * not initiated a system poweroff/reboot before it expires.
 */
#define XEN_SHUTDOWN_TIMEOUT_DEFAULT	30	/* seconds */
#define XEN_SHUTDOWN_TIMEOUT_MAX	3600	/* seconds */

enum xen_shutdown_action {
	XEN_SHUTDOWN_ACTION_POWEROFF,
	XEN_SHUTDOWN_ACTION_REBOOT,
};

static struct platform_device *xen_shutdown_pdev;
static bool userspace_shutdown;
static unsigned int userspace_shutdown_timeout = XEN_SHUTDOWN_TIMEOUT_DEFAULT;
static enum xen_shutdown_action pending_shutdown_action;

static void xen_shutdown_fallback_fn(struct work_struct *work)
{
	enum xen_shutdown_action action = READ_ONCE(pending_shutdown_action);

	pr_warn("userspace did not complete %s within %us, falling back to kernel\n",
		action == XEN_SHUTDOWN_ACTION_REBOOT ? "reboot" : "poweroff",
		READ_ONCE(userspace_shutdown_timeout));

	if (action == XEN_SHUTDOWN_ACTION_REBOOT)
		orderly_reboot();
	else
		orderly_poweroff(true);
}

static DECLARE_DELAYED_WORK(xen_shutdown_fallback_work,
			    xen_shutdown_fallback_fn);

static ssize_t userspace_shutdown_show(struct device *dev,
				       struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", READ_ONCE(userspace_shutdown));
}

static ssize_t userspace_shutdown_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	bool val;
	int ret;

	ret = kstrtobool(buf, &val);
	if (ret)
		return ret;

	WRITE_ONCE(userspace_shutdown, val);
	return count;
}
static DEVICE_ATTR_RW(userspace_shutdown);

static ssize_t userspace_shutdown_timeout_show(struct device *dev,
					       struct device_attribute *attr,
					       char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(userspace_shutdown_timeout));
}

static ssize_t userspace_shutdown_timeout_store(struct device *dev,
						struct device_attribute *attr,
						const char *buf, size_t count)
{
	unsigned int val;
	int ret;

	ret = kstrtouint(buf, 10, &val);
	if (ret)
		return ret;

	if (val < 1 || val > XEN_SHUTDOWN_TIMEOUT_MAX)
		return -EINVAL;

	WRITE_ONCE(userspace_shutdown_timeout, val);
	return count;
}
static DEVICE_ATTR_RW(userspace_shutdown_timeout);

static struct attribute *xen_shutdown_attrs[] = {
	&dev_attr_userspace_shutdown.attr,
	&dev_attr_userspace_shutdown_timeout.attr,
	NULL
};
ATTRIBUTE_GROUPS(xen_shutdown);

/*
 * Returns true if the request has been handed over to userspace, false if
 * the caller should carry out the shutdown itself.
 */
static bool xen_shutdown_to_userspace(enum xen_shutdown_action action)
{
	char *envp[2];
	int ret;

	if (!READ_ONCE(userspace_shutdown) || !xen_shutdown_pdev)
		return false;

	/* Requests are only delegated while the system is fully running. */
	if (system_state != SYSTEM_RUNNING)
		return false;

	/*
	 * A delegated request is already in flight: ignore further requests
	 * rather than re-arming the timer or changing the pending action.
	 * Callers are serialised by the xenwatch thread, so the check and
	 * the scheduling below cannot race with each other.
	 */
	if (delayed_work_pending(&xen_shutdown_fallback_work))
		return true;

	WRITE_ONCE(pending_shutdown_action, action);
	schedule_delayed_work(&xen_shutdown_fallback_work,
			      secs_to_jiffies(READ_ONCE(userspace_shutdown_timeout)));

	envp[0] = action == XEN_SHUTDOWN_ACTION_REBOOT ?
		  "XEN_SHUTDOWN=reboot" : "XEN_SHUTDOWN=poweroff";
	envp[1] = NULL;

	ret = kobject_uevent_env(&xen_shutdown_pdev->dev.kobj, KOBJ_CHANGE, envp);
	if (ret) {
		pr_err("failed to emit shutdown uevent (%d), using kernel shutdown\n",
		       ret);
		cancel_delayed_work_sync(&xen_shutdown_fallback_work);
		return false;
	}

	return true;
}

static int xen_shutdown_register_device(void)
{
	struct platform_device *pdev;
	int ret;

	if (xen_shutdown_pdev)
		return 0;

	pdev = platform_device_alloc("xen-shutdown", PLATFORM_DEVID_NONE);
	if (!pdev)
		return -ENOMEM;

	/* Attributes must exist before the KOBJ_ADD uevent is sent. */
	pdev->dev.groups = xen_shutdown_groups;

	ret = platform_device_add(pdev);
	if (ret) {
		platform_device_put(pdev);
		return ret;
	}

	xen_shutdown_pdev = pdev;
	return 0;
}

static int poweroff_nb(struct notifier_block *cb, unsigned long code, void *unused)
{
	switch (code) {
	case SYS_DOWN:
	case SYS_HALT:
	case SYS_POWER_OFF:
		shutting_down = SHUTDOWN_POWEROFF;
		/*
		 * The system is going down, so a request delegated to
		 * userspace has been acted upon: drop the fallback.
		 * SYS_RESTART is an alias of SYS_DOWN and is covered above.
		 */
		cancel_delayed_work(&xen_shutdown_fallback_work);
		break;
	default:
		break;
	}
	return NOTIFY_DONE;
}
static void do_poweroff(void)
{
	switch (system_state) {
	case SYSTEM_BOOTING:
	case SYSTEM_SCHEDULING:
		orderly_poweroff(true);
		break;
	case SYSTEM_RUNNING:
		if (xen_shutdown_to_userspace(XEN_SHUTDOWN_ACTION_POWEROFF))
			break;
		orderly_poweroff(false);
		break;
	default:
		/* Don't do it when we are halting/rebooting. */
		pr_info("Ignoring Xen toolstack shutdown.\n");
		break;
	}
}

static void do_reboot(void)
{
	shutting_down = SHUTDOWN_POWEROFF; /* ? */
	if (xen_shutdown_to_userspace(XEN_SHUTDOWN_ACTION_REBOOT))
		return;
	orderly_reboot();
}

static const struct shutdown_handler shutdown_handlers[] = {
	{ "poweroff",	true,	do_poweroff },
	{ "halt",	false,	do_poweroff },
	{ "reboot",	true,	do_reboot   },
#ifdef CONFIG_HIBERNATE_CALLBACKS
	{ "suspend",	true,	do_suspend  },
#endif
};

static void shutdown_handler(struct xenbus_watch *watch,
			     const char *path, const char *token)
{
	char *str;
	struct xenbus_transaction xbt;
	int err;
	int idx;

	if (shutting_down != SHUTDOWN_INVALID)
		return;

 again:
	err = xenbus_transaction_start(&xbt);
	if (err)
		return;

	str = (char *)xenbus_read(xbt, "control", "shutdown", NULL);
	/* Ignore read errors and empty reads. */
	if (XENBUS_IS_ERR_READ(str)) {
		xenbus_transaction_end(xbt, 1);
		return;
	}

	for (idx = 0; idx < ARRAY_SIZE(shutdown_handlers); idx++) {
		if (strcmp(str, shutdown_handlers[idx].command) == 0)
			break;
	}

	/* Only acknowledge commands which we are prepared to handle. */
	if (idx < ARRAY_SIZE(shutdown_handlers))
		xenbus_write(xbt, "control", "shutdown", "");

	err = xenbus_transaction_end(xbt, 0);
	if (err == -EAGAIN) {
		kfree(str);
		goto again;
	}

	if (idx < ARRAY_SIZE(shutdown_handlers)) {
		shutdown_handlers[idx].cb();
	} else {
		pr_info("Ignoring shutdown request: %s\n", str);
		shutting_down = SHUTDOWN_INVALID;
	}

	kfree(str);
}

#ifdef CONFIG_MAGIC_SYSRQ
static void sysrq_handler(struct xenbus_watch *watch, const char *path,
			  const char *token)
{
	char sysrq_key = '\0';
	struct xenbus_transaction xbt;
	int err;

 again:
	err = xenbus_transaction_start(&xbt);
	if (err)
		return;
	err = xenbus_scanf(xbt, "control", "sysrq", "%c", &sysrq_key);
	if (err < 0) {
		/*
		 * The Xenstore watch fires directly after registering it and
		 * after a suspend/resume cycle. So ENOENT is no error but
		 * might happen in those cases. ERANGE is observed when we get
		 * an empty value (''), this happens when we acknowledge the
		 * request by writing '\0' below.
		 */
		if (err != -ENOENT && err != -ERANGE)
			pr_err("Error %d reading sysrq code in control/sysrq\n",
			       err);
		xenbus_transaction_end(xbt, 1);
		return;
	}

	if (sysrq_key != '\0') {
		err = xenbus_printf(xbt, "control", "sysrq", "%c", '\0');
		if (err) {
			pr_err("%s: Error %d writing sysrq in control/sysrq\n",
			       __func__, err);
			xenbus_transaction_end(xbt, 1);
			return;
		}
	}

	err = xenbus_transaction_end(xbt, 0);
	if (err == -EAGAIN)
		goto again;

	if (sysrq_key != '\0')
		handle_sysrq(sysrq_key);
}

static struct xenbus_watch sysrq_watch = {
	.node = "control/sysrq",
	.callback = sysrq_handler
};
#endif

static struct xenbus_watch shutdown_watch = {
	.node = "control/shutdown",
	.callback = shutdown_handler
};

static struct notifier_block xen_reboot_nb = {
	.notifier_call = poweroff_nb,
};

static int setup_shutdown_watcher(void)
{
	int err;
	int idx;
#define FEATURE_PATH_SIZE (SHUTDOWN_CMD_SIZE + sizeof("feature-"))
	char node[FEATURE_PATH_SIZE];

	err = register_xenbus_watch(&shutdown_watch);
	if (err) {
		pr_err("Failed to set shutdown watcher\n");
		return err;
	}

#ifdef CONFIG_MAGIC_SYSRQ
	err = register_xenbus_watch(&sysrq_watch);
	if (err) {
		pr_err("Failed to set sysrq watcher\n");
		goto err_unregister_shutdown;
	}
#endif

	for (idx = 0; idx < ARRAY_SIZE(shutdown_handlers); idx++) {
		if (!shutdown_handlers[idx].flag)
			continue;
		snprintf(node, FEATURE_PATH_SIZE, "feature-%s",
			 shutdown_handlers[idx].command);
		err = xenbus_printf(XBT_NIL, "control", node, "%u", 1);
		if (err) {
			pr_err("%s: Error %d writing %s\n", __func__,
				err, node);
			goto err_remove_features;
		}
	}

	return 0;

err_remove_features:
	while (--idx >= 0) {
		if (!shutdown_handlers[idx].flag)
			continue;
		snprintf(node, FEATURE_PATH_SIZE, "feature-%s",
			 shutdown_handlers[idx].command);
		xenbus_rm(XBT_NIL, "control", node);
	}
#ifdef CONFIG_MAGIC_SYSRQ
	unregister_xenbus_watch(&sysrq_watch);
err_unregister_shutdown:
#endif
	unregister_xenbus_watch(&shutdown_watch);
	return err;
}

static int shutdown_event(struct notifier_block *notifier,
			  unsigned long event,
			  void *data)
{
	setup_shutdown_watcher();
	return NOTIFY_DONE;
}

int xen_setup_shutdown_event(void)
{
	static struct notifier_block xenstore_notifier = {
		.notifier_call = shutdown_event
	};

	if (!xen_domain())
		return -ENODEV;

	/*
	 * The xen-shutdown device is only needed by guests. In dom0 the
	 * toolstack shutdown path is not a userspace-delegated request.
	 */
	if (!xen_initial_domain()) {
		int ret = xen_shutdown_register_device();

		/* Not fatal: shutdown requests are handled in-kernel. */
		if (ret)
			pr_warn("failed to register xen-shutdown device (%d)\n",
				ret);
	}

	register_xenstore_notifier(&xenstore_notifier);
	register_reboot_notifier(&xen_reboot_nb);

	return 0;
}
EXPORT_SYMBOL_GPL(xen_setup_shutdown_event);

subsys_initcall(xen_setup_shutdown_event);
