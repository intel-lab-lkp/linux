// SPDX-License-Identifier: BSD-2-Clause OR GPL-2.0+

/* This file contains miscellaneous utility functions for Homa, such
 * as initializing and destroying homa structs.
 */

#include "homa_impl.h"
#include "homa_peer.h"
#include "homa_rpc.h"
#include "homa_tx_pool.h"

/**
 * homa_init() - Constructor for homa objects.
 * @homa:   Object to initialize.
 *
 * Return:  0 on success, or a negative errno if there was an error.
 */
int homa_init(struct homa *homa)
{
	int err;

	memset(homa, 0, sizeof(*homa));

	atomic64_set(&homa->next_outgoing_id, 2);
	homa->link_mbps = 25000;
	homa->peertab = homa_peer_alloc_peertab();
	if (IS_ERR(homa->peertab)) {
		err = PTR_ERR(homa->peertab);
		homa->peertab = NULL;
		goto error;
	}
	homa->socktab = kmalloc(sizeof(*homa->socktab), GFP_KERNEL);
	if (!homa->socktab) {
		err = -ENOMEM;
		goto error;
	}
	homa_socktab_init(homa->socktab);
	err = homa_tx_pool_init(homa);
	if (err) {
		pr_err("Couldn't initialize homa_tx_pool (errno %d)\n",
		       -err);
		goto error;
	}

	/* Wild guesses to initialize configuration values... */
	homa->resend_ticks = 5;
	homa->resend_interval = 5;
	homa->timeout_ticks = 100;
	homa->request_ack_ticks = 2;
	homa->dead_frags_limit = 100;
	homa->max_gso_size = 1000;
	homa->wmem_max = 100000000;
	homa->bpage_lease_usecs = 10000;
	homa->bpage_lease_cycles = homa_usecs_to_cycles(homa->bpage_lease_usecs);
	return 0;

error:
	homa_destroy(homa);
	return err;
}

/**
 * homa_destroy() -  Destructor for homa objects.
 * @homa:      Object to destroy. It is safe if this object has already
 *             been previously destroyed.
 */
void homa_destroy(struct homa *homa)
{
	/* The order of the following cleanups matters! */
	if (homa->socktab) {
		homa_socktab_destroy(homa->socktab, NULL);
		kfree(homa->socktab);
		homa->socktab = NULL;
	}

	if (homa->peertab) {
		homa_peer_free_peertab(homa->peertab);
		homa->peertab = NULL;
	}
	homa_tx_pool_cleanup(homa);
}

/**
 * homa_net_init() - Initialize a new struct homa_net.
 * @hnet:    Struct to initialize.
 * @homa:    The main Homa data structure to use for the net.
 * Return:  0 on success, otherwise a negative errno.
 */
int homa_net_init(struct homa_net *hnet, struct homa *homa)
{
	memset(hnet, 0, sizeof(*hnet));
	hnet->homa = homa;
	hnet->prev_default_port = HOMA_MIN_DEFAULT_PORT - 1;
	return 0;
}

/**
 * homa_net_destroy() - Release any resources associated with a homa_net.
 * @hnet:    Object to destroy; must not be used again after this function
 *           returns.
 */
void homa_net_destroy(struct homa_net *hnet)
{
	homa_socktab_destroy(hnet->homa->socktab, hnet);
	homa_peer_free_net(hnet);
}

/**
 * homa_spin() - Delay (without sleeping) for a given time interval.
 * @ns:   How long to delay (in nanoseconds)
 */
void homa_spin(int ns)
{
	u64 end;

	end = homa_clock() + homa_ns_to_cycles(ns);
	while (homa_clock() < end)
		cpu_relax();
}

/**
 * next_int_from_string() - Extract the next integer value from a string.
 * @p:       Pointer to string pointer; on return, advanced to refer to
 *           the first character after the end of the integer value.
 *           A final value of NULL means the end of the string was
 *           reached.
 * @value:   The integer value is stored here.
 * Return:   0 on success (or end of string), otherwise a negative errno.
 *           -ENOMSG means there was nothing in the string besides separators.
 */
int next_int_from_string(char **p, int *value)
{
	char *token;
	int err;

	while (1) {
		token = strsep(p, " \t\n");
		if (!token)
			return -ENOMSG;
		if (*token == '\0')
			continue;
		err = kstrtoint(token, 0, value);
		if (err != 0)
			return err;
		return 0;
	}
}
