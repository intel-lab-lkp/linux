// SPDX-License-Identifier: GPL-2.0-only

#include <linux/cred.h>
#include <linux/err.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "internal.h"

struct resctrl_policy {
	struct list_head		list;
	struct kernfs_node		*kn;
	struct kernfs_node		*schemata;
	struct resctrl_policy_control	*controls;
	unsigned int			num_controls;
};

/* Protected by rdtgroup_mutex, with CPU hotplug excluded. */
static LIST_HEAD(resctrl_policies);
static const struct resctrl_policy_ops *policy_ops;
static struct kernfs_node *policies_dir;

bool resctrl_policy_active(void)
{
	return !!READ_ONCE(policy_ops);
}

bool resctrl_policy_supports_domain(struct rdt_resource *r, struct rdt_ctrl_domain *d)
{
	return policy_ops && r->policy_ops == policy_ops && policy_ops->supports_domain(r, d);
}

bool resctrl_policy_is_parent(struct kernfs_node *kn)
{
	return kn && kn == READ_ONCE(policies_dir);
}

static const struct resctrl_policy_ops *resctrl_find_policy_ops(void)
{
	struct resctrl_schema *s;
	struct rdt_ctrl_domain *d;

	list_for_each_entry(s, &resctrl_schema_all, list) {
		const struct resctrl_policy_ops *ops = s->res->policy_ops;

		if (!ops)
			continue;
		list_for_each_entry_rcu(d, &s->res->ctrl_domains, hdr.list,
					lockdep_is_cpus_held())
			if (ops->supports_domain(s->res, d))
				return ops;
	}

	return NULL;
}

int resctrl_policy_setup(struct kernfs_node *root)
{
	const struct resctrl_policy_ops *ops = resctrl_find_policy_ops();
	struct kernfs_node *policies;

	lockdep_assert_held(&rdtgroup_mutex);
	if (!ops)
		return -EOPNOTSUPP;

	policies = kernfs_create_dir(root, "policies", 0755, NULL);
	if (IS_ERR(policies))
		return PTR_ERR(policies);
	WRITE_ONCE(policy_ops, ops);
	WRITE_ONCE(policies_dir, policies);
	kernfs_activate(policies);
	return 0;
}

static int resctrl_policy_control_cmp(const void *a, const void *b)
{
	const struct resctrl_policy_control *x = a;
	const struct resctrl_policy_control *y = b;

	if (x->res->rid != y->res->rid)
		return x->res->rid < y->res->rid ? -1 : 1;
	if (x->domain_id != y->domain_id)
		return x->domain_id < y->domain_id ? -1 : 1;
	return 0;
}

static int resctrl_policy_add_control(struct resctrl_schema *schema, char *entry,
				      struct resctrl_policy_control **controls,
				      unsigned int *count)
{
	struct resctrl_policy_control *next;
	struct resctrl_policy_control control = { .res = schema->res };
	struct rdt_domain_hdr *hdr;
	struct rdt_ctrl_domain *d;
	char *domain = strsep(&entry, "=");
	unsigned int i;
	int ret;

	if (!entry || kstrtou32(domain, 10, &control.domain_id)) {
		rdt_last_cmd_puts("Invalid domain entry\n");
		return -EINVAL;
	}

	hdr = resctrl_find_domain(&schema->res->ctrl_domains, control.domain_id, NULL);
	if (!hdr) {
		rdt_last_cmd_printf("Unknown domain %u\n", control.domain_id);
		return -ENOENT;
	}
	d = container_of(hdr, struct rdt_ctrl_domain, hdr);
	if (!resctrl_policy_supports_domain(schema->res, d)) {
		rdt_last_cmd_printf("Domain %u is not supported by policies\n",
				    control.domain_id);
		return -EOPNOTSUPP;
	}

	ret = resctrl_policy_parse_value(schema->res, strim(entry), &control.value);
	if (ret)
		return ret;

	for (i = 0; i < *count; i++) {
		if (resctrl_policy_control_cmp(&(*controls)[i], &control))
			continue;
		rdt_last_cmd_printf("Duplicate domain %u\n", control.domain_id);
		return -EINVAL;
	}

	next = krealloc_array(*controls, *count + 1, sizeof(*next), GFP_KERNEL);
	if (!next)
		return -ENOMEM;
	next[(*count)++] = control;
	*controls = next;
	return 0;
}

static int resctrl_policy_parse_line(char *line, struct resctrl_policy_control **controls,
				     unsigned int *count)
{
	char *name = strim(strsep(&line, ":"));
	struct resctrl_schema *s;
	char *entry;
	int ret;

	if (!line || !*line) {
		rdt_last_cmd_puts("Missing ':'\n");
		return -EINVAL;
	}

	list_for_each_entry(s, &resctrl_schema_all, list) {
		if (strcmp(s->name, name))
			continue;
		while (line && *line) {
			entry = strsep(&line, ";");
			ret = resctrl_policy_add_control(s, entry, controls, count);
			if (ret)
				return ret;
		}
		return 0;
	}

	rdt_last_cmd_printf("Unknown or unsupported resource name '%s'\n", name);
	return -EINVAL;
}

static struct resctrl_policy *resctrl_policy_find_node(struct kernfs_node *kn)
{
	struct resctrl_policy *policy;

	list_for_each_entry(policy, &resctrl_policies, list)
		if (policy->kn == kn || policy->schemata == kn)
			return policy;
	return NULL;
}

