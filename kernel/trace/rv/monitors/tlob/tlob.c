// SPDX-License-Identifier: GPL-2.0
/*
 * tlob (task latency over budget) RV monitor.
 *
 * A per-task hybrid automaton that checks a task's elapsed time against
 * a configurable budget across a user-delimited code section.
 */
#include <linux/ftrace.h>
#include <linux/tracepoint.h>
#include <linux/ctype.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/init.h>
#include <linux/rv.h>
#include <linux/namei.h>
#include <linux/security.h>
#include <rv/instrumentation.h>
#include <rv/rv_uprobe.h>
#include <rv.h>

#define MODULE_NAME "tlob"

#include <rv_trace.h>
#include <trace/events/sched.h>
#include "tlob.h"

/*
 * One registered uprobe pair. Multiple bindings can be active simultaneously
 * on different binaries or on disjoint ranges of the same binary.
 */
struct tlob_uprobe_binding {
	struct list_head		list;
	char				name[TLOB_MAX_NAME];
	char				binpath[TLOB_MAX_PATH];
	loff_t				offset_start;
	loff_t				offset_stop;
	u64				threshold_ns;
	struct path			path;
	struct rv_uprobe		start_probe;
	struct rv_uprobe		stop_probe;
};

/*
 * Per-task monitoring record, embedded directly in struct da_monitor_storage
 * via DA_OBJ_EMBEDDED_TYPE. Allocated and freed with the storage.
 */
struct tlob_record {
	u64				threshold_ns;
	struct tlob_uprobe_binding	*binding;
};

#define DA_OBJ_EMBEDDED_TYPE struct tlob_record
#define RV_MON_TYPE RV_MON_PER_OBJ
#define HA_TIMER_TYPE HA_TIMER_HRTIMER
#define DA_MON_POOL_SIZE TLOB_MAX_MONITORED
#define EVENT_NONE_LBL "budget_exceeded"

#include <rv/ha_monitor.h>

#define BUDGET_NS(ha_mon) (ha_get_target(ha_mon)->threshold_ns)

static u64 ha_get_env(struct ha_monitor *ha_mon, enum envs_tlob env,
		      u64 time_ns)
{
	if (env == clk_elapsed_tlob)
		return ha_get_clk_ns(ha_mon, env, time_ns);
	return ENV_INVALID_VALUE;
}

static void ha_reset_env(struct ha_monitor *ha_mon, enum envs_tlob env,
			 u64 time_ns)
{
	if (env == clk_elapsed_tlob)
		ha_reset_clk_ns(ha_mon, env, time_ns);
}

static inline bool ha_verify_invariants(struct ha_monitor *ha_mon,
					enum states curr_state,
					enum events event,
					enum states next_state,
					u64 time_ns)
{
	if (curr_state == stopped_tlob)
		return true;

	return ha_check_invariant_ns(ha_mon, clk_elapsed_tlob, time_ns,
				     BUDGET_NS(ha_mon));
}

static inline bool ha_verify_guards(struct ha_monitor *ha_mon,
				    enum states curr_state, enum events event,
				    enum states next_state, u64 time_ns)
{
	bool res = true;

	if (curr_state == stopped_tlob && event == start_tlob)
		ha_reset_env(ha_mon, clk_elapsed_tlob, time_ns);
	return res;
}

static inline void ha_setup_invariants(struct ha_monitor *ha_mon,
				       enum states curr_state,
				       enum events event,
				       enum states next_state,
				       u64 time_ns)
{
	if (next_state == curr_state)
		return;

	/*
	 * Only a start arms the timer.  Other transitions keep the anchor,
	 * so the timer still points at the right expiry; re-arming it
	 * would just take the hrtimer base lock on every scheduler event.
	 */
	if (event == start_tlob)
		ha_start_timer_ns(ha_mon, clk_elapsed_tlob, BUDGET_NS(ha_mon),
				  time_ns);
	else if (next_state == stopped_tlob)
		ha_cancel_timer(ha_mon);
}

static bool ha_verify_constraint(struct ha_monitor *ha_mon,
				 enum states curr_state, enum events event,
				 enum states next_state, u64 time_ns)
{
	if (!ha_verify_invariants(ha_mon, curr_state, event, next_state, time_ns))
		return false;

