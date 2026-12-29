// SPDX-License-Identifier: GPL-2.0
/* Copyright (C) 1995, 1996 Olaf Kirch <okir@monad.swb.de> */

#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/moduleparam.h>
#include <linux/security.h>
#include "nfsd.h"
#include "export.h"
#include "auth.h"

/* Smack exempts kernel threads, and AppArmor cannot change their subject */
static bool nfsd_lsm_enforces __ro_after_init;

/* The LSM subject of requests without a label, on every export and NFS version */
static char nfsd_default_label[256];
module_param_string(default_label, nfsd_default_label,
		    sizeof(nfsd_default_label), 0444);
MODULE_PARM_DESC(default_label,
		 "Enforce labels on all exports: the LSM subject (e.g. SELinux context) requests without an RPCSEC_GSSv3 label assertion act as");
static u32 nfsd_default_secid;

/**
 * nfsd_label_init - resolve the default_label module parameter
 *
 * nfsd does not load with a default_label the LSM does not recognize,
 * or cannot enforce, rather than serve with labels unenforced, nor with
 * its own subject, which it would refuse every request for. Before a
 * policy is loaded, SELinux takes any label for that one.
 *
 * Return: 0, or a negative errno.
 */
int __init nfsd_label_init(void)
{
	const struct cred *own;
	u32 own_secid;
	int err;

	if (!nfsd_default_label[0])
		return 0;
	if (nfsd_lsm_enforces)
		err = security_secctx_to_secid(nfsd_default_label,
					       strlen(nfsd_default_label),
					       &nfsd_default_secid);
	else
		err = -EOPNOTSUPP;
	if (err) {
		pr_err("nfsd: default_label \"%s\" is not an LSM subject (%d), so labels cannot be enforced: not loading\n",
		       nfsd_default_label, err);
		return err;
	}
	own = prepare_kernel_cred(&init_task);
	if (!own)
		return -ENOMEM;
	security_cred_getsecid(own, &own_secid);
	put_cred(own);
	if (nfsd_default_secid == own_secid) {
		pr_err("nfsd: default_label \"%s\" is nfsd's own LSM subject, or no LSM policy is loaded yet: not loading\n",
		       nfsd_default_label);
		return -EINVAL;
	}
	pr_info("nfsd: labels enforced on all exports: requests without an RPCSEC_GSSv3 label assertion act as %s\n",
		nfsd_default_label);
	return 0;
}

int nfsexp_flags(struct svc_cred *cred, struct svc_export *exp)
{
	struct exp_flavor_info *f;
	struct exp_flavor_info *end = exp->ex_flavors + exp->ex_nflavors;

	for (f = exp->ex_flavors; f < end; f++) {
		if (f->pseudoflavor == cred->cr_flavor)
			return f->flags;
	}
	return exp->ex_flags;

}

/**
 * nfsd_reset_creds - drop the identity a request acted as
 *
 * nfsd_setuser() installs a request's identity as the thread's override
 * credentials. Drop it once the request is done, so that what the
 * thread does next without going through nfsd_setuser() does not act as
 * that identity, and in particular not as the LSM subject its client
 * asserted.
 */
void nfsd_reset_creds(void)
{
	put_cred(revert_creds(get_cred(current_real_cred())));
}

/**
 * nfsd_lsm_init - find out whether the LSM can enforce asserted labels
 *
 * It has to check what a kernel thread does as the subject the thread
 * acts as, which only SELinux does.
 */
void __init nfsd_lsm_init(void)
{
	struct lsm_context ctx = { };
	struct lsm_prop prop = { };

	security_cred_getlsmprop(current_cred(), &prop);
	if (security_lsmprop_to_secctx(&prop, &ctx, LSM_ID_SELINUX) < 0)
		return;
	security_release_secctx(&ctx);
	nfsd_lsm_enforces = true;
}

/* Set once nfsd has acted as an LSM subject other than its own */
static bool nfsd_labels_used;

/**
 * nfsd_labels_in_use - has nfsd acted as a subject other than its own
 *
 * Return: true once a request has acted as an LSM subject other than
 * nfsd's own.
 */
bool nfsd_labels_in_use(void)
{
	return READ_ONCE(nfsd_labels_used);
}