static int resctrl_policy_merge_controls(const struct resctrl_policy *policy,
					 struct resctrl_policy_control **controls,
					 unsigned int *count)
{
	struct resctrl_policy_control *next;
	unsigned int i, j, size;
	unsigned int written = *count;

	if (check_add_overflow(written, policy->num_controls, &size))
		return -EOVERFLOW;
	if (!policy->num_controls)
		return 0;

	next = krealloc_array(*controls, size, sizeof(*next), GFP_KERNEL);
	if (!next)
		return -ENOMEM;

	for (i = 0; i < policy->num_controls; i++) {
		const struct resctrl_policy_control *control = &policy->controls[i];

		for (j = 0; j < written; j++)
			if (!resctrl_policy_control_cmp(&next[j], control))
				break;
		if (j == written)
			next[(*count)++] = *control;
	}
	*controls = next;
	return 0;
}

static ssize_t resctrl_policy_schemata_write(struct kernfs_open_file *of,
					     char *buf, size_t nbytes, loff_t off)
{
	struct resctrl_policy_control *controls = NULL;
	struct resctrl_policy *policy;
	unsigned int count = 0;
	char *line;
	int ret = -EINVAL;

	if (!info_kn_lock(of->kn))
		return -ENOENT;

	policy = resctrl_policy_find_node(of->kn);
	if (!policy) {
		ret = -ENOENT;
		goto out;
	}
	rdt_last_cmd_clear();
	if (!nbytes || buf[nbytes - 1] != '\n' || memchr(buf, '\0', nbytes - 1)) {
		rdt_last_cmd_puts("schemata: Invalid input\n");
		goto out;
	}
	buf[nbytes - 1] = '\0';

	while ((line = strsep(&buf, "\n"))) {
		ret = resctrl_policy_parse_line(line, &controls, &count);
		if (ret)
			goto out;
	}

	ret = resctrl_policy_merge_controls(policy, &controls, &count);
	if (ret)
		goto out;

	kfree(policy->controls);
	policy->controls = controls;
	policy->num_controls = count;
	controls = NULL;

out:
	kfree(controls);
	info_kn_unlock(of->kn);
	return ret ?: nbytes;
}

static int resctrl_policy_schemata_show(struct seq_file *seq, void *v)
{
	struct kernfs_open_file *of = seq->private;
	struct resctrl_policy *policy;
	struct resctrl_schema *s;
	unsigned int i;
	int ret = 0;

	if (!info_kn_lock(of->kn))
		return -ENOENT;
	policy = resctrl_policy_find_node(of->kn);
	if (!policy) {
		ret = -ENOENT;
		goto out;
	}

	list_for_each_entry(s, &resctrl_schema_all, list) {
		bool first = true;

		for (i = 0; i < policy->num_controls; i++) {
			const struct resctrl_policy_control *control = &policy->controls[i];

			if (control->res != s->res)
				continue;
			if (first)
				seq_printf(seq, "%s:", s->name);
			else
				seq_putc(seq, ';');
			seq_printf(seq, s->fmt_str, control->domain_id, control->value);
			first = false;
		}
		if (!first)
			seq_putc(seq, '\n');
	}
out:
	info_kn_unlock(of->kn);
	return ret;
}

static const struct kernfs_ops policy_schemata_ops = {
	.atomic_write_len	= PAGE_SIZE,
	.seq_show		= resctrl_policy_schemata_show,
	.write			= resctrl_policy_schemata_write,
};

int resctrl_policy_mkdir(struct kernfs_node *parent, const char *name, umode_t mode)
{
	struct resctrl_policy *policy = NULL;
	int ret = -EINVAL;

	if (!info_kn_lock(parent))
		return -ENOENT;
	rdt_last_cmd_clear();
	if (parent != policies_dir || !strcmp(name, "default") ||
	    strpbrk(name, " \t\r\n"))
		goto out;

	policy = kzalloc_obj(*policy);
	if (!policy) {
		ret = -ENOMEM;
		goto out;
	}

	policy->kn = kernfs_create_dir(parent, name, mode, NULL);
	if (IS_ERR(policy->kn)) {
		ret = PTR_ERR(policy->kn);
		goto out;
	}

	policy->schemata = __kernfs_create_file(policy->kn, "schemata", 0644,
						current_fsuid(), current_fsgid(), 0,
						&policy_schemata_ops, NULL, NULL, NULL);
	if (IS_ERR(policy->schemata)) {
		ret = PTR_ERR(policy->schemata);
		goto remove;
	}
	ret = rdtgroup_kn_set_ugid(policy->kn);
	if (ret)
		goto remove;

	list_add_tail(&policy->list, &resctrl_policies);
	kernfs_activate(policy->kn);
	policy = NULL;
	goto out;

remove:
	kernfs_remove(policy->kn);
out:
	kfree(policy);
	info_kn_unlock(parent);
	return ret;
}

static void resctrl_policy_remove(struct resctrl_policy *policy)
{
	list_del(&policy->list);
	kernfs_remove(policy->kn);
	kfree(policy->controls);
	kfree(policy);
}

int resctrl_policy_rmdir(struct kernfs_node *kn)
{
	struct resctrl_policy *policy;
	int ret = -ENOENT;

	kernfs_get(kn);
	if (!info_kn_lock(kn))
		goto put;
	rdt_last_cmd_clear();
	policy = resctrl_policy_find_node(kn);
	if (!policy)
		goto out;

	resctrl_policy_remove(policy);
	ret = 0;
out:
	info_kn_unlock(kn);
put:
	kernfs_put(kn);
	return ret;
}

void resctrl_policy_teardown(void)
{
	struct resctrl_policy *policy, *tmp;

	lockdep_assert_held(&rdtgroup_mutex);
	if (!policy_ops)
		return;

	list_for_each_entry_safe(policy, tmp, &resctrl_policies, list)
		resctrl_policy_remove(policy);
	kernfs_remove(policies_dir);
	WRITE_ONCE(policies_dir, NULL);
	WRITE_ONCE(policy_ops, NULL);
}