	if (!ha_verify_guards(ha_mon, curr_state, event, next_state, time_ns))
		return false;

	ha_setup_invariants(ha_mon, curr_state, event, next_state, time_ns);

	return true;
}

static LIST_HEAD(tlob_uprobe_list);
static DEFINE_MUTEX(tlob_uprobe_mutex);
/* Serialises da_monitor_ht writers: storage creation and destruction. */
static DEFINE_SPINLOCK(tlob_storage_lock);

static void tlob_start_task(struct task_struct *task, u64 threshold_ns,
			    struct tlob_uprobe_binding *binding)
{
	struct tlob_record init_rec = {
		.threshold_ns = threshold_ns,
		.binding = binding,
	};
	struct da_monitor *da_mon;

	if (!da_monitor_enabled())
		return;

	scoped_guard(rcu) {
		da_mon = da_get_monitor(task->pid, NULL);
		if (da_mon) {
			struct tlob_record *rec = da_get_target(da_mon);

			/* An open window keeps its budget until it ends. */
			if (!da_monitoring(da_mon) ||
			    da_state_of(READ_ONCE(da_mon->curr_state)) ==
			    stopped_tlob) {
				WRITE_ONCE(rec->threshold_ns, threshold_ns);
				WRITE_ONCE(rec->binding, binding);
			}
		}
	}

	if (da_mon) {
		da_handle_start_run_event(task->pid, &init_rec, start_tlob);
		return;
	}

	guard(spinlock)(&tlob_storage_lock);
	da_handle_start_run_event(task->pid, &init_rec, start_tlob);
}

static void tlob_stop_task(struct task_struct *task)
{
	da_handle_event(task->pid, NULL, stop_tlob);
}

static void handle_sched_switch(void *data, bool preempt,
				struct task_struct *prev,
				struct task_struct *next,
				unsigned int prev_state)
{
	if (!preempt && prev_state != TASK_RUNNING)
		da_handle_event(prev->pid, NULL, sleep_tlob);
	else
		da_handle_event(prev->pid, NULL, preempt_tlob);

	da_handle_event(next->pid, NULL, switch_in_tlob);
}

static void handle_sched_wakeup(void *data, struct task_struct *p)
{
	da_handle_event(p->pid, NULL, wakeup_tlob);
}

static void handle_sched_process_exit(void *data, struct task_struct *p,
				      bool group_dead)
{
	scoped_guard(rcu)
		if (!da_get_monitor(p->pid, NULL))
			return;

	guard(spinlock)(&tlob_storage_lock);
	da_destroy_storage(p->pid);
}

static int tlob_uprobe_entry_handler(struct uprobe_consumer *self,
				     struct pt_regs *regs, __u64 *data)
{
	struct tlob_uprobe_binding *b =
		container_of(self, struct tlob_uprobe_binding, start_probe.uc);

	tlob_start_task(current, b->threshold_ns, b);
	return 0;
}

static int tlob_uprobe_stop_handler(struct uprobe_consumer *self,
				    struct pt_regs *regs, __u64 *data)
{
	tlob_stop_task(current);
	return 0;
}

/*
 * tlob_release_binding - stop tracking windows opened by @binding
 *
 * Reset in-flight monitors whose binding has been unregistered, and clear
 * the record owner so a subsequent START can reuse the slot.
 *
 * Runs after rv_uprobe_unregister_sync(), so no handler of @binding is
 * still running.
 */
static void tlob_release_binding(struct tlob_uprobe_binding *binding)
{
	struct da_monitor_storage *mon_storage;
	int bkt;

	guard(rcu)();
	hash_for_each_rcu(da_monitor_ht, bkt, mon_storage, node) {
		struct tlob_record *rec = da_get_target(&mon_storage->rv.da_mon);

		if (rec && READ_ONCE(rec->binding) == binding) {
			WRITE_ONCE(rec->binding, NULL);
			da_monitor_reset(&mon_storage->rv.da_mon);
		}
	}
}

static void tlob_unbind(struct tlob_uprobe_binding *b)
{
	rv_uprobe_unregister_nosync(&b->start_probe);
	rv_uprobe_unregister_nosync(&b->stop_probe);
	rv_uprobe_unregister_sync();

	tlob_release_binding(b);

	path_put(&b->path);
}

