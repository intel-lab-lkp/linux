// SPDX-License-Identifier: GPL-2.0

#include <linux/sched/task_stack.h>
#include <linux/workqueue.h>

__rust_helper void rust_helper_init_work_with_key(struct work_struct *work,
						  work_func_t func,
						  const char *name,
						  struct lock_class_key *key)
{
	if (IS_ENABLED(CONFIG_DEBUG_OBJECTS_WORK))
		__init_work(work, object_is_on_stack(work));
	work->data = (atomic_long_t)WORK_DATA_INIT();
	lockdep_init_map(&work->lockdep_map, name, key, 0);
	INIT_LIST_HEAD(&work->entry);
	work->func = func;
}

__rust_helper __printf(1, 0)
struct workqueue_struct *rust_helper_alloc_workqueue(const char *fmt, unsigned int flags,
						     int max_active, const void *data)
{
	return alloc_workqueue(fmt, flags, max_active, data);
}
