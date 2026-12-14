// SPDX-License-Identifier: GPL-2.0+
/*
 * xarray.c: Userspace shim for XArray test-suite
 * Copyright (c) 2018 Matthew Wilcox <willy@infradead.org>
 */

#include "xarray-shared.h"
#include "test.h"

#undef XA_DEBUG
#include "../../../lib/test_xarray.c"

/*
 * Erasing the only entry frees a leaf node and then the root node; both
 * must be unlinked before they are freed.
 */
static void check_free_unlinked(void)
{
	DEFINE_XARRAY(xa);

	xa_store(&xa, XA_CHUNK_SIZE, xa_mk_value(0), GFP_KERNEL);
	xa_linked_frees = 0;
	xa_check_unlinked = &xa;
	xa_erase(&xa, XA_CHUNK_SIZE);
	xa_check_unlinked = NULL;
	XA_BUG_ON(&xa, xa_linked_frees);
}

void xarray_tests(void)
{
	check_free_unlinked();
	xarray_checks();
	xarray_exit();
}

int __weak main(void)
{
	rcu_register_thread();
	radix_tree_init();
	xarray_tests();
	radix_tree_cpu_dead(1);
	rcu_barrier();
	if (nr_allocated)
		printf("nr_allocated = %d\n", nr_allocated);
	rcu_unregister_thread();
	return 0;
}