static int tlob_remove_uprobe_by_name(const char *name)
{
	struct tlob_uprobe_binding *b, *tmp;

	guard(mutex)(&tlob_uprobe_mutex);

	list_for_each_entry_safe(b, tmp, &tlob_uprobe_list, list) {
		if (strcmp(b->name, name))
			continue;
		list_del(&b->list);
		tlob_unbind(b);
		kfree(b);
		return 0;
	}

	return -ENOENT;
}

static void tlob_remove_all_uprobes(void)
{
	struct tlob_uprobe_binding *b, *tmp;
	LIST_HEAD(pending);

	guard(mutex)(&tlob_uprobe_mutex);

	list_for_each_entry_safe(b, tmp, &tlob_uprobe_list, list) {
		list_move(&b->list, &pending);
		rv_uprobe_unregister_nosync(&b->start_probe);
		rv_uprobe_unregister_nosync(&b->stop_probe);
	}

	if (list_empty(&pending))
		return;

	rv_uprobe_unregister_sync();

	list_for_each_entry_safe(b, tmp, &pending, list) {
		list_del(&b->list);
		tlob_release_binding(b);
		path_put(&b->path);
		kfree(b);
	}
}

static int tlob_add_uprobe(const char *name, const char *binpath,
			   loff_t offset_start, loff_t offset_stop,
			   u64 threshold_ns)
{
	struct tlob_uprobe_binding *tmp_b;
	char pathbuf[TLOB_MAX_PATH];
	struct inode *inode;
	struct path path __free(path_put) = {};
	char *canon;
	int ret;

	guard(mutex)(&tlob_uprobe_mutex);

	struct tlob_uprobe_binding *b __free(kfree) =
		kzalloc_obj(*b, GFP_KERNEL);
	if (!b)
		return -ENOMEM;

	strscpy(b->name, name, sizeof(b->name));
	b->threshold_ns = threshold_ns;
	b->offset_start = offset_start;
	b->offset_stop  = offset_stop;

	ret = kern_path(binpath, LOOKUP_FOLLOW, &path);
	if (ret)
		return ret;

	if (!d_is_reg(path.dentry))
		return -EINVAL;

	inode = d_real_inode(path.dentry);

	/*
	 * Names are unique, and so are ranges on the same binary: a task
	 * runs one window at a time.  Ranges are normalised, so a reversed
	 * start/stop still matches.
	 */
	list_for_each_entry(tmp_b, &tlob_uprobe_list, list) {
		loff_t s1, e1, s2, e2;

		if (strcmp(tmp_b->name, name) == 0)
			return -EEXIST;
		if (!rv_uprobe_is_registered(&tmp_b->start_probe))
			continue;
		if (d_real_inode(tmp_b->path.dentry) != inode)
			continue;

		s1 = min(offset_start, offset_stop);
		e1 = max(offset_start, offset_stop);
		s2 = min(tmp_b->offset_start, tmp_b->offset_stop);
		e2 = max(tmp_b->offset_start, tmp_b->offset_stop);
		if (s1 <= e2 && s2 <= e1)
			return -EEXIST;
	}

	canon = d_path(&path, pathbuf, sizeof(pathbuf));
	if (IS_ERR(canon))
		return PTR_ERR(canon);
	strscpy(b->binpath, canon, sizeof(b->binpath));

	b->path = path;
	/* Clear @path so that it will not be freed by path_put() */
	memset(&path, 0, sizeof(path));

	b->start_probe.uc.handler = tlob_uprobe_entry_handler;
	ret = rv_uprobe_register(&b->path, offset_start, &b->start_probe);
	if (ret) {
		path_put(&b->path);
		return ret;
	}

	b->stop_probe.uc.handler = tlob_uprobe_stop_handler;
	ret = rv_uprobe_register(&b->path, offset_stop, &b->stop_probe);
	if (ret) {
		tlob_unbind(b);
		return ret;
	}

	list_add_tail(&no_free_ptr(b)->list, &tlob_uprobe_list);
	return 0;
}