/*
 * Make @new act as the LSM subject @secid. Refuse the request if the LSM
 * would not check it as that subject, although its client was told the
 * label was accepted, and if it asserts nfsd's own subject, which is
 * typically unconfined.
 */
static int nfsd_act_as(struct cred *new, u32 secid)
{
	struct lsm_prop before = { }, after = { };
	int err;

	if (!nfsd_lsm_enforces) {
		pr_warn_once("nfsd: labels are only enforced with SELinux: refusing requests that assert one\n");
		return -EACCES;
	}
	security_cred_getlsmprop(new, &before);
	err = set_security_override(new, secid);
	if (err)
		return err;
	security_cred_getlsmprop(new, &after);
	if (!memcmp(&before, &after, sizeof(before))) {
		pr_warn_once("nfsd: refusing requests that assert nfsd's own LSM subject\n");
		return -EACCES;
	}
	if (!READ_ONCE(nfsd_labels_used))
		WRITE_ONCE(nfsd_labels_used, true);
	return 0;
}

int nfsd_setuser(struct svc_cred *cred, struct svc_export *exp)
{
	struct group_info *rqgi;
	struct group_info *gi;
	struct cred *new;
	u32 secid;
	int i;
	int flags = nfsexp_flags(cred, exp);

	/* discard any old override before preparing the new set */
	nfsd_reset_creds();
	new = prepare_creds();
	if (!new)
		return -ENOMEM;

	new->fsuid = cred->cr_uid;
	new->fsgid = cred->cr_gid;

	rqgi = cred->cr_group_info;

	if (flags & NFSEXP_ALLSQUASH) {
		new->fsuid = exp->ex_anon_uid;
		new->fsgid = exp->ex_anon_gid;
		gi = groups_alloc(0);
		if (!gi)
			goto oom;
	} else if (flags & NFSEXP_ROOTSQUASH) {
		if (uid_eq(new->fsuid, GLOBAL_ROOT_UID))
			new->fsuid = exp->ex_anon_uid;
		if (gid_eq(new->fsgid, GLOBAL_ROOT_GID))
			new->fsgid = exp->ex_anon_gid;

		gi = groups_alloc(rqgi->ngroups);
		if (!gi)
			goto oom;

		for (i = 0; i < rqgi->ngroups; i++) {
			if (gid_eq(GLOBAL_ROOT_GID, rqgi->gid[i]))
				gi->gid[i] = exp->ex_anon_gid;
			else
				gi->gid[i] = rqgi->gid[i];
		}

		/* Each thread allocates its own gi, no race */
		groups_sort(gi);
	} else {
		gi = get_group_info(rqgi);
	}

	if (uid_eq(new->fsuid, INVALID_UID))
		new->fsuid = exp->ex_anon_uid;
	if (gid_eq(new->fsgid, INVALID_GID))
		new->fsgid = exp->ex_anon_gid;

	set_groups(new, gi);
	put_group_info(gi);

	if (!uid_eq(new->fsuid, GLOBAL_ROOT_UID))
		new->cap_effective = cap_drop_nfsd_set(new->cap_effective);
	else
		new->cap_effective = cap_raise_nfsd_set(new->cap_effective,
							new->cap_permitted);

	/* Act as the asserted or default subject; the LSM decides whether nfsd may */
	secid = cred->cr_label_secid ?: nfsd_default_secid;
	if (secid) {
		int err = nfsd_act_as(new, secid);

		if (err) {
			abort_creds(new);
			return err;
		}
	}

	put_cred(override_creds(new));
	return 0;

oom:
	abort_creds(new);
	return -ENOMEM;
}

/**
 * nfsd_user_namespace - Get user_namespace in effect for an RPC request
 * @rqstp: RPC execution context
 *
 * xpt_cred is set once at transport creation and never modified. The
 * transport itself is reference-counted during request processing, so
 * no explicit reference on the namespace is necessary.
 *
 * Return: the user_namespace from the transport credential, or
 * init_user_ns if no credential was set. The returned namespace pointer
 * is valid for the duration of the RPC request.
 */
struct user_namespace *nfsd_user_namespace(const struct svc_rqst *rqstp)
{
	const struct cred *cred = rqstp->rq_xprt->xpt_cred;

	return cred ? cred->user_ns : &init_user_ns;
}
