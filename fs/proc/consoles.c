// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2010 Werner Fink, Jiri Slaby
 */

#include <linux/console.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/tty_driver.h>

/*
 * This is handler for /proc/consoles
 */
static int show_console_dev(struct seq_file *m, void *v)
{
	static const struct {
		short flag;
		char name;
	} con_flags[] = {
		{ CON_ENABLED,		'E' },
		{ CON_CONSDEV,		'C' },
		{ CON_BOOT,		'B' },
		{ CON_NBCON,		'N' },
		{ CON_PRINTBUFFER,	'p' },
		{ CON_BRL,		'b' },
		{ CON_ANYTIME,		'a' },
	};
	char flags[ARRAY_SIZE(con_flags) + 1];
	struct console *con = v;
	unsigned int a;
	dev_t dev = 0;

	if (con->device) {
		const struct tty_driver *driver;
		int index;

		/*
		 * Take console_lock to serialize device() callback with
		 * other console operations. For example, fg_console is
		 * modified under console_lock when switching vt.
		 */
		console_lock();
		driver = con->device(con, &index);
		console_unlock();

		if (driver) {
			dev = MKDEV(driver->major, driver->minor_start);
			dev += index;
		}
	}

	for (a = 0; a < ARRAY_SIZE(con_flags); a++)
		flags[a] = (con->flags & con_flags[a].flag) ?
			con_flags[a].name : ' ';
	flags[a] = 0;

	seq_setwidth(m, 21 - 1);
	seq_printf(m, "%s%d", con->name, con->index);
	seq_pad(m, ' ');
	seq_printf(m, "%c%c%c (%s)", con->read ? 'R' : '-',
		   ((con->flags & CON_NBCON) || con->write) ? 'W' : '-',
		   con->unblank ? 'U' : '-', flags);
	if (dev)
		seq_printf(m, " %4d:%d", MAJOR(dev), MINOR(dev));

	seq_putc(m, '\n');
	return 0;
}

/*
 * The console shown as the head may be behind another head by now, hence
 * @head_id. @in_order only holds until the lock is dropped.
 */
struct consoles_iter {
	u64 bound;
	u64 head_id;
	bool in_order;
};

static bool c_pending(const struct consoles_iter *iter,
		      const struct console *con)
{
	return con->list_id && con->list_id != iter->head_id &&
	       con->list_id < iter->bound;
}

static struct console *c_find(struct consoles_iter *iter)
{
	struct console *con, *next = NULL;
	u64 last = U64_MAX;

	iter->in_order = true;
	for_each_console(con) {
		if (!c_pending(iter, con))
			continue;
		if (con->list_id > last)
			iter->in_order = false;
		last = con->list_id;
		if (!next || con->list_id > next->list_id)
			next = con;
	}

	return next;
}

static void *c_start(struct seq_file *m, loff_t *pos)
	__acquires(&console_mutex)
{
	struct consoles_iter *iter = m->private;

	/*
	 * Hold the console_list_lock to guarantee safe traversal of the
	 * console list. SRCU cannot be used because there is no
	 * place to store the SRCU cookie.
	 */
	console_list_lock();

	if (*pos)
		return c_find(iter);

	iter->bound = U64_MAX;
	iter->head_id = 0;
	return hlist_entry_safe(console_list.first, struct console, node);
}

static void *c_next(struct seq_file *m, void *v, loff_t *pos)
{
	struct consoles_iter *iter = m->private;
	struct console *con = v;
	struct console *next = con;

	if (*pos)
		iter->bound = con->list_id;
	else
		iter->head_id = con->list_id;

	if (*pos && iter->in_order) {
		hlist_for_each_entry_continue(next, node)
			if (c_pending(iter, next))
				break;
	} else {
		next = c_find(iter);
	}

	++*pos;
	iter->bound = next ? next->list_id + 1 : 0;
	return next;
}

static void c_stop(struct seq_file *m, void *v)
	__releases(&console_mutex)
{
	console_list_unlock();
}

static const struct seq_operations consoles_op = {
	.start	= c_start,
	.next	= c_next,
	.stop	= c_stop,
	.show	= show_console_dev
};

static int __init proc_consoles_init(void)
{
	proc_create_seq_private("consoles", 0, NULL, &consoles_op,
				sizeof(struct consoles_iter), NULL);
	return 0;
}
fs_initcall(proc_consoles_init);