static void *tlob_seq_start(struct seq_file *m, loff_t *pos)
{
	mutex_lock(&tlob_uprobe_mutex);
	return seq_list_start(&tlob_uprobe_list, *pos);
}

static void *tlob_seq_next(struct seq_file *m, void *v, loff_t *pos)
{
	return seq_list_next(v, &tlob_uprobe_list, pos);
}

static void tlob_seq_stop(struct seq_file *m, void *v)
{
	mutex_unlock(&tlob_uprobe_mutex);
}

static int tlob_seq_show(struct seq_file *m, void *v)
{
	struct tlob_uprobe_binding *b =
		list_entry(v, struct tlob_uprobe_binding, list);

	seq_printf(m, "p:%s %s:0x%llx 0x%llx threshold=%llu\n",
		   b->name, b->binpath,
		   (unsigned long long)b->offset_start,
		   (unsigned long long)b->offset_stop,
		   b->threshold_ns);
	return 0;
}

static const struct seq_operations tlob_monitor_seq_ops = {
	.start	= tlob_seq_start,
	.next	= tlob_seq_next,
	.stop	= tlob_seq_stop,
	.show	= tlob_seq_show,
};

/* Same rule as ftrace event names: [A-Za-z_][A-Za-z0-9_]*. */
static bool tlob_name_valid(const char *name)
{
	if (!isalpha(*name) && *name != '_')
		return false;

	for (; *name; name++) {
		if (!isalnum(*name) && *name != '_')
			return false;
	}

	return true;
}

static int tlob_parse_uprobe_line(char *buf, char **name_out, char **path_out,
				  loff_t *start_out, loff_t *stop_out,
				  u64 *thr_out)
{
	unsigned long long thr = 0, stop_val = 0;
	long long start_val;
	char *p, *name, *path_token, *token, *colon;
	bool got_stop = false, got_thr = false;

	if (buf[0] != 'p' || buf[1] != ':')
		return -EINVAL;

	p = buf + 2;
	while (*p == ' ' || *p == '\t')
		p++;

	name = strsep(&p, " \t");
	if (strlen(name) >= TLOB_MAX_NAME || !tlob_name_valid(name))
		return -EINVAL;

	if (!p)
		return -EINVAL;
	while (*p == ' ' || *p == '\t')
		p++;
	path_token = strsep(&p, " \t");
	if (!path_token || !*path_token)
		return -EINVAL;

	colon = strrchr(path_token, ':');
	if (!colon || colon - path_token < 2)
		return -EINVAL;
	*colon = '\0';

	if (path_token[0] != '/')
		return -EINVAL;

	if (kstrtoll(colon + 1, 0, &start_val))
		return -EINVAL;
	if (start_val < 0)
		return -EINVAL;

	while (p && (token = strsep(&p, " \t")) != NULL) {
		if (!*token)
			continue;
		if (strncmp(token, "threshold=", 10) == 0) {
			if (got_thr)
				return -EINVAL;
			if (kstrtoull(token + 10, 0, &thr))
				return -EINVAL;
			if (thr < TLOB_MIN_THRESHOLD_NS ||
			    thr > TLOB_MAX_THRESHOLD_NS)
				return -ERANGE;
			got_thr = true;
		} else if (!got_stop) {
			long long sv;

			if (kstrtoll(token, 0, &sv))
				return -EINVAL;
			if (sv < 0)
				return -EINVAL;
			stop_val = (unsigned long long)sv;
			got_stop = true;
		} else {
			return -EINVAL;
		}
	}

	if (!got_stop || !got_thr)
		return -EINVAL;
	if (start_val == (long long)stop_val)
		return -EINVAL;

	*name_out  = name;
	*thr_out   = thr;
	*path_out  = path_token;
	*start_out = (loff_t)start_val;
	*stop_out  = (loff_t)stop_val;
	return 0;
}

static int tlob_parse_remove_line(char *buf, char **name_out)
{
	char *name = buf + 2;

	if (buf[0] != '-' || buf[1] != ':')
		return -EINVAL;
	if (strlen(name) >= TLOB_MAX_NAME || !tlob_name_valid(name))
		return -EINVAL;

	*name_out = name;
	return 0;
}

#if IS_ENABLED(CONFIG_RV_MONITORS_KUNIT_TEST)
#include <kunit/visibility.h>
#include "tlob_kunit.h"

const struct rv_tlob_kunit_ops rv_tlob_kunit_ops = {
	.parse_uprobe_line = tlob_parse_uprobe_line,
	.parse_remove_line = tlob_parse_remove_line,
};
EXPORT_SYMBOL_IF_KUNIT(rv_tlob_kunit_ops);
#endif

static int tlob_create_or_delete_uprobe(char *buf)
{
	loff_t offset_start, offset_stop;
	u64 threshold_ns;
	char *name, *binpath;
	int ret;

	if (buf[0] == '-' && buf[1] == ':') {
		ret = tlob_parse_remove_line(buf, &name);
		if (ret)
			return ret;
		return tlob_remove_uprobe_by_name(name);
	}
	ret = tlob_parse_uprobe_line(buf, &name, &binpath, &offset_start,
				     &offset_stop, &threshold_ns);
	if (ret)
		return ret;
	return tlob_add_uprobe(name, binpath, offset_start, offset_stop,
			       threshold_ns);
}

static ssize_t tlob_monitor_write(struct file *file,
				  const char __user *ubuf,
				  size_t count, loff_t *ppos)
{
	char buf[TLOB_MAX_PATH + TLOB_MAX_NAME + 128];

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	if (count > 0 && buf[count - 1] == '\n')
		buf[count - 1] = '\0';
	if (!buf[0])
		return count;
	return tlob_create_or_delete_uprobe(buf) ?: (ssize_t)count;
}

static int tlob_monitor_open(struct inode *inode, struct file *file)
{
	int ret;

	ret = security_locked_down(LOCKDOWN_TRACEFS);
	if (ret)
		return ret;

	if ((file->f_mode & FMODE_WRITE) && (file->f_flags & O_TRUNC))
		tlob_remove_all_uprobes();

	return seq_open(file, &tlob_monitor_seq_ops);
}

static const struct file_operations tlob_monitor_fops = {
	.open		= tlob_monitor_open,
	.read		= seq_read,
	.write		= tlob_monitor_write,
	.llseek		= seq_lseek,
	.release	= seq_release,
};

static int tlob_enable_hooks(void)
{
	rv_attach_trace_probe("tlob", sched_switch, handle_sched_switch);
	rv_attach_trace_probe("tlob", sched_wakeup, handle_sched_wakeup);
	rv_attach_trace_probe("tlob", sched_process_exit,
			      handle_sched_process_exit);
	return 0;
}

static void tlob_disable_hooks(void)
{
	rv_detach_trace_probe("tlob", sched_switch, handle_sched_switch);
	rv_detach_trace_probe("tlob", sched_wakeup, handle_sched_wakeup);
	rv_detach_trace_probe("tlob", sched_process_exit,
			      handle_sched_process_exit);
}

static int enable_tlob(void)
{
	int retval;

	retval = ha_monitor_init();
	if (retval)
		return retval;

	return tlob_enable_hooks();
}

static void disable_tlob(void)
{
	tlob_disable_hooks();
	rv_this.enabled = 0;
	tlob_remove_all_uprobes();
	ha_monitor_destroy();
}

static struct rv_monitor rv_this = {
	.name		= "tlob",
	.description	= "Per-task latency-over-budget monitor.",
	.enable		= enable_tlob,
	.disable	= disable_tlob,
	.reset		= da_monitor_reset_all,
	.enabled	= 0,
};

static int __init register_tlob(void)
{
	int ret;

	ret = rv_register_monitor(&rv_this, NULL);
	if (ret)
		return ret;

	if (rv_this.root_d) {
		if (!rv_create_file("monitor", RV_MODE_WRITE,
				    rv_this.root_d, NULL,
				    &tlob_monitor_fops)) {
			rv_unregister_monitor(&rv_this);
			return -ENOMEM;
		}
	}

	return 0;
}

static void __exit unregister_tlob(void)
{
	rv_unregister_monitor(&rv_this);
}

module_init(register_tlob);
module_exit(unregister_tlob);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Wen Yang <wen.yang@linux.dev>");
MODULE_DESCRIPTION("tlob: task latency over budget per-task monitor.");
